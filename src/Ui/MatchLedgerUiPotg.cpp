#include "Ui/MatchLedgerUiReplayHud.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <array>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <initializer_list>
#include <map>
#include <numbers>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "Assets/MatchLedgerObjectiveMap.h"
#include "FightView/MatchLedgerFightAim.h"
#include "FightView/MatchLedgerKillcamLayer.h"
#include "FightView/MatchLedgerShotFlight.h"
#include "Model/MatchLedgerPlayDirector.h"
#include "Model/MatchLedgerPlayOfTheGame.h"
#include "Support/MatchLedgerMath.h"
#include "src/Game/ChampionNames.h"
#include "src/Overlay/ChampionPortraits.h"
#include "src/State/OverlayState.h"

namespace MatchLedger::Ui::Detail {

    namespace {
        enum class PotgMoment : std::uint8_t {
            None,
            Round,
            Match
        };

        // The game's own (UIHudResult.m_fIntroDuration), the least an intro lasts.
        constexpr double PotgIntroSeconds = 5, PotgFadeIn = 0.4, PotgFadeOut = 0.5;

        constexpr double PotgVoiceStart = 0.25;

        constexpr double FlyAfterKill = 0.5, FlySeconds = 1.8, FlyFade = 1.3;

        constexpr double RewindSeconds = 2.6, BannerSeconds = 2.2;

        constexpr double HomeSeconds = 2.6, HomeFade = 0.35;

        constexpr double PotgCutDip = 0.2;

        constexpr double PotgSettleSeconds = 1;

        constexpr std::int64_t PotgAfterMatchSeconds = 60;

        constexpr double PotgStageWait = 4;

        constexpr double PotgHoldSpare = 2;

        constexpr double PotgPostMatchSettle = 2, PotgPostMatchLongestWait = 20;

        constexpr float PotgFieldOfView = 58, PotgWidest = 80, PotgFarthest = 5.6f, PotgNearest = 3.2f, PotgClosest = 1.3f;

        constexpr float PotgEyeFrom = 0.7f, PotgEyeTo = 0, PotgTurnFrom = 24, PotgTurnTo = 6;

        constexpr float PotgChest = 0.4f, PotgHeadroom = 1.2f, PotgOverHead = 0.12f;

        constexpr float PotgHeadInView = 0.7f;
        constexpr float PotgClearance = 15.0f;

        constexpr float PotgRightOfMiddle = 0.28f;

        // The pose a champion-select intro ends in, held a moment before the cut.
        constexpr double PotgIntroHold = 0.4;

        // Where a moving shot stands at one end of its move: turned round the player by degrees from where its anchor
        // points, out level from their middle and up from their eyes in half heights, and how far its look has gone
        // from them to the way they face.
        struct Station {
            float turn = 0;
            float out = 5;
            float up = 1;
            float fieldOfView = 60;
            float along = 0;
            float fight = 0; // How far it widens from the player to frame the whole fight around them.
        };

        // How far before and after a play its fight is looked for, and how often.
        constexpr double FightAround = 2.5;
        constexpr double FightStep = 0.1;

        // An enemy in the player's fight: how much they are in it, 0 to 1, every FightStep from the show's fightFrom.
        struct Fighter {
            int id = 0;
            std::vector<float> say;
        };

        enum class Anchor : std::uint8_t {
            World, // Turns are compass bearings.
            Facing // Turns are off the way the player faces.
        };

        enum class Ease : std::uint8_t {
            Both, // Starts and stops gently.
            In,   // Starts gently and arrives moving, on into the eyes.
            Out   // Leaves moving, out of the eyes, and stops gently.
        };

        // A cut's move from one station to the other over the cut, decided once per play.
        struct Framing {
            Station from, to;
            Anchor anchor = Anchor::World;
            Ease ease = Ease::Both;
            float dip = 0;           // Half heights it comes in by halfway, sweeping past them.
            bool atOpponent = false; // Looks past the player at whom they duel.
        };

        struct PotgShow {
            PotgMoment moment = PotgMoment::None;
            std::uint64_t session = 0;
            std::chrono::steady_clock::time_point seenAt, lastFrame;
            bool decided = false, over = false;
            // The match's play while the game's post-match screen waits for it.
            bool holdsPostMatch = false;
            std::optional<PlayOfTheGame::Play> play;
            // Seconds of the show so far, from its first picture.
            double shown = 0;
            BarFades barFades;
            FightPicture picture;
            bool pictureTaken = false, pictureShows = false;
            // A key or button already down when the show starts doesn't skip it.
            bool skipHeld = true;
            float presence = 0;
            // The intro, decided once: where the champion stands and faces, the side the camera keeps to, and their
            // champion-select intro, as the game's own play of the game plays it.
            bool staged = false, danceDecided = false;
            Position spot;
            float facing = 0, side = 0;
            float halfHeight = 68; // Engine units from their middle to their feet.
            // How far out the camera goes at the start and the end of its move, in half heights, closer than planned where
            // something stands in the way.
            float farthest = PotgFarthest, nearest = PotgNearest;
            // Engine units from their middle up to the top of their head through most of their intro, once decided, and how
            // many times its usual distance the camera stands off for it. Some go far higher than their size says, as Evie
            // on her broom, and Yagorath stands far taller.
            std::optional<float> headTop;
            float size = 1;
            std::shared_ptr<const ChampionAssets::Emote> dance;
            // The dance is the match-start intro, which ends on the move and comes to rest only in the idle after it.
            bool matchIntro = false;
            // For a champion whose intro doesn't show here, the first emote equipped, 0 for none.
            int emote = 0;
            // The stage's model the dance was made for, made again once the model's tree brings the clips' scales.
            std::shared_ptr<const ChampionAssets::Model> danceModel;
            // Seconds of the intro at which the dance starts, from its first picture: its champion isn't there before it,
            // as some come in from far off. Before 0 for one that comes in from out of sight, which shows from where the
            // champion can first be seen.
            float danceAt = 0;
            // Where their head is, once posed, for the camera to focus on.
            std::optional<Position> headAt;
            // Seconds the intro has waited with the map up for the champion and the map's walls.
            double waited = 0;
            // With the cinematic camera on, the play's plan, made once staged, each of its cuts' moves, and whom the player
            // fights through it.
            std::optional<PlayDirector::Plan> directed;
            std::vector<Framing> framings;
            std::vector<Fighter> fighters;
            double fightFrom = 0;
            // When the camera leaves the player's eyes as the show ends, with the camera moving, and for how long it flies:
            // into the sky, or for the play of the round home into the local player's eyes. The clear ways out of the
            // player's eyes as it leaves them and into the local player's, found once staged.
            std::optional<double> flyAway;
            double flySeconds = FlySeconds;
            bool goesHome = false;
            Position flyWay{0, 0, 1}, homeWay{0, 0, 1};
            // Where its play ends on the recording's clock: past the flight away where there is one.
            double PlayEnd() const {
                return flyAway ? *flyAway + flySeconds : play->end;
            }

            // Brought in by the rewind from where the recording stood as the show was decided, or on the stage. The rewind
            // comes down in front of the player, at that turn off the way they face, once staged.
            bool rewind = false;
            double rewindFrom = 0;
            std::optional<float> heroSide;
            // Long enough for the whole champion-select intro, which most run past the game's own.
            double IntroSeconds() const {
                if (rewind) return RewindSeconds + BannerSeconds;
                if (!dance || dance->start < 0) return PotgIntroSeconds;
                const double danced = dance->clips->all[static_cast<std::size_t>(dance->start)].seconds;
                return (std::max)(PotgIntroSeconds, danceAt + danced + PotgIntroHold);
            }

            double VoiceStart() const {
                return rewind ? RewindSeconds : PotgVoiceStart;
            }

            double Seconds() const {
                return IntroSeconds() + (PlayEnd() - play->start);
            }

            float FadedIn() const {
                return static_cast<float>(Math::Smoothstep(shown / PotgFadeIn));
            }

            float NotFadedOut() const {
                const double fade = !flyAway ? PotgFadeOut : goesHome ? HomeFade : (std::min)(FlyFade, flySeconds);
                return static_cast<float>(Math::Smoothstep((Seconds() - shown) / fade));
            }

            std::uint64_t voiceToken = 0;
        };

        PotgShow potg;
        std::uint64_t nextVoiceToken = 0;

        std::uint64_t NextVoiceToken() {
            return ++nextVoiceToken;
        }

        bool IntroVoiceAllowed() {
            return SoundPlayer::Volume() > 0.0f;
        }

        bool BackInSpawn(const Snapshot& s) {
            const auto* objective = LastAt(s.streams->Objective().View(), static_cast<float>(s.seconds));
            if (!objective) return false;
            constexpr std::uint32_t AnyGates = ObjectiveGatesOpen | ObjectiveAttackerGatesOpen | ObjectiveDefenderGatesOpen;
            const std::uint32_t flags = objective->flags;
            if (!(flags & ObjectiveGatesOpenedOnce) || (flags & (AnyGates | ObjectiveRoundEnding | ObjectiveMatchOver))) return false;
            const PlayerStreams* streams = s.StreamsOf(LocalPlayer(s)->id);
            const auto* state = streams ? LastAt(streams->state.View(), static_cast<float>(s.seconds)) : nullptr;
            return !s.recap.active && !(state && (state->flags & StateDead));
        }

        PotgMoment PotgMomentOf(const Snapshot& s) {
            if (s.replay || s.practice || !s.streams || !LocalPlayer(s) || !FightView::Supported()) return PotgMoment::None;
            if (s.winningTeam >= 0) {
                const bool recent = s.active || (s.finishedAt > 0 && std::time(nullptr) - s.finishedAt <= PotgAfterMatchSeconds);
                return showPotg.load(std::memory_order_relaxed) && recent ? PotgMoment::Match : PotgMoment::None;
            }
            return showPotr.load(std::memory_order_relaxed) && s.active && s.betweenRounds && !s.beforeFirstRound && BackInSpawn(s) ? PotgMoment::Round : PotgMoment::None;
        }

        void FollowPotgMoment(const Snapshot& s) {
            const PotgMoment moment = PotgMomentOf(s);
            if (moment == potg.moment && (moment == PotgMoment::None || s.session == potg.session)) return;
            if (potg.voiceToken) SoundPlayer::StopVoice(potg.voiceToken);
            if (potg.pictureTaken) KillcamLayer::Hide();
            potg = {};
            potg.moment = moment;
            potg.session = s.session;
            potg.seenAt = std::chrono::steady_clock::now();
        }

    } // namespace

    bool PotgShows(const Snapshot& s) {
        FollowPotgMoment(s);
        return potg.moment != PotgMoment::None && !potg.over;
    }

    namespace {
        std::optional<PlayOfTheGame::Play> PotgPlayFor(const Snapshot& s, PotgMoment moment) {
            const auto plays = PlayOfTheGame::Read(s.streams.get());
            if (!plays) return std::nullopt;
            if (moment == PotgMoment::Match) return plays->match.empty() ? std::nullopt : std::optional(plays->match.front());
            const auto* round = plays->RoundPlay(plays->RoundAt(s.seconds));
            return round ? std::optional(*round) : std::nullopt;
        }

        Fight PotgFight(const PlayOfTheGame::Play& play) {
            constexpr double PointsBefore = 2, PointsAfter = 2;
            Fight fight;
            fight.start = (std::max)(0.0, play.start - PointsBefore);
            fight.end = play.end + PointsAfter;
            fight.whole = true;
            fight.showsEveryone = true;
            return fight;
        }

        ChampionAssets::Look PotgLook(const Player& player) {
            return {player.profile, player.skin, player.weaponSkin, player.champion};
        }

        // Intros that need what isn't drawn here dance their first emote instead: Nyx's rises out of a void that fills the
        // screen, and VII's fades him in and out through a stealth material, so that he blinks.
        bool PotgIntroShows(const Player& player) {
            return player.champion != "Nyx" && player.champion != "VII";
        }

        // As the game's own stage shows them, in their lobby look.
        ChampionAssets::Look PotgStageLook(const Player& player) {
            auto look = PotgLook(player);
            look.lobby = true;
            return look;
        }

        std::shared_ptr<const ChampionAssets::Emote> PotgDanceOf(const ChampionAssets::Model& model) {
            if (model.lobbyIntro < 0) return nullptr;
            auto dance = std::make_shared<ChampionAssets::Emote>();
            dance->clips = model.clips;
            dance->start = model.lobbyIntro;
            dance->loop = model.lobbyRest;
            dance->scales = model.moves.scales;
            return dance;
        }

        float PotgMix(float from, float to, float share) {
            return from + (to - from) * share;
        }

        Position PotgEye(const PotgShow& show, float side, float share, float distance) {
            constexpr double RadiansPerDegree = 0.017453292519943;
            const double angle = (show.facing + side + PotgMix(PotgTurnFrom, PotgTurnTo, share)) * RadiansPerDegree;
            const double across = distance * show.halfHeight * show.size;
            return {show.spot.x + std::cos(angle) * across, show.spot.y + std::sin(angle) * across, show.spot.z + PotgMix(PotgEyeFrom, PotgEyeTo, share) * show.halfHeight * show.size};
        }

        Position PotgChestOf(const PotgShow& show) {
            return {show.spot.x, show.spot.y, show.spot.z + PotgChest * show.halfHeight};
        }

        std::array<Position, 3> PotgBody(const PotgShow& show) {
            return {Position{show.spot.x, show.spot.y, show.spot.z - 0.5 * show.halfHeight}, show.spot, PotgChestOf(show)};
        }

        bool StagePotg(const Snapshot& s, PotgShow& show, const std::map<int, FightPose::Track>& tracks) {
            const auto& play = *show.play;
            const auto look = PotgLook(KnownPlayer(s, play.player));
            const auto loaded = ChampionAssets::Read(look);
            if (loaded.model && loaded.model->halfHeight > 0) show.halfHeight = loaded.model->halfHeight;
            // The card's, so that they are there as it comes in.
            HudArt::RequestMovieArt(MovieArt::Art::PlayOfTheGame);
            HudArt::RequestMovieArt(MovieArt::Art::ChampionFrame);
            const Player& player = KnownPlayer(s, play.player);
            Titles::Request(player.title);
            // A clip's show has no voice in the game.
            if (show.voiceToken && IntroVoiceAllowed()) SoundPlayer::PrepareVoice(player.profile, player.skin, player.voicePref, !s.active);
            const auto world = ShotFlight::WorldCollision();
            ObjectiveMap::Request(s.map);
            const auto map = ObjectiveMap::Get(s.map);
            const auto onFloor = [&](const Position& at, double reach) -> std::optional<Position> {
                const auto hit = world ? world->Trace(at, {at.x, at.y, at.z - reach}) : std::nullopt;
                if (!hit) return std::nullopt;
                return Position{at.x, at.y, at.z - hit->fraction * reach + show.halfHeight + ChampionAssets::MeshBelowCylinder};
            };

            // The game's spots are at most 120 units over their floor, and a play can start high in a jump.
            constexpr double StageFloorReach = 160, PlayFloorReach = 1200;
            std::optional<Position> spot;
            if (map && map->playOfTheGame) {
                const auto& stage = *map->playOfTheGame;
                spot = onFloor({stage.at[0], stage.at[1], stage.at[2]}, StageFloorReach);
                if (spot) show.facing = stage.yaw;
            }
            if (!spot) {
                const auto track = tracks.find(play.player);
                const TrackRecord* point = track == tracks.end() ? nullptr : FightPose::PointAt(track->second, play.start);
                if (!point && track != tracks.end() && !track->second.points.empty()) point = track->second.points.data();
                if (point) {
                    const Position at{point->x, point->y, point->z};
                    spot = onFloor(at, PlayFloorReach).value_or(at);
                    show.facing = point->yaw;
                }
            }
            if (spot) show.spot = *spot;
            if (world) {
                constexpr std::array<float, 9> Sides{0, 35, -35, 70, -70, 110, -110, 150, -150};
                // Room for the camera that way, at least as near as it may come.
                const auto room = [&](float side, float share, float distance) {
                    const Position chest = PotgChestOf(show), eye = PotgEye(show, side, share, distance);
                    const auto hit = world->Trace(chest, eye);
                    return !hit || hit->fraction * std::hypot(eye.x - chest.x, eye.y - chest.y, eye.z - chest.z) >= PotgClosest * show.halfHeight;
                };
                const auto found = std::find_if(Sides.begin(), Sides.end(), [&](float side) { return room(side, 0, PotgFarthest) && room(side, 1, PotgNearest); });
                show.side = found == Sides.end() ? 0 : *found;
                // As far out as all of the champion stays in sight, nearer only for what lies before their legs and middle.
                const auto inSight = [&](float share, float planned) {
                    const Position eye = PotgEye(show, show.side, share, planned);
                    float distance = planned;
                    for (const Position& from : PotgBody(show))
                        if (const auto hit = world->Trace(from, eye)) distance = (std::min)(distance, planned * hit->fraction - PotgClearance / show.halfHeight);
                    return (std::max)(PotgClosest, distance);
                };
                show.farthest = inSight(0, PotgFarthest);
                show.nearest = (std::min)(show.farthest, inSight(1, PotgNearest));
            }
            // The dance is decided once staged, so staging waits for the stage's model or the emote too.
            bool danceRead = true;
            if (PotgIntroShows(player)) {
                const auto stageLook = PotgStageLook(player);
                ChampionAssets::Request(std::array{stageLook});
                const auto stage = ChampionAssets::Read(stageLook);
                // Asked for each time, as none is read before the stage's model is.
                if (stage.model) ChampionAssets::RequestMatchIntro(stageLook);
                danceRead = stage.status != ChampionAssets::Status::Loading && (!stage.model || ChampionAssets::ReadMatchIntro(stageLook).status != ChampionAssets::Status::Loading);
            } else if (const PlayerStreams* streams = s.StreamsOf(play.player); streams && !show.emote) {
                const auto loadouts = streams->emotes.View();
                // The loadout reaches the streams a moment into the match, after a play that starts with it.
                const auto* equipped = LastAt(loadouts, static_cast<float>(play.start));
                if (!equipped && !loadouts.empty()) equipped = loadouts.data();
                for (std::size_t slot = 0; equipped && slot < EmoteSlots && !show.emote; ++slot)
                    show.emote = equipped->items[slot];
            }
            if (show.emote) {
                // Asked for each time, as no emote is read before the champion's model is.
                ChampionAssets::RequestEmote(look, show.emote);
                danceRead = ChampionAssets::ReadEmote(look, show.emote) != nullptr;
            }
            return loaded.status != ChampionAssets::Status::Loading && danceRead && world && map;
        }

        constexpr float DirectedWidest = 100, LookDrop = 0.5f;

        constexpr double DuelClearEnough = 0.6, DuelSeenEnough = 0.5;

        constexpr std::array<float, 8> FrontSides{30, -30, 65, -65, 105, -105, 150, -150};

        // A move is tried turned round the player by these, each way round, until one stays clear of walls.
        constexpr std::array<float, 9> MoveTurns{0, 30, -30, 65, -65, 105, -105, 150, -150};

        constexpr std::array<double, 9> MoveChecks{0, 0.125, 0.25, 0.375, 0.5, 0.625, 0.75, 0.875, 1};

        constexpr double ClearEnough = 0.9;

        // How much, on average through a cut, enemies are in the player's fight for its moves to be set round them.
        constexpr double InFightEnough = 0.25;

        constexpr double PlaceSmoothing = 0.3, AimSmoothing = 0.5, FacingSmoothing = 0.8;

        constexpr double LookAhead = 1000;

        constexpr double TurnSeconds = 0.9, IntoEyesSeconds = 0.55, OutOfEyesSeconds = 0.7, ComeInShare = 0.6;

        constexpr double HudInSeconds = 0.5, HudOutSeconds = 0.35;

        constexpr double WallLookAhead = 0.45;

        // Where a player stands and faces, evened out over a spread of seconds either side of the moment, for a camera
        // that follows them from outside. The average is taken at steps short enough to follow a flick through its
        // turn, under a bell that ends at nothing: a few samples across the whole spread let each flick reach the
        // camera as one lurch a sample, and a bell cut off at its ends as one more where it came in and went out.
        std::optional<FightEyes> SmoothedEyes(const std::map<int, FightPose::Track>& tracks, const Player& player, double clock, double placeSpread, double aimSpread) {
            constexpr double RadiansPerDegree = 0.017453292519943;
            constexpr double Step = 1.0 / 96;
            // The bell reaches a little past the spread, so that ending at nothing leaves it as wide as it was.
            constexpr double Reach = 1.2;
            constexpr int JumpChecks = 6;
            auto eyes = EyesAt(tracks, player, clock);
            if (!eyes) return std::nullopt;
            const FightPose::Track& track = tracks.find(player.id)->second;
            const auto& points = track.points;
            // Where the track has a gap, as while they are dead, they stay where they last stood.
            const auto placeAt = [&points](double time) -> Position {
                if (const auto place = FightAim::PlaceAt(points, time)) return *place;
                const auto next = std::upper_bound(points.begin(), points.end(), time, [](double at, const TrackRecord& point) { return at < point.at; });
                const TrackRecord& nearest = next == points.begin() ? *next : next[-1];
                return {nearest.x, nearest.y, nearest.z};
            };
            const double edge = std::exp(-2.0);
            const auto weightAt = [edge](double share) { return std::exp(-2 * share * share) - edge; };

            // A teleport cuts the camera with the player, as the game's does, instead of gliding it across, and so does
            // a respawn: the place is averaged only as far as the nearest of either, each side.
            const double placeReach = placeSpread * Reach;
            double earliest = -placeReach, latest = placeReach;
            const auto broken = [&](double to) { return JumpsBetween(track, clock, to) || !FightAim::PlaceAt(points, to); };
            for (int check = 1; check <= JumpChecks; ++check) {
                const double apart = placeReach * check / JumpChecks;
                if (latest == placeReach && broken(clock + apart)) latest = placeReach * (check - 1) / JumpChecks;
                if (earliest == -placeReach && broken(clock - apart)) earliest = -placeReach * (check - 1) / JumpChecks;
            }

            Position place{};
            double placed = 0;
            const int placeSteps = (std::max)(1, static_cast<int>(std::ceil(placeReach / Step)));
            for (int step = -placeSteps + 1; step < placeSteps; ++step) {
                const double share = static_cast<double>(step) / placeSteps, apart = placeReach * share;
                if (apart < earliest || apart > latest) continue;
                const Position seen = placeAt(clock + apart);
                const double weight = weightAt(share);
                place = {place.x + seen.x * weight, place.y + seen.y * weight, place.z + seen.z * weight};
                placed += weight;
            }
            if (placed > 0) eyes->at = {place.x / placed, place.y / placed, place.z / placed + EyeHeight(player)};

            double along = 0, across = 0;
            const double aimReach = aimSpread * Reach;
            const int aimSteps = (std::max)(1, static_cast<int>(std::ceil(aimReach / Step)));
            for (int step = -aimSteps + 1; step < aimSteps; ++step) {
                const double share = static_cast<double>(step) / aimSteps;
                const auto seen = FightAim::KeptAt(track, clock + aimReach * share);
                if (!seen) continue;
                const double weight = weightAt(share);
                along += std::cos(seen->yaw * RadiansPerDegree) * weight;
                across += std::sin(seen->yaw * RadiansPerDegree) * weight;
            }
            if (along != 0 || across != 0) eyes->yaw = static_cast<float>(std::atan2(across, along) / RadiansPerDegree);
            return eyes;
        }

        struct ShotPlace {
            Position eye, look, pivot;
            float fieldOfView = 90, roll = 0, aperture = 0, inEyes = 0;
            float keep = 0;   // How firmly a shot of the whole fight keeps the player near the middle of the picture.
            float fitted = 1; // How much of the way out the whole fight asks for it stands.
            int opponent = 0; // Looked at past the player in a duel.
        };

        ShotPlace EyesPlace(const FightView::Camera& camera) {
            const double flat = std::cos(camera.pitch);
            const Position& eye = camera.target;
            return {eye, {eye.x + flat * std::cos(camera.yaw) * LookAhead, eye.y + flat * std::sin(camera.yaw) * LookAhead, eye.z + std::sin(camera.pitch) * LookAhead}, eye, camera.fieldOfView, camera.roll, 0, 1};
        }

        Position LookBetween(const Position& eye, const Position& from, const Position& to, double share) {
            const auto mix = [share](double a, double b) { return a + (b - a) * share; };
            const auto towards = [&eye](const Position& look) {
                const double x = look.x - eye.x, y = look.y - eye.y, z = look.z - eye.z, flat = std::hypot(x, y);
                return std::array<double, 3>{std::atan2(y, x), std::atan2(z, flat), std::hypot(flat, z)};
            };

            const auto [fromYaw, fromPitch, fromAway] = towards(from);
            const auto [toYaw, toPitch, toAway] = towards(to);
            const double yaw = fromYaw + std::remainder(toYaw - fromYaw, 2 * std::numbers::pi) * share, pitch = mix(fromPitch, toPitch), away = mix(fromAway, toAway);
            return {eye.x + std::cos(pitch) * std::cos(yaw) * away, eye.y + std::cos(pitch) * std::sin(yaw) * away, eye.z + std::sin(pitch) * away};
        }

        // Where someone is, or for a while after their track breaks off, as when they die, where it broke off, so that
        // they leave the fight where they fell as it lets go of them.
        std::optional<Position> HeldPlaceAt(std::span<const TrackRecord> points, double time) {
            constexpr double HeldFor = 3;
            if (const auto place = FightAim::PlaceAt(points, time)) return place;
            const auto next = std::upper_bound(points.begin(), points.end(), time, [](double at, const TrackRecord& point) { return at < point.at; });
            if (next == points.begin() || time - next[-1].at > HeldFor) return std::nullopt;
            return Position{next[-1].x, next[-1].y, next[-1].z};
        }

        struct FightPoint {
            Position at;
            double say = 0;
        };

        // The player, first, and the enemies in their fight at a moment, with its middle and how much any enemy is in it.
        struct FightFrame {
            std::array<FightPoint, 8> points{};
            std::size_t count = 0;
            Position center;
            double presence = 0;
        };

        FightFrame FightFrameAt(const std::vector<Fighter>& fighters, double fightFrom, const std::map<int, FightPose::Track>& tracks, const Position& player, double clock) {
            constexpr double PlayerSay = 1.5;
            constexpr std::array<double, 5> Around{-0.2, -0.1, 0, 0.1, 0.2};
            FightFrame fight;
            fight.points[fight.count++] = {player, PlayerSay};
            const double step = (clock - fightFrom) / FightStep;
            for (const Fighter& fighter : fighters) {
                if (fight.count == fight.points.size()) break;
                if (step < 0 || step >= fighter.say.size() - 1) continue;
                // A curve through the samples (Catmull-Rom) rather than straight lines between them, whose corners
                // turned the camera at a stroke where someone started to count.
                const auto i = static_cast<std::size_t>(step);
                const double t = step - i, a = fighter.say[i > 0 ? i - 1 : i], b = fighter.say[i], c = fighter.say[i + 1], d = fighter.say[i + 2 < fighter.say.size() ? i + 2 : i + 1];
                const double say = std::clamp(b + 0.5 * t * (c - a + t * (2 * a - 5 * b + 4 * c - d + t * (3 * (b - c) + d - a))), 0.0, 1.0);
                const auto track = tracks.find(fighter.id);
                if (say <= 0 || track == tracks.end()) continue;
                Position at{};
                int placed = 0;
                for (const double apart : Around) {
                    if (const auto place = HeldPlaceAt(track->second.points, clock + apart)) {
                        at = {at.x + place->x, at.y + place->y, at.z + place->z};
                        ++placed;
                    }
                }
                if (!placed) continue;
                fight.points[fight.count++] = {{at.x / placed, at.y / placed, at.z / placed}, say};
                fight.presence = (std::max)(fight.presence, say);
            }

            double total = 0;
            for (std::size_t i = 0; i < fight.count; ++i) {
                const FightPoint& point = fight.points[i];
                fight.center = {fight.center.x + point.at.x * point.say, fight.center.y + point.at.y * point.say, fight.center.z + point.at.z * point.say};
                total += point.say;
            }
            fight.center = {fight.center.x / total, fight.center.y / total, fight.center.z / total};
            return fight;
        }

        // How far from `center` a camera standing on the bearing `turn` (radians) must be for everyone in the fight to be
        // in the picture, each asked for as far as they are in it: someone across the picture needs it farther out, and
        // someone beyond the middle, seen past the player, much less. A rounded greatest of their asks keeps it smooth
        // as they come and go.
        double FightFitOut(const FightFrame& fight, const Position& center, double turn, double fieldOfView, float halfHeight) {
            constexpr double RadiansPerDegree = 0.017453292519943;
            constexpr double Body = 1.5;
            constexpr double InFromEdge = 0.8;
            const double halfAcross = std::tan(fieldOfView * 0.5 * RadiansPerDegree) * InFromEdge;
            const double backX = std::cos(turn), backY = std::sin(turn);
            double fourth = 0;
            for (std::size_t i = 0; i < fight.count; ++i) {
                const FightPoint& point = fight.points[i];
                const double x = point.at.x - center.x, y = point.at.y - center.y;
                // Across the picture rounded off by their body, so that someone crossing the middle doesn't turn the
                // camera back at a stroke.
                const double beyond = -(x * backX + y * backY), across = std::hypot(y * backX - x * backY, Body * halfHeight);
                const double ask = (across / halfAcross - beyond) * (std::min)(1.0, point.say);
                if (ask > 0) fourth += ask * ask * ask * ask;
            }
            return std::sqrt(std::sqrt(fourth));
        }

        // The lesser and greater of two, rounded over `soft` either side of where they cross, so a camera limited by one
        // and then the other doesn't change speed at a stroke.
        double SoftMin(double a, double b, double soft) {
            return (a + b - std::sqrt((a - b) * (a - b) + soft * soft)) / 2;
        }

        double SoftMax(double a, double b, double soft) {
            return (a + b + std::sqrt((a - b) * (a - b) + soft * soft)) / 2;
        }

        double Eased(Ease ease, double u) {
            constexpr double LongestOn = 0.5;
            const double t = std::clamp(u, 0.0, 1.0);
            // Past its end a move into the eyes goes on as it arrived while the eyes take over, so it doesn't stop dead.
            if (ease == Ease::In) return t * t * (2 - t) + std::clamp(u - 1, 0.0, LongestOn);
            if (ease == Ease::Out) return 1 - (1 - t) * (1 - t) * (1 + t);
            return t * t * (3 - 2 * t);
        }

        Position PivotOf(const FightEyes& eyes, float halfHeight) {
            return {eyes.at.x, eyes.at.y, eyes.at.z - LookDrop * halfHeight};
        }

        // What a move goes round a share u of the way through its cut: the player, widened by the station's say towards
        // the middle of the fight.
        std::pair<Position, double> MiddleAt(const FightEyes& eyes, const FightFrame& fight, float halfHeight, const Framing& framing, double u) {
            const double e = Eased(framing.ease, u);
            const double wide = std::clamp(framing.from.fight + (framing.to.fight - framing.from.fight) * e, 0.0, 1.0);
            const Position player = PivotOf(eyes, halfHeight);
            return {{player.x + (fight.center.x - player.x) * wide, player.y + (fight.center.y - player.y) * wide, player.z + (fight.center.z - player.z) * wide}, wide};
        }

        // The move's place a share u of the way through its cut. Widened to the fight it goes round the fight's middle,
        // out far enough to take all of it in, but never too far behind the player, a little higher the farther back
        // from them, to see over them, and looks between the middle and the player so that they stay the heart of it.
        ShotPlace MovingPlace(const FightEyes& eyes, const FightEyes* opponent, const FightFrame& fight, float halfHeight, const Framing& framing, double u) {
            constexpr double RadiansPerDegree = 0.017453292519943;
            constexpr double Farthest = 15;
            constexpr double Rounding = 3;
            constexpr double RiseOut = 0.3;
            constexpr double TowardPlayer = 0.3;
            const double e = Eased(framing.ease, u);
            const auto mix = [e](double a, double b) { return a + (b - a) * e; };
            const Station &from = framing.from, &to = framing.to;
            const bool atOpponent = framing.atOpponent && opponent;
            const double anchor = framing.anchor == Anchor::Facing ? eyes.yaw : 0;
            const auto [center, wide] = MiddleAt(eyes, fight, halfHeight, framing, u);

            ShotPlace place;
            place.pivot = PivotOf(eyes, halfHeight);
            const Position& player = place.pivot;
            const Position looked{center.x + (player.x - center.x) * TowardPlayer, center.y + (player.y - center.y) * TowardPlayer, center.z + (player.z - center.z) * TowardPlayer};
            const double fieldOfView = mix(from.fieldOfView, to.fieldOfView);
            const double turn = (anchor + from.turn + std::remainder(to.turn - from.turn, 360.0) * e) * RadiansPerDegree;
            const double planned = (std::max)(0.0, mix(from.out, to.out) - framing.dip * std::sin(std::numbers::pi * e)) * halfHeight;
            const double fits = FightFitOut(fight, center, turn, fieldOfView, halfHeight);
            const double playerNearer = (player.x - center.x) * std::cos(turn) + (player.y - center.y) * std::sin(turn);
            const double farthest = (std::max)(planned, Farthest * halfHeight + playerNearer);
            const double rounding = Rounding * halfHeight;
            const double out = planned + wide * (SoftMin(farthest, SoftMax(planned, fits, rounding), rounding) - planned);
            const double up = mix(from.up, to.up) * halfHeight + RiseOut * (std::max)(0.0, out - playerNearer - planned);
            place.eye = {center.x + std::cos(turn) * out, center.y + std::sin(turn) * out, eyes.at.z + (center.z - player.z) + up};
            const double facing = eyes.yaw * RadiansPerDegree;
            const Position ahead{place.eye.x + std::cos(facing) * LookAhead, place.eye.y + std::sin(facing) * LookAhead, place.eye.z};
            const double along = std::clamp(mix(from.along, to.along), 0.0, 1.0);
            place.look = LookBetween(place.eye, looked, ahead, along);
            if (atOpponent) {
                // Most of the way from the player to their opponent, but never so far that an opponent far off or far
                // below turns the player out of the picture.
                constexpr double TowardOpponent = 0.65, PlayerOffMiddle = 10 * RadiansPerDegree;
                const Position them{opponent->at.x, opponent->at.y, opponent->at.z - LookDrop * halfHeight};
                const auto way = [&place](const Position& at) {
                    const double x = at.x - place.eye.x, y = at.y - place.eye.y, z = at.z - place.eye.z, length = (std::max)(1.0, std::hypot(x, y, z));
                    return std::array<double, 3>{x / length, y / length, z / length};
                };
                const auto [px, py, pz] = way(place.pivot);
                const auto [ox, oy, oz] = way(them);
                const double apart = std::acos(std::clamp(px * ox + py * oy + pz * oz, -1.0, 1.0));
                place.look = LookBetween(place.eye, place.pivot, them, apart > 0 ? (std::min)(TowardOpponent, PlayerOffMiddle / apart) : 0);
            }
            place.fieldOfView = static_cast<float>(fieldOfView);
            // A duel, and any fight, keep everyone in it sharp.
            place.aperture = atOpponent ? 0 : static_cast<float>((1 - along) * (1 - (std::max)(wide, fight.presence)));
            place.keep = static_cast<float>(wide);
            place.fitted = static_cast<float>(1 - wide * (1 - (std::min)(1.0, out / (std::max)(1.0, fits))));
            return place;
        }

        ShotPlace Between(const ShotPlace& from, const ShotPlace& to, double share) {
            const auto mix = [share](double a, double b) { return a + (b - a) * share; };
            const auto turned = [share](double a, double b) { return a + std::remainder(b - a, 2 * std::numbers::pi) * share; };
            const auto out = [](const ShotPlace& place) { return std::hypot(place.eye.x - place.pivot.x, place.eye.y - place.pivot.y); };
            const auto bearing = [&out](const ShotPlace& place) { return out(place) >= 1 ? std::atan2(place.eye.y - place.pivot.y, place.eye.x - place.pivot.x) : std::atan2(place.look.y - place.eye.y, place.look.x - place.eye.x) + std::numbers::pi; };
            const double turn = turned(bearing(from), bearing(to)), reach = mix(out(from), out(to));
            ShotPlace place;
            place.pivot = {mix(from.pivot.x, to.pivot.x), mix(from.pivot.y, to.pivot.y), mix(from.pivot.z, to.pivot.z)};
            place.eye = {place.pivot.x + std::cos(turn) * reach, place.pivot.y + std::sin(turn) * reach, place.pivot.z + mix(from.eye.z - from.pivot.z, to.eye.z - to.pivot.z)};
            place.look = LookBetween(place.eye, from.look, to.look, share);
            place.fieldOfView = static_cast<float>(mix(from.fieldOfView, to.fieldOfView));
            place.roll = static_cast<float>(mix(from.roll, to.roll));
            place.aperture = static_cast<float>(mix(from.aperture, to.aperture));
            place.inEyes = static_cast<float>(mix(from.inEyes, to.inEyes));
            place.keep = static_cast<float>(mix(from.keep, to.keep));
            place.opponent = to.opponent ? to.opponent : from.opponent;
            return place;
        }

        FightView::Camera Framed(const ShotPlace& place, double clear) {
            constexpr double RadiansPerDegree = 0.017453292519943;
            constexpr double KeptOff = 12 * RadiansPerDegree;
            const Position& pivot = place.pivot;
            const Position eye{pivot.x + (place.eye.x - pivot.x) * clear, pivot.y + (place.eye.y - pivot.y) * clear, pivot.z + (place.eye.z - pivot.z) * clear};
            Position look = place.look;
            // A shot of the whole fight looks at its middle, but where it can't go out far enough to take it all in, or a
            // wall pulls it in, the player stays in the picture before the rest of the fight does.
            if (place.keep > 0) {
                const auto way = [&eye](const Position& at) {
                    const double x = at.x - eye.x, y = at.y - eye.y, z = at.z - eye.z, length = (std::max)(1.0, std::hypot(x, y, z));
                    return std::array<double, 3>{x / length, y / length, z / length};
                };
                const auto [px, py, pz] = way(pivot);
                const auto [lx, ly, lz] = way(look);
                const double off = std::acos(std::clamp(px * lx + py * ly + pz * lz, -1.0, 1.0)), allowed = KeptOff / place.keep;
                if (off > 0) look = LookBetween(eye, pivot, look, std::clamp(SoftMin(off, allowed, KeptOff / 2) / off, 0.0, 1.0));
            }
            const double planned = std::hypot(place.eye.x - pivot.x, place.eye.y - pivot.y, place.eye.z - pivot.z);
            const double widened = planned > 1 ? 1 + (planned / (std::max)(1.0, clear * planned) - 1) * (1 - place.inEyes) : 1;
            const double widest = (std::max)(DirectedWidest, place.fieldOfView);
            const double halfAcross = (std::min)(std::tan(place.fieldOfView * 0.5 * RadiansPerDegree) * widened, std::tan(widest * 0.5 * RadiansPerDegree));
            auto camera = FightView::ThroughEyes(eye, static_cast<float>(std::atan2(look.y - eye.y, look.x - eye.x) / RadiansPerDegree), static_cast<float>(std::atan2(look.z - eye.z, std::hypot(look.x - eye.x, look.y - eye.y)) / RadiansPerDegree));
            camera.fieldOfView = static_cast<float>(2 * std::atan(halfAcross) / RadiansPerDegree);
            camera.roll = place.roll;
            camera.focus = place.aperture > 0 ? static_cast<float>(std::hypot(pivot.x - eye.x, pivot.y - eye.y, pivot.z - eye.z)) : 0;
            camera.aperture = place.aperture;
            return camera;
        }

        double ClearShare(const ShotPlace& place) {
            return Detail::ClearShare(place.pivot, place.eye);
        }

        bool InSight(const Position& from, const Position& to) {
            const auto world = ShotFlight::WorldCollision();
            return !world || !world->Trace(from, to);
        }

        FightFrame FightFrameAt(const PotgShow& show, const std::map<int, FightPose::Track>& tracks, const FightEyes& eyes, double clock) {
            return FightFrameAt(show.fighters, show.fightFrom, tracks, PivotOf(eyes, show.halfHeight), clock);
        }

        // Where the player, whom a duel looks at, and the fight around them are at one of a cut's checks.
        struct MoveCheck {
            double u = 0;
            FightEyes eyes;
            std::optional<FightEyes> opponent;
            FightFrame fight;
        };

        std::vector<MoveCheck> MoveChecksOf(const PotgShow& show, const std::map<int, FightPose::Track>& tracks, const Player& player, const Player* opponent, double from, double to) {
            std::vector<MoveCheck> checks;
            for (const double u : MoveChecks) {
                const double at = from + (to - from) * u;
                const auto eyes = SmoothedEyes(tracks, player, at, PlaceSmoothing, FacingSmoothing);
                if (!eyes) continue;
                checks.push_back({u, *eyes, opponent ? SmoothedEyes(tracks, *opponent, at, PlaceSmoothing, AimSmoothing) : std::nullopt, FightFrameAt(show, tracks, *eyes, at)});
            }
            return checks;
        }

        // How well a move keeps the player in view through its checks: the least share of the way out to them, to either
        // side of them, or to the middle of the fight it frames that is clear, or for a duel, the share of the checks that
        // see the opponent past a clear shoulder. The sides keep a pillar that only just misses them from filling the
        // picture.
        double FramingScore(const std::vector<MoveCheck>& checks, float halfHeight, const Framing& framing) {
            constexpr double Beside = 1.2;
            if (checks.empty()) return 0;
            double least = 1;
            int seen = 0;
            for (const MoveCheck& check : checks) {
                const ShotPlace place = MovingPlace(check.eyes, check.opponent ? &*check.opponent : nullptr, check.fight, halfHeight, framing, check.u);
                const double clear = ClearShare(place);
                const double outX = place.eye.x - place.pivot.x, outY = place.eye.y - place.pivot.y, out = (std::max)(1.0, std::hypot(outX, outY));
                const double asideX = -outY / out * Beside * halfHeight, asideY = outX / out * Beside * halfHeight;
                const double left = Detail::ClearShare({place.pivot.x + asideX, place.pivot.y + asideY, place.pivot.z}, place.eye);
                const double right = Detail::ClearShare({place.pivot.x - asideX, place.pivot.y - asideY, place.pivot.z}, place.eye);
                const auto [middle, wide] = MiddleAt(check.eyes, check.fight, halfHeight, framing, check.u);
                const double toMiddle = wide > 0 ? Detail::ClearShare(middle, place.eye) : 1;
                least = (std::min)({least, clear, left, right, toMiddle, static_cast<double>(place.fitted)});
                if (check.opponent && clear >= DuelClearEnough && InSight(ClearOfWalls(place.pivot, place.eye), place.look)) ++seen;
            }
            return framing.atOpponent ? static_cast<double>(seen) / checks.size() : least;
        }

        // What a cut's move is set from: the way the player faces as it starts and ends, the way they cover ground and
        // the way from their opponent to them through it, in degrees; whether the eyes follow it, and whether it is the
        // play's second duel. A duel's camera keeps to one bearing, so that a player darting past their opponent doesn't
        // whip it round with them.
        struct MoveBasis {
            float facing = 0;
            float faced = 0;
            float heading = 0;
            float fromOpponent = 0;
            bool intoEyes = false;
            bool laterDuel = false;
        };

        // A shot's move, turned round the player by `turn` degrees and mirrored for `way` -1. Its end at the eyes
        // stays straight behind them.
        Framing MoveOf(PlayDirector::Shot shot, const MoveBasis& basis, float turn, float way) {
            using PlayDirector::Shot;
            const float behind = basis.facing + 180 + turn, behindAtEnd = basis.faced + 180;
            switch (shot) {
                case Shot::PushIn:
                    return {{behind + 25 * way, 9.0f, 2.2f, 66, 0, 1}, {behindAtEnd + 6 * way, 3.2f, 0.9f, 56, 0.8f}, Anchor::World, Ease::In};
                case Shot::PullOut:
                    return {{basis.facing + 180 + 6 * way, 3.2f, 0.9f, 60, 0.8f}, {behind + 50 * way, 8.5f, 4.0f, 64, 0, 1}, Anchor::World, Ease::Out};
                case Shot::Crane:
                    if (basis.intoEyes) return {{behind + 35 * way, 4.5f, 5.5f, 66, 0, 1}, {behindAtEnd + 8 * way, 3.4f, 0.9f, 58, 0.8f}, Anchor::World, Ease::In};
                    return {{behind + 45 * way, 4.5f, -0.3f, 60, 0, 0.4f}, {behind + 65 * way, 6.5f, 5.0f, 66, 0, 1}};
                case Shot::FlyBy:
                    return {{basis.facing + turn + 110 * way, 8.0f, 3.0f, 62, 0, 1}, {basis.facing + turn - 40 * way, 8.0f, 2.2f, 62, 0, 1}, Anchor::World, Ease::Both, 4.0f};
                case Shot::Track:
                    return {{basis.heading + turn + 95 * way, 5.0f, 0.7f, 56, 0, 1}, {basis.heading + turn + 55 * way, 5.4f, 0.9f, 54, 0, 1}};
                case Shot::Front:
                    return {{turn + 30 * way, 7.5f, -0.6f, 70}, {turn + 60 * way, 4.8f, 0.4f, 56}, Anchor::Facing};
                case Shot::Duel: {
                    const float away = basis.fromOpponent;
                    if (basis.laterDuel) return {{away + 38 * way, 4.8f, 1.0f, 64}, {away + 12 * way, 4.6f, 0.9f, 60}, Anchor::World, Ease::Both, 0, true};
                    return {{away + 22 * way, 6.6f, 1.3f, 68}, {away + 15 * way, 4.3f, 0.9f, 58}, Anchor::World, Ease::Both, 0, true};
                }
                default:
                    return {{behind + 30 * way, 5.4f, 1.4f, 58, 0, 1}, {behind + 80 * way, 5.0f, 1.1f, 54, 0, 1}};
            }
        }

        PlayDirector::Moments PlayMoments(const Snapshot& s, const PlayOfTheGame::Play& play, const std::map<int, FightPose::Track>& tracks) {
            const Player& player = KnownPlayer(s, play.player);
            PlayDirector::Moments moments{play.start, play.end};
            for (const auto& kill : s.killLog)
                if (kill.killer == play.player && kill.victim != play.player && kill.at >= play.start && kill.at <= play.end) moments.kills.push_back(kill.at);
            for (const auto& use : s.ultimates)
                if (use.player == play.player && use.at >= play.start && use.at <= play.end) moments.ultimates.push_back(use.at);
            if (const int slot = s.streams ? SlotOfPlayer(s, play.player) : -1; slot >= 0) {
                const auto ids = s.streams->PlayerIds();
                for (const auto& hit : Window(s.streams->Combat().View(), static_cast<float>(play.start), static_cast<float>(play.end))) {
                    if (!HitCode(hit) || hit.source != slot) continue;
                    const Player* target = hit.target < ids.size() ? PlayerById(s, ids[hit.target]) : nullptr;
                    moments.hits.push_back({hit.at, target && target->team != player.team ? target->id : 0});
                }
            }

            // On the move: farther in a whole second than a champion runs, strafing back and forth counting little.
            constexpr double Step = 0.25, Second = 1, RunSpeed = 400;
            if (const auto track = tracks.find(play.player); track != tracks.end()) {
                const auto& points = track->second.points;
                for (double at = play.start; at + Second <= play.end; at += Step) {
                    const auto from = FightAim::PlaceAt(points, at), to = FightAim::PlaceAt(points, at + Second);
                    if (!from || !to || JumpsBetween(track->second, at, at + Second) || std::hypot(to->x - from->x, to->y - from->y) < RunSpeed * Second) continue;
                    if (!moments.runs.empty() && moments.runs.back().to >= at) {
                        moments.runs.back().to = at + Second;
                    } else {
                        moments.runs.push_back({at, at + Second});
                    }
                }
            }

            std::sort(moments.kills.begin(), moments.kills.end());
            std::sort(moments.ultimates.begin(), moments.ultimates.end());
            return moments;
        }

        // The enemies in the player's fight through the play, a little before and after it too: those who trade hits
        // with them either way, and those in their sights with nothing in between. Each counts on for a while either
        // side, so that flicking between enemies or a gap in the shooting doesn't drop anyone from the picture, and less
        // the farther they are from the player.
        std::vector<Fighter> FightersOf(const Snapshot& s, const PlayOfTheGame::Play& play, const std::map<int, FightPose::Track>& tracks, float halfHeight) {
            constexpr double RadiansPerDegree = 0.017453292519943;
            constexpr double InSights = 6 * RadiansPerDegree;
            constexpr double OutOfSights = 18 * RadiansPerDegree;
            constexpr double Hold = 1.5;
            constexpr double Near = 2500;
            constexpr double Far = 4500;
            const auto bell = [](double x) {
                const double t = std::clamp(x, 0.0, 1.0);
                return 1 - t * t * (3 - 2 * t);
            };

            const Player& player = KnownPlayer(s, play.player);
            const double from = play.start - FightAround;
            const auto count = static_cast<std::size_t>((play.end + FightAround - from) / FightStep) + 1;
            const auto indexOf = [&](double at) { return static_cast<std::size_t>(std::clamp(std::lround((at - from) / FightStep), 0L, static_cast<long>(count) - 1)); };
            std::map<int, std::vector<float>> raw;
            const auto rawOf = [&](int id) -> std::vector<float>& {
                auto& say = raw[id];
                say.resize(count);
                return say;
            };

            if (const int slot = s.streams ? SlotOfPlayer(s, play.player) : -1; slot >= 0) {
                const auto ids = s.streams->PlayerIds();
                for (const auto& hit : Window(s.streams->Combat().View(), static_cast<float>(from), static_cast<float>(play.end + FightAround))) {
                    if (!HitCode(hit) || (hit.source != slot) == (hit.target != slot)) continue;
                    const std::uint8_t other = hit.source == slot ? hit.target : hit.source;
                    const Player* enemy = other < ids.size() ? PlayerById(s, ids[other]) : nullptr;
                    if (enemy && enemy->team != player.team) rawOf(enemy->id)[indexOf(hit.at)] = 1;
                }
            }

            std::vector<Position> players(count);
            std::vector<double> yaws(count), pitches(count);
            std::vector<bool> seeing(count);
            for (std::size_t i = 0; i < count; ++i) {
                if (const auto eyes = SmoothedEyes(tracks, player, from + i * FightStep, PlaceSmoothing, AimSmoothing)) {
                    players[i] = eyes->at;
                    yaws[i] = eyes->yaw * RadiansPerDegree;
                    pitches[i] = eyes->pitch * RadiansPerDegree;
                    seeing[i] = true;
                }
            }

            std::vector<Fighter> fighters;
            for (const auto& [id, enemy] : s.players) {
                const auto track = tracks.find(id);
                if (enemy.team == player.team || track == tracks.end()) continue;
                auto& say = rawOf(id);
                std::vector<double> nearness(count);
                for (std::size_t i = 0; i < count; ++i) {
                    const auto at = HeldPlaceAt(track->second.points, from + i * FightStep);
                    if (!seeing[i] || !at) continue;
                    const Position& eye = players[i];
                    const double x = at->x - eye.x, y = at->y - eye.y, z = at->z - eye.z, flat = std::hypot(x, y), away = (std::max)(1.0, std::hypot(flat, z));
                    nearness[i] = bell((flat - Near) / (Far - Near));
                    const double aimX = std::cos(pitches[i]) * std::cos(yaws[i]), aimY = std::cos(pitches[i]) * std::sin(yaws[i]), aimZ = std::sin(pitches[i]);
                    const double off = std::acos(std::clamp((aimX * x + aimY * y + aimZ * z) / away, -1.0, 1.0)) - std::atan(halfHeight / away);
                    const double aimed = bell((off - InSights) / (OutOfSights - InSights));
                    if (aimed > say[i] && InSight(eye, *at)) say[i] = static_cast<float>(aimed);
                }

                const auto reach = static_cast<std::ptrdiff_t>(Hold / FightStep);
                std::vector<float> held(count);
                bool any = false;
                for (std::size_t i = 0; i < count; ++i) {
                    double most = 0;
                    for (std::ptrdiff_t j = (std::max)(std::ptrdiff_t{0}, static_cast<std::ptrdiff_t>(i) - reach); j <= (std::min)(static_cast<std::ptrdiff_t>(count) - 1, static_cast<std::ptrdiff_t>(i) + reach); ++j)
                        most = (std::max)(most, say[j] * bell(std::abs(j - static_cast<std::ptrdiff_t>(i)) * FightStep / Hold));
                    held[i] = static_cast<float>(most * nearness[i]);
                    any = any || held[i] > 0;
                }
                if (any) fighters.push_back({id, std::move(held)});
            }
            return fighters;
        }

        void DirectPlay(const Snapshot& s, PotgShow& show, const std::map<int, FightPose::Track>& tracks, PlayDirector::Pace pace) {
            using PlayDirector::Shot;
            constexpr double RadiansPerDegree = 0.017453292519943, Standing = 100;
            const Player& player = KnownPlayer(s, show.play->player);
            show.fighters = FightersOf(s, *show.play, tracks, show.halfHeight);
            show.fightFrom = show.play->start - FightAround;
            const auto& plan = show.directed.emplace(PlayDirector::Make(PlayMoments(s, *show.play, tracks), pace));
            const float halfHeight = show.halfHeight;
            show.framings.assign(plan.cuts.size(), {});
            // Moves go round each way in turn.
            float way = -1;
            int duels = 0;
            for (std::size_t i = 0; i < plan.cuts.size(); ++i) {
                const auto& cut = plan.cuts[i];
                if (cut.shot == Shot::Eyes) continue;
                const Player* opponent = cut.shot == Shot::Duel ? PlayerById(s, cut.opponent) : nullptr;
                const auto checks = MoveChecksOf(show, tracks, player, opponent, cut.at, plan.EndOf(i));
                if (checks.empty()) continue;
                const Position &first = checks.front().eyes.at, &last = checks.back().eyes.at;
                MoveBasis basis{checks.front().eyes.yaw, checks.back().eyes.yaw, checks.front().eyes.yaw};
                if (std::hypot(last.x - first.x, last.y - first.y) >= Standing) basis.heading = static_cast<float>(std::atan2(last.y - first.y, last.x - first.x) / RadiansPerDegree);
                // In a fight, moves start from the way to its middle rather than the way the player faces, so that they
                // begin behind the player looking past them at whom they fight.
                double presence = 0, towardX = 0, towardY = 0;
                for (const MoveCheck& check : checks) {
                    presence += check.fight.presence / checks.size();
                    const double dx = check.fight.center.x - check.eyes.at.x, dy = check.fight.center.y - check.eyes.at.y;
                    towardX += dx * check.fight.presence;
                    towardY += dy * check.fight.presence;
                }
                const bool inFight = presence >= InFightEnough;
                if (inFight && (towardX != 0 || towardY != 0)) basis.facing = static_cast<float>(std::atan2(towardY, towardX) / RadiansPerDegree);
                double awayX = 0, awayY = 0;
                for (const MoveCheck& check : checks) {
                    if (!check.opponent) continue;
                    const double dx = check.eyes.at.x - check.opponent->at.x, dy = check.eyes.at.y - check.opponent->at.y, apart = std::hypot(dx, dy);
                    if (apart < 1) continue;
                    awayX += dx / apart;
                    awayY += dy / apart;
                }
                if (awayX != 0 || awayY != 0) basis.fromOpponent = static_cast<float>(std::atan2(awayY, awayX) / RadiansPerDegree);
                basis.intoEyes = i + 1 < plan.cuts.size() && plan.cuts[i + 1].shot == Shot::Eyes;
                basis.laterDuel = cut.shot == Shot::Duel && duels++ % 2 == 1;
                way = -way;

                // The first move turned and mirrored clear enough, else the clearest.
                const auto clearest = [&](Shot shot, std::span<const float> turns, double enough) {
                    Framing best;
                    double bestScore = -1;
                    for (const float turn : turns) {
                        for (const float mirrored : {way, -way}) {
                            const Framing framing = MoveOf(shot, basis, turn, mirrored);
                            const double score = FramingScore(checks, halfHeight, framing);
                            if (score > bestScore) {
                                best = framing;
                                bestScore = score;
                            }
                            if (score >= enough) return std::pair(best, bestScore);
                        }
                    }
                    return std::pair(best, bestScore);
                };

                if (cut.shot == Shot::Duel) {
                    constexpr std::array<float, 1> Straight{0};
                    const auto [framing, seen] = clearest(Shot::Duel, Straight, 1);
                    if (seen >= DuelSeenEnough) {
                        show.framings[i] = framing;
                        continue;
                    }
                }
                // An ultimate seen from the front would turn its back on whom it is aimed at.
                const bool orbit = cut.shot == Shot::Duel || (cut.shot == Shot::Front && inFight);
                show.framings[i] = clearest(orbit ? Shot::Orbit : cut.shot, MoveTurns, ClearEnough).first;
            }
        }

        constexpr float HeroDistance = 3.6f, HeroRise = 0.4f, HeroFieldOfView = 55, HeroRightOfMiddle = 0.28f;

        std::optional<ShotPlace> HeroPlace(const Snapshot& s, const PotgShow& show, const std::map<int, FightPose::Track>& tracks, float side, double clock, double farther = 1) {
            constexpr double RadiansPerDegree = 0.017453292519943;
            const auto eyes = SmoothedEyes(tracks, KnownPlayer(s, show.play->player), clock, PlaceSmoothing, FacingSmoothing);
            if (!eyes) return std::nullopt;
            const double angle = (eyes->yaw + side) * RadiansPerDegree, out = HeroDistance * show.halfHeight * farther;
            ShotPlace place;
            place.pivot = {eyes->at.x, eyes->at.y, eyes->at.z - LookDrop * show.halfHeight};
            place.eye = {eyes->at.x + std::cos(angle) * out, eyes->at.y + std::sin(angle) * out, eyes->at.z + HeroRise * show.halfHeight};
            // Looking past their left, so that they stand right of the middle.
            const double toward = std::atan2(place.pivot.y - place.eye.y, place.pivot.x - place.eye.x), aside = out * HeroRightOfMiddle * std::tan(HeroFieldOfView * 0.5 * RadiansPerDegree);
            place.look = {place.pivot.x + std::sin(toward) * aside, place.pivot.y - std::cos(toward) * aside, place.pivot.z};
            place.fieldOfView = HeroFieldOfView;
            place.aperture = 1;
            return place;
        }

        std::optional<float> HeroSideOf(const Snapshot& s, const PotgShow& show, const std::map<int, FightPose::Track>& tracks) {
            std::optional<float> chosen;
            double roomiest = -1;
            for (const float side : FrontSides) {
                const auto place = HeroPlace(s, show, tracks, side, show.play->start);
                if (!place) return std::nullopt;
                const double room = Detail::ClearShare(place->pivot, place->eye);
                if (room >= ClearEnough && InSight(place->eye, place->pivot)) return side;
                if (room > roomiest) {
                    roomiest = room;
                    chosen = side;
                }
            }
            return chosen;
        }

        std::optional<ShotPlace> PlaceOfCut(const Snapshot& s, const PotgShow& show, const std::map<int, FightPose::Track>& tracks, std::size_t index, double clock, bool exactEyes) {
            const auto& cut = show.directed->cuts[index];
            const Player& player = KnownPlayer(s, show.play->player);
            if (cut.shot == PlayDirector::Shot::Eyes) {
                if (exactEyes) {
                    const auto camera = OwnEyesCamera(s, tracks, player, clock);
                    return camera ? std::optional(EyesPlace(*camera)) : std::nullopt;
                }
                const auto eyes = EyesAt(tracks, player, clock);
                return eyes ? std::optional(EyesPlace(FightView::ThroughEyes(eyes->at, eyes->yaw, eyes->pitch))) : std::nullopt;
            }
            const auto eyes = SmoothedEyes(tracks, player, clock, PlaceSmoothing, FacingSmoothing);
            if (!eyes) return std::nullopt;
            const Framing& framing = show.framings[index];
            std::optional<FightEyes> theirs;
            if (framing.atOpponent)
                if (const Player* opponent = PlayerById(s, cut.opponent)) theirs = SmoothedEyes(tracks, *opponent, clock, PlaceSmoothing, AimSmoothing);
            const double from = cut.at, to = show.directed->EndOf(index);
            ShotPlace place = MovingPlace(*eyes, theirs ? &*theirs : nullptr, FightFrameAt(show, tracks, *eyes, clock), show.halfHeight, framing, (clock - from) / (std::max)(0.01, to - from));
            if (theirs) place.opponent = cut.opponent;
            return place;
        }

        double ComingIn(const PlayDirector::Plan& plan, std::size_t index) {
            using PlayDirector::Shot;
            if (index == 0) return 0;
            const Shot shot = plan.cuts[index].shot, before = plan.cuts[index - 1].shot;
            const double seconds = shot == Shot::Eyes ? IntoEyesSeconds : before == Shot::Eyes ? OutOfEyesSeconds : TurnSeconds;
            return (std::min)(seconds, ComeInShare * (plan.EndOf(index) - plan.cuts[index].at));
        }

        struct DirectedMoment {
            std::size_t cut = 0;
            double come = 1;
            float hud = 1;
        };

        double FromHeroSeconds(const PotgShow& show) {
            const bool eyesFirst = !show.directed || show.directed->cuts.empty() || show.directed->cuts.front().shot == PlayDirector::Shot::Eyes;
            return eyesFirst ? IntoEyesSeconds : TurnSeconds;
        }

        DirectedMoment MomentOf(const PotgShow& show, double clock) {
            const auto& plan = *show.directed;
            DirectedMoment moment;
            moment.cut = static_cast<std::size_t>(&plan.CutAt(clock) - plan.cuts.data());
            const auto& cut = plan.cuts[moment.cut];
            const double coming = ComingIn(plan, moment.cut);
            if (coming > 0) {
                const double t = std::clamp((clock - cut.at) / coming, 0.0, 1.0);
                moment.come = t * t * t * (t * (t * 6 - 15) + 10);
            }
            if (cut.shot == PlayDirector::Shot::Eyes) {
                const double next = moment.cut + 1 < plan.cuts.size() ? plan.cuts[moment.cut + 1].at : std::numeric_limits<double>::infinity();
                const double arrived = cut.at + (moment.cut == 0 && show.heroSide ? FromHeroSeconds(show) : coming), leaves = (std::min)(next, show.flyAway.value_or(next));
                moment.hud = static_cast<float>(std::clamp((std::min)((clock - arrived) / HudInSeconds, (leaves - clock) / HudOutSeconds), 0.0, 1.0));
            }
            return moment;
        }

        void FlyAwayOf(const Snapshot& s, PotgShow& show, const std::map<int, FightPose::Track>& tracks) {
            constexpr double ShortestFlight = 0.8, Step = 0.05, SpawnJump = 1000;
            const auto kills = PlayMoments(s, *show.play, tracks).kills;
            if (kills.empty()) return;
            const double from = kills.back() + FlyAfterKill;
            show.flyAway = from;
            show.flySeconds = show.goesHome ? HomeSeconds : FlySeconds;
            if (show.goesHome) return;
            const Player& player = KnownPlayer(s, show.play->player);
            const auto stood = EyesAt(tracks, player, from);
            for (double at = from + Step; stood && at <= from + FlySeconds; at += Step) {
                const auto eyes = EyesAt(tracks, player, at);
                if (!eyes || std::hypot(eyes->at.x - stood->at.x, eyes->at.y - stood->at.y) < SpawnJump) continue;
                show.flySeconds = (std::max)(ShortestFlight, at - Step - from);
                break;
            }
        }

        std::optional<ShotPlace> FlyAwayPlace(const Snapshot& s, const PotgShow& show, const std::map<int, FightPose::Track>& tracks, double clock) {
            constexpr double Rise = 36, Back = 4, TurnShare = 0.7;
            constexpr float FlyFieldOfView = 75;
            const auto left = OwnEyesCamera(s, tracks, KnownPlayer(s, show.play->player), *show.flyAway);
            if (!left) return std::nullopt;
            const ShotPlace eyes = EyesPlace(*left);
            const double t = std::clamp((clock - *show.flyAway) / show.flySeconds, 0.0, 1.0), turn = std::clamp(t / TurnShare, 0.0, 1.0), turned = turn * turn * (3 - 2 * turn);
            const double up = Rise * show.halfHeight * t * t * t, back = Back * show.halfHeight * t * t;
            ShotPlace place = eyes;
            place.eye = {eyes.eye.x - std::cos(left->yaw) * back, eyes.eye.y - std::sin(left->yaw) * back, eyes.eye.z + up};
            place.look = LookBetween(place.eye, eyes.look, {eyes.eye.x, eyes.eye.y, eyes.eye.z - LookDrop * show.halfHeight}, turned);
            place.fieldOfView = static_cast<float>(eyes.fieldOfView + (FlyFieldOfView - eyes.fieldOfView) * turned);
            place.roll = static_cast<float>(eyes.roll * (1 - turned));
            place.inEyes = static_cast<float>(1 - turned);
            return place;
        }

        std::optional<ShotPlace> PlannedWishAt(const Snapshot& s, const PotgShow& show, const std::map<int, FightPose::Track>& tracks, double clock, bool exactEyes) {
            if (!show.directed || show.directed->cuts.empty()) return std::nullopt;
            const DirectedMoment moment = MomentOf(show, clock);
            if (moment.come >= 1) {
                if (show.directed->cuts[moment.cut].shot == PlayDirector::Shot::Eyes) return std::nullopt;
                return PlaceOfCut(s, show, tracks, moment.cut, clock, exactEyes);
            }
            const auto from = PlaceOfCut(s, show, tracks, moment.cut - 1, clock, exactEyes), to = PlaceOfCut(s, show, tracks, moment.cut, clock, exactEyes);
            if (!from || !to) return from ? from : to;
            return Between(*from, *to, moment.come);
        }

        std::optional<ShotPlace> WishAt(const Snapshot& s, const PotgShow& show, const std::map<int, FightPose::Track>& tracks, double clock, bool exactEyes) {
            if (show.flyAway && !show.goesHome && clock > *show.flyAway) return FlyAwayPlace(s, show, tracks, clock);
            auto planned = PlannedWishAt(s, show, tracks, clock, exactEyes);
            const double start = show.play->start, leaving = FromHeroSeconds(show);
            if (!show.heroSide || clock >= start + leaving) return planned;
            if (!planned) {
                const Player& player = KnownPlayer(s, show.play->player);
                if (exactEyes) {
                    if (const auto camera = OwnEyesCamera(s, tracks, player, clock)) planned = EyesPlace(*camera);
                } else if (const auto eyes = EyesAt(tracks, player, clock)) {
                    planned = EyesPlace(FightView::ThroughEyes(eyes->at, eyes->yaw, eyes->pitch));
                }
            }
            const auto hero = HeroPlace(s, show, tracks, *show.heroSide, clock);
            if (!hero || !planned) return hero ? hero : planned;
            const double t = std::clamp((clock - start) / leaving, 0.0, 1.0);
            return Between(*hero, *planned, t * t * t * (t * (t * 6 - 15) + 10));
        }

        double ClearAhead(const Snapshot& s, const PotgShow& show, const std::map<int, FightPose::Track>& tracks, double clock) {
            constexpr int Each = 6;
            constexpr double Step = WallLookAhead / Each, Sharpness = 20;
            // The pulls in are joined by a rounded greatest (log-sum-exp, nothing when none pulls), so that where one
            // moment takes over from another the camera doesn't change speed at a stroke.
            double pulls = 0;
            // The moments looked at stand still on the play's clock, so each one's say grows and fades evenly as the
            // play passes it, starting and ending gently. Looked at a fixed time ahead of the clock, a wall pulled the
            // camera in by a jump a step, and so did the moment itself when a moving shot swept behind a pillar between
            // two of them.
            for (double at = std::ceil((clock - WallLookAhead) / Step) * Step; at <= clock + WallLookAhead; at += Step) {
                // Full for a step either side, so that neighbours overlap and a wall that stays pulls in steadily.
                const double apart = std::clamp((std::abs(at - clock) - Step) / (WallLookAhead - Step), 0.0, 1.0), say = 1 - apart * apart * (3 - 2 * apart);
                if (const auto wish = WishAt(s, show, tracks, at, false)) pulls += std::expm1(Sharpness * (1 - ClearShare(*wish)) * say);
            }
            return (std::max)(0.0, 1 - std::log1p(pulls) / Sharpness);
        }

        struct DirectedShot {
            std::optional<FightView::Camera> camera;
            int opponent = 0;    // Looked at past the player in a duel.
            bool toEyes = false; // On its way into the player's eyes or out of them.
            bool flying = false; // Away into the sky at the end, too high for bars to help.
            float hud = 1;
        };

        std::optional<DirectedShot> DirectedCamera(const Snapshot& s, const PotgShow& show, const std::map<int, FightPose::Track>& tracks, double clock) {
            const bool planned = show.directed && !show.directed->cuts.empty();
            if (!planned && !show.heroSide && !show.flyAway) return std::nullopt;
            DirectedShot shot;
            if (planned) {
                shot.hud = MomentOf(show, clock).hud;
            } else {
                // Through the eyes the whole play, but for the way in from the hero's place and out to the sky.
                const double in = show.heroSide ? (clock - show.play->start - IntoEyesSeconds) / HudInSeconds : 1;
                const double out = show.flyAway ? (*show.flyAway - clock) / HudOutSeconds : 1;
                shot.hud = static_cast<float>(std::clamp((std::min)(in, out), 0.0, 1.0));
            }
            if (const auto wish = WishAt(s, show, tracks, clock, true)) {
                shot.camera = Framed(*wish, ClearAhead(s, show, tracks, clock));
                shot.opponent = wish->opponent;
                shot.toEyes = wish->inEyes > 0;
                shot.flying = show.flyAway && !show.goesHome && clock > *show.flyAway;
            }
            return shot;
        }

        float HandsLoweredAt(float hud) {
            const float up = std::clamp(hud * 1.6f, 0.0f, 1.0f);
            return 1 - up * up * (3 - 2 * up);
        }

        // Whether a body comes within `room` of a place: its pawn's cylinder (PenetratedBy's). Nothing over one that lies dead
        // is near it.
        bool BodyWithin(const FightView::Actor& actor, const Position& at, double room) {
            constexpr double Radius = 35;
            constexpr double HalfHeight = 70;
            constexpr double LyingHeight = 40;
            const double overFeet = at.z - actor.where.z + HalfHeight;
            const double top = actor.pose.dying ? LyingHeight : 2 * HalfHeight + room;
            return overFeet > -room && overFeet < top && std::hypot(actor.where.x - at.x, actor.where.y - at.y) < Radius + room;
        }

        FightPicture DirectedPicture(const Snapshot& s, const Fight& fight, BarFades& fades, const DirectedShot& shot, double clock, int player, const std::map<int, FightPose::Track>& tracks, bool mayLoad) {
            const FightView::Camera& camera = *shot.camera;
            FightPicture picture = TakePicture(s, fight, fades, camera, clock, 0, mayLoad, player);
            // Nobody else is in the lens or between it and whom it frames: anyone whose body comes within Room of the lens, or
            // of the line from it to the player or their opponent short of them. The player's own body goes once the lens is
            // within OwnRoom of it, on its way into their head.
            constexpr double Room = 50, OwnRoom = 25, ShortOf = 0.9;
            const Position lens = FightView::EyeOf(camera);
            std::vector<Position> framed;
            for (const auto& actor : picture.actors)
                if (actor.player == player || (shot.opponent && actor.player == shot.opponent)) framed.push_back(actor.where);
            const auto inTheWay = [&](const FightView::Actor& actor) {
                if (actor.player == player) return shot.toEyes && BodyWithin(actor, lens, OwnRoom);
                if (shot.opponent && actor.player == shot.opponent) return false;
                const Position& at = actor.where;
                if (BodyWithin(actor, lens, Room)) return true;
                for (const Position& subject : framed) {
                    const double dx = subject.x - lens.x, dy = subject.y - lens.y, dz = subject.z - lens.z, length = dx * dx + dy * dy + dz * dz;
                    if (length <= 0) continue;
                    const double along = ((at.x - lens.x) * dx + (at.y - lens.y) * dy + (at.z - lens.z) * dz) / length;
                    if (along <= 0 || along >= ShortOf) continue;
                    if (BodyWithin(actor, {lens.x + dx * along, lens.y + dy * along, lens.z + dz * along}, Room)) return true;
                }
                return false;
            };

            std::erase_if(picture.actors, inTheWay);
            for (auto& actor : picture.actors) {
                if (actor.player != player) continue;
                actor.outline.reset();
                actor.ring = false;
            }
            picture.walkers.clear();
            picture.numbers.clear();
            if (shot.flying) {
                picture.bars.clear();
                picture.sights.clear();
            }
            picture.watching = player;
            picture.notices = TakeKillNotices(s, fight, picture, KnownPlayer(s, player).team);
            picture.watching = 0;
            picture.heardThrough = player;
            const auto eyes = EyesAt(tracks, KnownPlayer(s, player), clock);
            picture.ears = eyes ? FightView::ThroughEyes(eyes->at, eyes->yaw, eyes->pitch) : camera;
            return picture;
        }

        Fight RewindFight(const PotgShow& show) {
            Fight fight = PotgFight(*show.play);
            fight.end = (std::max)(fight.end, show.rewindFrom);
            return fight;
        }

        double RunShare(double u) {
            constexpr double GettingGoing = 0.12;
            const auto gone = [](double x) {
                constexpr double a = GettingGoing;
                const auto rising = [](double y) { return (y * y / 2 - y * y * y + 3 * y * y * y * y / 4 - y * y * y * y * y / 5) / a; };
                return x <= a ? rising(x) : rising(a) + (std::pow(1 - a, 4) - std::pow(1 - x, 4)) / 4;
            };

            return gone(std::clamp(u, 0.0, 1.0)) / gone(1);
        }

        double RewindClock(const PotgShow& show, double seconds) {
            const double from = (std::max)(show.rewindFrom, show.PlayEnd()), to = show.play->start;
            return from - (from - to) * RunShare(seconds / RewindSeconds);
        }

        double HomeClock(const PotgShow& show, double seconds, double now) {
            const double from = *show.flyAway;
            return from + ((std::max)(from, now) - from) * RunShare(seconds / show.flySeconds);
        }

        Position ClearestWay(const Position& eye, double yaw, double length) {
            constexpr double RadiansPerDegree = 0.017453292519943;
            constexpr std::array<double, 4> Steepness{90, 60, 40, 20};
            constexpr std::array<double, 12> Turns{180, 150, -150, 120, -120, 90, -90, 60, -60, 30, -30, 0};
            Position clearest{0, 0, 1};
            double room = -1;
            for (const double steep : Steepness) {
                for (const double turn : Turns) {
                    const double up = steep * RadiansPerDegree, around = yaw + turn * RadiansPerDegree;
                    const Position way{std::cos(up) * std::cos(around), std::cos(up) * std::sin(around), std::sin(up)};
                    const double clear = Detail::ClearShare(eye, {eye.x + way.x * length, eye.y + way.y * length, eye.z + way.z * length});
                    if (clear >= ClearEnough) return way;
                    if (clear > room) {
                        room = clear;
                        clearest = way;
                    }
                    if (steep == Steepness.front()) break;
                }
            }
            return clearest;
        }

        constexpr double WayOut = 12;

        ShotPlace Flight(const ShotPlace& from, const Position& leaving, const ShotPlace& to, const Position& arriving, double halfHeight, double u) {
            constexpr double LowestOver = 40, HighestOver = 140, OverShare = 0.6, LookingAhead = 0.2;
            constexpr float CrossingFieldOfView = 70;
            const auto smooth = [](double from, double to, double x) {
                const double t = std::clamp((x - from) / (to - from), 0.0, 1.0);
                return t * t * (3 - 2 * t);
            };

            const Position &a = from.eye, &b = to.eye;
            const double out = WayOut * halfHeight, over = std::clamp(OverShare * std::hypot(b.x - a.x, b.y - a.y), LowestOver * halfHeight, HighestOver * halfHeight);
            const Position outOfA{a.x + leaving.x * out, a.y + leaving.y * out, a.z + leaving.z * out}, outOfB{b.x + arriving.x * out, b.y + arriving.y * out, b.z + arriving.z * out};
            const double high = (std::max)(a.z, b.z) + over;
            constexpr std::size_t Points = 6;
            const std::array<Position, Points> points{a, outOfA, Position{outOfA.x, outOfA.y, (std::max)(outOfA.z, high)}, Position{outOfB.x, outOfB.y, (std::max)(outOfB.z, high)}, outOfB, b};
            // Through each point in turn, as a curve whose tangents scale with the stretches either side.
            const auto apart = [](const Position& p, const Position& q) { return (std::max)(1.0, std::hypot(q.x - p.x, q.y - p.y, q.z - p.z)); };
            std::array<double, Points> reach{};
            for (std::size_t i = 1; i < Points; ++i)
                reach[i] = reach[i - 1] + apart(points[i - 1], points[i]);
            const double along = std::clamp(u, 0.0, 1.0) * reach.back();
            std::size_t i = 0;
            while (i + 2 < points.size() && along > reach[i + 1])
                ++i;
            const double t = std::clamp((along - reach[i]) / (reach[i + 1] - reach[i]), 0.0, 1.0);
            const Position &p1 = points[i], &p2 = points[i + 1];
            const Position p0 = i > 0 ? points[i - 1] : Position{2 * p1.x - p2.x, 2 * p1.y - p2.y, 2 * p1.z - p2.z};
            const Position p3 = i + 2 < points.size() ? points[i + 2] : Position{2 * p2.x - p1.x, 2 * p2.y - p1.y, 2 * p2.z - p1.z};
            const double here = apart(p1, p2), in = here / (apart(p0, p1) + here), on = here / (here + apart(p2, p3));
            const double h00 = 2 * t * t * t - 3 * t * t + 1, h10 = t * t * t - 2 * t * t + t, h01 = -2 * t * t * t + 3 * t * t, h11 = t * t * t - t * t;
            const auto curve = [&](double c0, double c1, double c2, double c3) { return h00 * c1 + h10 * (c2 - c0) * in + h01 * c2 + h11 * (c3 - c1) * on; };
            ShotPlace place = to;
            place.eye = {curve(p0.x, p1.x, p2.x, p3.x), curve(p0.y, p1.y, p2.y, p3.y), curve(p0.z, p1.z, p2.z, p3.z)};
            const double ahead = (std::min)(1.0, u + LookingAhead);
            const Position below{a.x + (b.x - a.x) * ahead, a.y + (b.y - a.y) * ahead, a.z + (b.z - a.z) * ahead};
            const double leavingShare = smooth(0, 0.3, u), arrivingShare = smooth(0.65, 1, u);
            place.look = LookBetween(place.eye, LookBetween(place.eye, from.look, below, leavingShare), to.look, arrivingShare);
            const double crossing = from.fieldOfView + (CrossingFieldOfView - from.fieldOfView) * leavingShare;
            place.fieldOfView = static_cast<float>(crossing + (to.fieldOfView - crossing) * arrivingShare);
            place.roll = static_cast<float>(from.roll * (1 - leavingShare) + to.roll * arrivingShare);
            place.aperture = static_cast<float>(to.aperture * arrivingShare);
            place.inEyes = static_cast<float>(from.inEyes * (1 - leavingShare) + to.inEyes * arrivingShare);
            return place;
        }

        std::optional<ShotPlace> RewindPlace(const Snapshot& s, const PotgShow& show, const std::map<int, FightPose::Track>& tracks, double seconds) {
            constexpr double PushedFrom = 1.12;
            const auto smooth = [](double from, double to, double x) {
                const double t = std::clamp((x - from) / (to - from), 0.0, 1.0);
                return t * t * (3 - 2 * t);
            };

            const double start = show.play->start, pushed = PushedFrom + (1 - PushedFrom) * smooth(RewindSeconds, RewindSeconds + BannerSeconds, seconds);
            std::optional<ShotPlace> first = show.heroSide ? HeroPlace(s, show, tracks, *show.heroSide, start, pushed) : std::nullopt;
            if (first && seconds >= RewindSeconds) return first;
            if (const auto eyes = first ? std::nullopt : OwnEyesCamera(s, tracks, KnownPlayer(s, show.play->player), start)) first = EyesPlace(*eyes);
            if (!first) return std::nullopt;
            const Player* local = LocalPlayer(s);
            const auto ended = local ? OwnEyesCamera(s, tracks, *local, show.rewindFrom) : std::nullopt;
            const ShotPlace from = ended ? EyesPlace(*ended) : *first;
            // Down to the player at about 50 degrees from the far side of where it stops.
            const double awayX = first->eye.x - first->pivot.x, awayY = first->eye.y - first->pivot.y, away = (std::max)(1.0, std::hypot(awayX, awayY));
            const Position landing{awayX / away * 0.64, awayY / away * 0.64, 0.77};
            return Flight(from, show.homeWay, *first, landing, show.halfHeight, smooth(0, RewindSeconds, seconds));
        }

        void WaysOf(const Snapshot& s, PotgShow& show) {
            const Fight fight = RewindFight(show);
            const auto tracks = FightTracks(s, fight);
            const double out = WayOut * show.halfHeight;
            if (const auto eyes = show.flyAway ? OwnEyesCamera(s, tracks, KnownPlayer(s, show.play->player), *show.flyAway) : std::nullopt) show.flyWay = ClearestWay(eyes->target, eyes->yaw, out);
            if (const Player* local = LocalPlayer(s))
                if (const auto eyes = OwnEyesCamera(s, tracks, *local, show.rewindFrom)) show.homeWay = ClearestWay(eyes->target, eyes->yaw, out);
        }

        std::optional<ShotPlace> HomePlace(const Snapshot& s, const PotgShow& show, const std::map<int, FightPose::Track>& tracks, double seconds, double now) {
            const Player* local = LocalPlayer(s);
            const auto left = OwnEyesCamera(s, tracks, KnownPlayer(s, show.play->player), *show.flyAway);
            const auto home = local ? OwnEyesCamera(s, tracks, *local, now) : std::nullopt;
            if (!left || !home) return std::nullopt;
            const auto smooth = [](double x) {
                const double t = std::clamp(x, 0.0, 1.0);
                return t * t * t * (t * (t * 6 - 15) + 10);
            };

            return Flight(EyesPlace(*left), show.flyWay, EyesPlace(*home), show.homeWay, show.halfHeight, smooth(seconds / show.flySeconds));
        }

        FightPicture RunPicture(const Snapshot& s, PotgShow& show, const Fight& fight, const std::optional<ShotPlace>& place, double clock, double seconds, double run) {
            constexpr double Grey = 0.45, OwnRoom = 25;
            FightView::Camera camera = place ? Framed(*place, 1) : FightView::Camera{};
            const auto smooth = [](double from, double to, double x) {
                const double t = std::clamp((x - from) / (to - from), 0.0, 1.0);
                return t * t * (3 - 2 * t);
            };

            camera.desaturation = static_cast<float>(Grey * smooth(0, 0.25, seconds) * (1 - smooth(0.6 * run, run, seconds)));
            FightPicture picture = TakePicture(s, fight, show.barFades, camera, clock, 0, show.pictureShows, show.play->player);
            const Position lens = FightView::EyeOf(camera);
            std::erase_if(picture.actors, [&](const FightView::Actor& actor) { return BodyWithin(actor, lens, OwnRoom); });
            picture.walkers.clear();
            picture.bars.clear();
            picture.sights.clear();
            picture.numbers.clear();
            picture.notices = {};
            return picture;
        }

        FightPicture RewindPicture(const Snapshot& s, PotgShow& show, double seconds) {
            const Fight fight = RewindFight(show);
            const auto tracks = FightTracks(s, fight);
            FightPicture picture = RunPicture(s, show, fight, RewindPlace(s, show, tracks, seconds), RewindClock(show, seconds), seconds, RewindSeconds);
            // The player's own outline goes as the camera comes down to them, as the play shows none.
            const float left = Math::Smoothstep(static_cast<float>(RewindSeconds - seconds));
            for (auto& actor : picture.actors) {
                if (actor.player != show.play->player) continue;
                if (actor.outline)
                    for (float& light : *actor.outline)
                        light *= left;
                actor.ring = actor.ring && left >= 1;
            }
            return picture;
        }

        FightPicture HomePicture(const Snapshot& s, PotgShow& show, double seconds, double now) {
            Fight fight = PotgFight(*show.play);
            fight.end = (std::max)(fight.end, now);
            const auto tracks = FightTracks(s, fight);
            return RunPicture(s, show, fight, HomePlace(s, show, tracks, seconds, now), HomeClock(show, seconds, now), seconds, show.flySeconds);
        }

        Position PotgIntroEye(const PotgShow& show, float share) {
            const Position chest = PotgChestOf(show);
            const Position eye = PotgEye(show, show.side, share, PotgMix(show.farthest, show.nearest, share));
            const double length = std::hypot(eye.x - chest.x, eye.y - chest.y, eye.z - chest.z);
            const auto world = length > 0 ? ShotFlight::WorldCollision() : nullptr;
            const auto hit = world ? world->Trace(chest, eye) : std::nullopt;
            if (!hit) return eye;
            const double kept = (std::max)(0.0, hit->fraction * length - PotgClearance) / length;
            return {chest.x + (eye.x - chest.x) * kept, chest.y + (eye.y - chest.y) * kept, chest.z + (eye.z - chest.z) * kept};
        }

        // Where the head joint is, at the base of the skull. Yagorath's is head_bn.
        std::optional<Position> PotgHeadAt(const ChampionAssets::Model& model, const ChampionModel::Clips& clips, const ChampionModel::Pose& pose, const Position& where, float yaw) {
            for (const char* joint : {"head", "head_bn"})
                if (const auto head = SocketOnModel(model, clips, pose, where, yaw, {joint})) return Position{head->at.x, head->at.y, head->at.z};
            return std::nullopt;
        }

        std::optional<Position> PotgHeadIn(const PotgShow& show, const ChampionAssets::Model& model, int clip, float time) {
            ChampionModel::Pose pose;
            pose.Add({clip, time});
            return PotgHeadAt(model, *show.dance->clips, pose, show.spot, show.facing);
        }

        // Seconds into a champion-select intro from which the champion's head can be seen from where the camera starts:
        // some come in from far off, as Tiberius leaps in from behind, which on the stage is often behind a wall.
        float PotgHiddenEntrance(const PotgShow& show, const ChampionAssets::Model& model) {
            constexpr float Step = 0.1f, LongestShare = 0.6f;
            const auto world = ShotFlight::WorldCollision();
            if (!world || !show.dance || show.dance->start < 0) return 0;
            const float longest = show.dance->clips->all[static_cast<std::size_t>(show.dance->start)].seconds * LongestShare;
            const Position eye = PotgIntroEye(show, 0);
            for (float time = 0; time < longest; time += Step) {
                const auto head = PotgHeadIn(show, model, show.dance->start, time);
                if (!head) return 0;
                if (!world->Trace(eye, *head)) return time;
            }
            return 0;
        }

        constexpr float HeadJointToTop = 22;

        // How high their heads go as the intro settles into the pose it rests in: the camera frames that from the start,
        // as champion select's fixed camera does, so that one dropping in from above, as Nyx, comes down into the picture.
        // Every head counts, as the heads of Moji's frog. A match-start intro rests only in its idle: Evie is still
        // jumping off her broom at its end.
        std::optional<float> PotgIntroHeadTop(const PotgShow& show, const ChampionAssets::Model& model) {
            constexpr float Step = 0.1f, SettledShare = 0.75f, RestSeconds = 2;
            if (!show.dance || show.dance->start < 0) return std::nullopt;
            const auto& clips = *show.dance->clips;
            const auto& all = clips.all;
            const float seconds = all[static_cast<std::size_t>(show.dance->start)].seconds;
            std::vector<std::string> heads;
            for (const auto& [name, index] : clips.joints)
                if (name.find("head") != std::string::npos) heads.push_back(name);
            std::optional<float> top;
            const auto take = [&](int clip, float time) {
                ChampionModel::Pose pose;
                pose.Add({clip, time});
                for (const auto& head : heads)
                    if (const auto joint = SocketOnModel(model, clips, pose, show.spot, show.facing, {head})) top = (std::max)(top.value_or(0.0f), static_cast<float>(joint->at.z - show.spot.z) + HeadJointToTop);
            };
            if (!show.matchIntro || show.dance->loop < 0)
                for (float time = seconds * SettledShare; time < seconds; time += Step)
                    take(show.dance->start, time);
            if (show.dance->loop >= 0)
                for (float time = 0; time < (std::min)(RestSeconds, all[static_cast<std::size_t>(show.dance->loop)].seconds); time += Step)
                    take(show.dance->loop, time);
            return top;
        }

        FightView::Camera PotgIntroCamera(const PotgShow& show, double seconds) {
            constexpr double RadiansPerDegree = 0.017453292519943;
            const double t = std::clamp(seconds / show.IntroSeconds(), 0.0, 1.0);
            // Quick at first and ever slower, never quite still.
            const auto share = static_cast<float>(0.85 * (1 - std::pow(1 - t, 3)) + 0.15 * t);
            const Position eye = PotgIntroEye(show, share);
            const double across = (std::max)(1.0, std::hypot(show.spot.x - eye.x, show.spot.y - eye.y));
            // Wider by as much as it came in, so the framing holds.
            const double planned = PotgMix(PotgFarthest, PotgNearest, share) * show.halfHeight * show.size;
            const double halfAcross = (std::min)(std::tan(PotgFieldOfView * 0.5 * RadiansPerDegree) * planned / across, std::tan(PotgWidest * 0.5 * RadiansPerDegree));
            // For the view's usual shape: a wider one shows a little more below them, a narrower one less.
            constexpr double Aspect = 16.0 / 9;
            const double headTop = show.spot.z + (show.headTop ? *show.headTop + PotgOverHead * show.halfHeight * show.size : PotgHeadroom * show.halfHeight);
            const double pitch = std::atan2(headTop - eye.z, across) - std::atan(PotgHeadInView * halfAcross / Aspect);
            const double aside = std::atan(PotgRightOfMiddle * halfAcross);
            auto camera = FightView::ThroughEyes(eye, static_cast<float>((std::atan2(show.spot.y - eye.y, show.spot.x - eye.x) - aside) / RadiansPerDegree), static_cast<float>(pitch / RadiansPerDegree));
            camera.fieldOfView = static_cast<float>(2 * std::atan(halfAcross) / RadiansPerDegree);
            const Position& sharp = show.headAt ? *show.headAt : show.spot;
            camera.focus = static_cast<float>((std::max)(1.0, std::hypot(sharp.x - eye.x, sharp.y - eye.y, sharp.z - eye.z)));
            camera.modelsApart = true;
            return camera;
        }

        // What the lobby look shows all along, and what the champion-select intro's clips start on the model's sockets, as
        // champion select plays them: the fire Azaan's hammer forms in.
        void PotgIntroEffects(const PotgShow& show, const ChampionAssets::Model& model, const FightView::Actor& actor, double seconds, std::vector<Effects::Placement>& out) {
            const auto& clips = *show.dance->clips;
            const float lead = clips.all[static_cast<std::size_t>(show.dance->start)].seconds;
            const auto since = static_cast<float>(seconds - show.danceAt);
            // Burning already as the intro starts, as on the stage the champion was standing on all along.
            constexpr float AlwaysOnSettled = 5;
            const auto addLobbyEffects = [&](const std::vector<ChampionAssets::SocketEffect>& effects, std::uint32_t seeds) {
                for (std::size_t each = 0; each < effects.size(); ++each) {
                    const auto& effect = effects[each];
                    const auto socket = model.sockets.find(effect.socket);
                    if (socket == model.sockets.end()) continue;
                    if (Effects::Read(effect.placed.system).status == Effects::Status::Loading) Effects::Request(std::span(&effect.placed, 1));
                    const auto placed = SocketOnModel(model, clips, actor.pose, show.spot, actor.yaw, socket->second);
                    if (placed) AddEffects(std::span(&effect.placed, 1), *placed, since + AlwaysOnSettled, UntilItGoes, 1, static_cast<std::uint32_t>(seeds + each), Effects::Relation::Friendly, out);
                }
            };
            addLobbyEffects(model.lobbyEffects, 0x7000);
            if (show.matchIntro) return;
            addLobbyEffects(model.lobbyIntroEffects, 0x7800);
            std::vector<FightPose::ClipPlay> plays{{show.dance->start, 0, 1, lead, lead, false, lead}};
            if (show.dance->loop >= 0) plays.push_back({show.dance->loop, lead, 1, FLT_MAX, clips.all[static_cast<std::size_t>(show.dance->loop)].seconds, true, FLT_MAX});
            for (const auto& play : plays) {
                for (std::size_t each = 0; each < model.clipEffects.size(); ++each) {
                    const auto& effect = model.clipEffects[each];
                    const auto socket = model.sockets.find(effect.effect.socket);
                    if (effect.clip != play.clip || socket == model.sockets.end()) continue;
                    const auto loaded = Effects::Read(effect.effect.placed.system);
                    EachNotified(play, effect.at, since, loaded.system.get(), [&](float started, float activeFor) {
                        if (loaded.status == Effects::Status::Loading) Effects::Request(std::span(&effect.effect.placed, 1));
                        const auto placed = SocketOnModel(model, clips, actor.pose, show.spot, actor.yaw, socket->second);
                        const auto seed = static_cast<std::uint32_t>(started * 1000) ^ static_cast<std::uint32_t>(0x4000 + each);
                        if (placed) AddEffects(std::span(&effect.effect.placed, 1), *placed, since - started, activeFor, 1, seed, Effects::Relation::Friendly, out);
                    });
                }
            }
        }

        FightPicture PotgIntroPicture(const Snapshot& s, PotgShow& show, double seconds) {
            const Player& player = KnownPlayer(s, show.play->player);
            FightPicture picture;
            picture.clock = show.play->start;
            // The match look stands in where the lobby's can't be read.
            const bool introShows = PotgIntroShows(player);
            const auto stageLook = PotgStageLook(player);
            const auto onStage = introShows ? ChampionAssets::Read(stageLook) : ChampionAssets::Loaded{};
            const auto look = onStage.model ? stageLook : PotgLook(player);
            FightView::Actor actor{show.spot, show.facing, 0, ViewTeamColor(s, player), look};
            actor.player = player.id;
            actor.ring = false;
            if (const auto loaded = onStage.model ? onStage : ChampionAssets::Read(look); loaded.model) {
                // Decided once staged, so the champion doesn't start dancing halfway.
                if (show.staged && show.danceModel != loaded.model) {
                    show.danceModel = loaded.model;
                    // The match-start intro where their clips hold one, else the champion-select intro.
                    const auto matchIntro = introShows ? ChampionAssets::ReadMatchIntro(look).dance : nullptr;
                    show.matchIntro = matchIntro != nullptr;
                    show.dance = matchIntro ? matchIntro : introShows ? PotgDanceOf(*loaded.model) : show.emote ? ChampionAssets::ReadEmote(look, show.emote) : nullptr;
                    if (!show.danceDecided) {
                        show.danceDecided = true;
                        if (const float hidden = PotgHiddenEntrance(show, *loaded.model); hidden > 0) show.danceAt = -hidden;
                        show.headTop = PotgIntroHeadTop(show, *loaded.model);
                        // Framed as tall as a usual champion is, from their feet to over their head.
                        if (show.headTop) show.size = (std::max)(1.0f, (*show.headTop + show.halfHeight) / (2 * show.halfHeight));
                    }
                }
                const auto x = static_cast<float>(show.spot.x), y = static_cast<float>(show.spot.y), z = static_cast<float>(show.spot.z);
                const auto yaw = static_cast<std::int16_t>(std::lround(show.facing));
                const std::array<TrackRecord, 2> points{TrackRecord{-60, x, y, z, yaw, 0, 0}, TrackRecord{600, x, y, z, yaw, 0, 0}};
                const std::array<float, 2> travelled{0, 0};
                constexpr std::uint8_t EmoteEquipSlot = 7;
                const FlashRecord dance{show.danceAt, 0, 0, 0, EmoteEquipSlot, static_cast<std::uint8_t>(EventCode::Start), 0};
                FightPose::Doings doings;
                doings.slot = 0;
                if (show.dance) doings.flash = std::span(&dance, 1);
                const auto stand = FightPose::Choose(*loaded.model, {points, travelled}, doings, player.id, seconds, show.facing, 0, show.dance.get());
                actor.pose = stand.pose;
                actor.yaw = stand.yaw;
                if (stand.danced) {
                    actor.clips = show.dance->clips;
                    if (introShows) {
                        FightPose::AddClipSettings(loaded.model->clipSettings, actor.pose, actor.settings.body, actor.settings.weapon);
                        PotgIntroEffects(show, *loaded.model, actor, seconds, picture.effects);
                    }
                }
                if (const auto head = PotgHeadAt(*loaded.model, actor.clips ? *actor.clips : *loaded.model->clips, actor.pose, show.spot, actor.yaw)) show.headAt = head;
            }
            picture.camera = PotgIntroCamera(show, seconds);
            picture.actors.push_back(std::move(actor));
            return picture;
        }

        float PotgEased(double t) {
            t = std::clamp(t, 0.0, 1.0);
            return static_cast<float>(1 - (1 - t) * (1 - t) * (1 - t));
        }

        std::string Upper(std::string text) {
            for (char& letter : text)
                if (letter >= 'a' && letter <= 'z') letter = static_cast<char>(letter - 'a' + 'A');
            return text;
        }

        using PotgStep = std::array<float, 3>;

        float PotgTrack(float from, std::initializer_list<PotgStep> steps, double seconds) {
            float value = from;
            for (const auto& [start, length, to] : steps) {
                if (seconds <= start) break;
                value += (to - value) * (length > 0 ? PotgEased((seconds - start) / length) : 1.0f);
            }
            return value;
        }

        std::pair<ImU32, ImU32> TitleColors(Titles::Quality quality) {
            switch (quality) {
                case Titles::Quality::Uncommon:
                    return {IM_COL32(0x8c, 0xfa, 0x86, 0xff), IM_COL32(0x43, 0xc8, 0x5f, 0xff)};
                case Titles::Quality::Rare:
                    return {IM_COL32(0x4c, 0xe0, 0xf9, 0xff), IM_COL32(0x48, 0x90, 0xf3, 0xff)};
                case Titles::Quality::Epic:
                    return {IM_COL32(0xe8, 0x9c, 0xff, 0xff), IM_COL32(0xa8, 0x5c, 0xf3, 0xff)};
                case Titles::Quality::Legendary:
                    return {IM_COL32(0xff, 0xdf, 0x80, 0xff), IM_COL32(0xff, 0xa2, 0x3a, 0xff)};
                default:
                    return {IM_COL32(0xec, 0xe6, 0xda, 0xff), IM_COL32(0xec, 0xe6, 0xda, 0xff)};
            }
        }

        struct PotgFront {
            ImTextureID models = ImTextureID_Invalid;
            ImVec2 uv0{0, 0}, uv1{1, 1};
            float rounding = 0;
        };

        void PotgCard(const Snapshot& s, const PotgShow& show, const std::string& heading, const ImRect& area, double seconds, double over, const PotgFront& front) {
            // It starts once the picture has faded in.
            constexpr double Start = 0.25, Leave = 0.25;
            const double t = seconds - Start;
            const float gone = PotgEased((seconds - (over - Leave)) / Leave);
            const float alpha = (1 - gone) * ImGui::GetStyle().Alpha;
            if (t <= 0 || alpha <= 0) return;
            const Player& player = KnownPlayer(s, show.play->player);
            // PlayOfTheGameContainer's place on the stage, the card's place in it, and how far the card goes as it leaves (twice
            // its width) and how it stretches.
            constexpr float ContainerX = -125, ContainerY = 175, CardX = -102.2f, CardWidth = 1430;
            const float shift = -2 * CardWidth * gone, wide = 1 + 0.5f * gone, tall = 1 - 0.25f * gone;
            // In place of the container's flat turn of 9 degrees: tipped up 4 to its right and turned 22 away about an upright
            // line through the portrait's left edge, which stays where the game puts it, seen through a lens 1.6 times as long
            // as the stage is tall.
            constexpr float Tip = -0.07f, Away = 0.38f, Lens = 1.6f, HingeX = 230, HingeY = 176.05f;
            // Shrunk to fit a view narrower than the stage, as the replay's, whose sides fitting the height would cut off.
            const float k = HudScale(area.GetSize());
            const SceneStage stage{area.Min.x + (area.GetWidth() - 1920 * k) * 0.5f, area.Min.y, k};
            const ImVec2 pivot = stage.At(ContainerX, ContainerY), hinge{pivot.x + (CardX + HingeX) * stage.k, pivot.y + HingeY * stage.k};
            // On the card's own stage, unturned. The turn goes on all of it at the end.
            const auto flat = [&](float x, float y) { return ImVec2(pivot.x + (CardX + x * wide + shift) * stage.k, pivot.y + y * tall * stage.k); };
            auto* draw = ImGui::GetWindowDrawList();
            draw->PushClipRect(area.Min, area.Max, true);
            const int firstVertex = draw->VtxBuffer.Size;
            // In upright strips, which the turn bends little enough each to show its picture straight.
            const auto image = [&](ImTextureID texture, ImVec2 uv1, ImVec2 from, ImVec2 to, float shown, int strips, ImVec2 uv0 = {0, 0}) {
                if (texture == ImTextureID_Invalid || shown <= 0) return;
                const ImU32 tint = UiColor::ScaleAlpha(IM_COL32_WHITE, shown * alpha);
                for (int strip = 0; strip < strips; ++strip) {
                    const float left = static_cast<float>(strip) / strips, right = static_cast<float>(strip + 1) / strips;
                    const float uvLeft = uv0.x + (uv1.x - uv0.x) * left, uvRight = uv0.x + (uv1.x - uv0.x) * right;
                    draw->AddImage(texture, flat(from.x + (to.x - from.x) * left, from.y), flat(from.x + (to.x - from.x) * right, to.y), {uvLeft, uv0.y}, {uvRight, uv1.y}, tint);
                }
            };

            const auto field = [&](float left, float lineTop, float em, HudFace face, const std::string& text, ImU32 color, float shown) {
                if (shown <= 0 || text.empty()) return;
                const HudFont font = HudFontFor(face, em * stage.k);
                const ImVec2 baseline = flat(left, lineTop + MovieAscent(face) * em);
                draw->AddText(font.font, font.size, {std::round(baseline.x), std::round(baseline.y - font.font->GetFontBaked(font.size)->Ascent)}, UiColor::ScaleAlpha(color, shown * alpha), text.c_str());
            };

            const auto card = HudArt::MovieLayers(MovieArt::Art::PlayOfTheGame);
            const auto layerOf = [&card](int part) {
                const auto found = std::find_if(card.begin(), card.end(), [part](const HudArt::MovieLayer& layer) { return layer.part == part; });
                return found == card.end() ? nullptr : &*found;
            };

            // POTGBackground, stretched from its own place.
            constexpr float BandY = 176.05f;
            if (const auto* band = layerOf(MovieArt::PlayOfTheGameParts::Band)) {
                const float stretch = PotgTrack(1.5f, {{0.5f, 0.166f, 0.98f}, {0.666f, 0.125f, 1}}, t);
                const float top = BandY + (band->top - BandY) * stretch, bottom = BandY + (band->top + band->picture.height - BandY) * stretch;
                image(band->picture.texture, {1, 1}, {band->left, top}, {band->left + band->picture.width, bottom}, PotgTrack(0, {{0.5f, 0.166f, 1}}, t), 24);
            }

            // POTGPlayerNameGroup: the name over its own copy in the field's teal, just up and to the right of it.
            constexpr float NameEm = 76;
            const float nameX = PotgTrack(-650, {{0, 0.25f, 1295}, {0.25f, 0.125f, 1200}, {0.375f, 0.041f, 1205}}, t), nameShown = PotgTrack(0, {{0, 0.416f, 1}}, t);
            const std::string name = PlayerName(s, player);
            field(nameX - 728.95f, 86.55f, NameEm, HudFace::SemiBold, name, IM_COL32(0x3c, 0xfb, 0xd1, 0xff), nameShown);
            field(nameX - 727.1f, 85.15f, NameEm, HudFace::SemiBold, name, IM_COL32(210, 254, 245, 255), nameShown);
            // POTGText.
            field(474.85f, 22.05f, 44, HudFace::SemiBold, heading, IM_COL32(0x19, 0x73, 0xc4, 0xff), PotgTrack(0, {{0.208f, 0.416f, 0.82f}, {0.625f, 0.333f, 0.63f}}, t));
            // POTGChampionNameGroup: "-AS-" and the champion.
            const float championX = PotgTrack(1331, {{0.666f, 0.125f, 1050}, {0.791f, 0.083f, 1065}}, t), championShown = PotgTrack(0, {{0.666f, 0.125f, 0.75f}, {0.791f, 0.083f, 1}}, t);
            field(championX - 516, 262.6f, 40, HudFace::Regular, "-AS-", IM_COL32(0xa5, 0xff, 0xec, 0xff), 0.75f * championShown);
            field(championX - 422, 260.2f, 50, HudFace::SemiBold, player.champion, IM_COL32_WHITE, championShown);
            // EquippableTitle, three times its size, coloured down its height.
            if (const auto title = Titles::Get(player.title)) {
                const float titleX = PotgTrack(-450, {{0, 0.458f, 560}, {0.458f, 0.125f, 480}}, t), titleShown = PotgTrack(0, {{0, 0.458f, 0.77f}, {0.458f, 0.125f, 1}}, t);
                const int titleFirst = draw->VtxBuffer.Size;
                field(titleX + 12, 199.6f, 48, HudFace::SemiBold, Upper(title->name), IM_COL32_WHITE, titleShown);
                float top = FLT_MAX, bottom = -FLT_MAX;
                for (int i = titleFirst; i < draw->VtxBuffer.Size; ++i) {
                    top = (std::min)(top, draw->VtxBuffer[i].pos.y);
                    bottom = (std::max)(bottom, draw->VtxBuffer[i].pos.y);
                }
                const auto [high, low] = TitleColors(title->quality);
                for (int i = titleFirst; i < draw->VtxBuffer.Size; ++i) {
                    ImDrawVert& vertex = draw->VtxBuffer[i];
                    const float share = bottom > top ? (vertex.pos.y - top) / (bottom - top) : 0;
                    vertex.col = UiColor::ScaleAlpha(UiColor::Lerp(high, low, share), static_cast<float>(vertex.col >> IM_COL32_A_SHIFT) / 255);
                }
            }

            // POTGPlayerPortrait: its glow and square, the champion's picture where Icon's is (110 square about the middle of
            // Champion, which is 2.125 times its size), and SharedAssets' ChampionFrame (half its size, 2.5 down) with the
            // level in its field.
            constexpr float PortraitX = 342.85f, PortraitY = 166.95f, ChampionScale = 2.125f, ChampionY = -0.65f;
            constexpr float FrameScale = ChampionScale * 0.5078125f, FrameY = ChampionY + 2.5f * ChampionScale;
            const float grow = PotgTrack(1.75f, {{0.375f, 0.333f, 0.98f}, {0.75f, 0.041f, 1}}, t);
            const float portraitY = PotgTrack(250, {{0.375f, 0.208f, 150}, {0.583f, 0.125f, 180}, {0.75f, 0.041f, 175}}, t);
            const float portraitShown = PotgTrack(0, {{0.375f, 0.208f, 1}}, t);
            const auto inPortrait = [&](float x, float y) { return ImVec2(PortraitX + x * grow, portraitY + y * grow); };
            const auto inFrame = [&](float x, float y) { return inPortrait(x * FrameScale, FrameY + y * FrameScale); };
            constexpr int PortraitStrips = 4;
            if (const auto* back = layerOf(MovieArt::PlayOfTheGameParts::Portrait)) image(back->picture.texture, {1, 1}, inPortrait(back->left - PortraitX, back->top - PortraitY), inPortrait(back->left + back->picture.width - PortraitX, back->top + back->picture.height - PortraitY), portraitShown, PortraitStrips);
            // Champion's mask (shape 14) cuts Icon to the frame's opening, its edges under the frame.
            constexpr float IconHalf = 55, MaskLeft = -42.05f, MaskTop = -49.65f, MaskRight = 41.4f;
            const auto inChampion = [&](float x, float y) { return inPortrait(x * ChampionScale, ChampionY + y * ChampionScale); };
            const auto iconUv = [](float at) { return (at + IconHalf) / (2 * IconHalf); };
            image(ChampionPortraits::Get(player.champion), {iconUv(MaskRight), 1}, inChampion(MaskLeft, MaskTop), inChampion(MaskRight, IconHalf), portraitShown, PortraitStrips, {iconUv(MaskLeft), iconUv(MaskTop)});
            for (const auto& frame : HudArt::MovieLayers(MovieArt::Art::ChampionFrame))
                image(frame.picture.texture, {1, 1}, inFrame(frame.left, frame.top), inFrame(frame.left + frame.picture.width, frame.top + frame.picture.height), portraitShown, PortraitStrips);
            // The game's own level 1 is all an unread one shows.
            if (player.level > 1) {
                const std::string level = std::to_string(player.level);
                const float em = 28 * FrameScale * grow, width = HudTextWidth(em * stage.k, level) / stage.k;
                const ImVec2 line = inFrame(0, 89.35f);
                field(line.x - width * 0.5f, line.y, em, HudFace::SemiBold, level, IM_COL32_WHITE, portraitShown);
            }

            const float tipCos = std::cos(Tip), tipSin = std::sin(Tip), awayCos = std::cos(Away), awaySin = std::sin(Away), lens = Lens * 1080 * stage.k;
            for (int i = firstVertex; i < draw->VtxBuffer.Size; ++i) {
                ImVec2& p = draw->VtxBuffer[i].pos;
                const float x = p.x - hinge.x, y = p.y - hinge.y;
                const float tippedX = tipCos * x - tipSin * y, tippedY = tipSin * x + tipCos * y;
                const float nearer = lens / (lens + awaySin * tippedX);
                p = {hinge.x + awayCos * tippedX * nearer, hinge.y + tippedY * nearer};
            }
            draw->PopClipRect();
            if (front.models != ImTextureID_Invalid) draw->AddImageRounded(front.models, area.Min, area.Max, front.uv0, front.uv1, UiColor::ScaleAlpha(IM_COL32_WHITE, ImGui::GetStyle().Alpha), front.rounding);
        }

        PotgShow listedPlay;

        std::string listedHeading;

        bool listedIntro = false;

        double listedPlayEnd = -1;

    } // namespace

    void StartPlayIntro(const Snapshot& s, const PlayRow& row, const Fight& fight) {
        if (listedPlay.voiceToken) SoundPlayer::StopVoice(listedPlay.voiceToken);
        listedIntro = false;
        listedPlayEnd = -1;
        if (!FightView::Supported() || !FightHasHeight(s, fight)) return;
        listedPlay = {};
        listedPlay.play = row.play;
        listedPlay.voiceToken = NextVoiceToken();
        listedPlay.lastFrame = std::chrono::steady_clock::now();
        listedHeading = Upper(row.title);
        listedIntro = true;
        listedPlayEnd = row.play.end;
        fightPlaying = false;
        const Player& player = KnownPlayer(s, row.play.player);
        ChampionAssets::Request(std::array{PotgLook(player)});
        if (IntroVoiceAllowed()) SoundPlayer::PrepareVoice(player.profile, player.skin, player.voicePref, !s.active);
        WatchPlayer(s, fight, row.play.player);
    }

    bool PlayIntroStep(const Snapshot& s, const Fight& fight) {
        if (!listedIntro) return false;
        const auto now = std::chrono::steady_clock::now();
        const double step = (std::min)(0.1, std::chrono::duration<double>(now - listedPlay.lastFrame).count());
        listedPlay.lastFrame = now;
        const bool tookOver = fightPlaying || fightClock != listedPlay.play->start;
        if (!Flying() || tookOver || listedPlay.shown >= listedPlay.IntroSeconds()) {
            if (!Flying() || tookOver) SoundPlayer::StopVoice(listedPlay.voiceToken);
            listedIntro = false;
            if (tookOver)
                listedPlayEnd = -1;
            else
                fightPlaying = true;
            return false;
        }

        // The playback's picture stays until the intro is staged, so the champion is never seen standing before the dance.
        if (!listedPlay.staged) {
            if (fightPictureShows) listedPlay.waited += step;
            const auto tracks = FightTracks(s, fight);
            listedPlay.staged = StagePotg(s, listedPlay, tracks) || listedPlay.waited >= PotgStageWait;
            if (!listedPlay.staged) return false;
            if (const auto pace = PickPlayPace()) DirectPlay(s, listedPlay, tracks, *pace);
        } else if (fightPictureShows) {
            listedPlay.shown += step;
        }
        if (!listedPlay.pictureTaken || FightView::NewPictureDue()) {
            listedPlay.pictureTaken = true;
            fightPicture = PotgIntroPicture(s, listedPlay, listedPlay.shown);
        }
        return true;
    }

    bool PlayIntroRuns() {
        return listedIntro;
    }

    bool PlayIntroShows() {
        return listedIntro && listedPlay.staged;
    }

    bool PlayIntroVoice(const Snapshot& s) {
        if (!listedIntro || !listedPlay.staged || !fightPictureShows || !IntroVoiceAllowed() || !listedPlay.play) return false;
        const Player* player = PlayerById(s, listedPlay.play->player);
        if (!player) return false;
        if (listedPlay.shown < listedPlay.VoiceStart()) {
            SoundPlayer::PrepareVoice(player->profile, player->skin, player->voicePref, !s.active);
            return false;
        }
        return SoundPlayer::PlayVoice(listedPlay.voiceToken, player->profile, player->skin, player->voicePref, !s.active, 1.0f);
    }

    namespace {
        const PotgShow* ListedPlayDirected() {
            if (!listedPlay.directed || listedIntro || listedPlayEnd < 0 || !fightPlaying || PlaybackSpeeds[static_cast<std::size_t>(fightSpeed)] != 1) return nullptr;
            return fightWatching == listedPlay.play->player ? &listedPlay : nullptr;
        }

    } // namespace

    bool TakeDirectedPicture(const Snapshot& s, const Fight& fight) {
        const PotgShow* show = ListedPlayDirected();
        if (!show) return false;
        const auto tracks = FightTracks(s, fight);
        const auto shot = DirectedCamera(s, *show, tracks, fightClock);
        if (!shot) return false;
        if (shot->camera) {
            fightPicture = DirectedPicture(s, fight, fightBarFades, *shot, fightClock, show->play->player, tracks, fightPictureShows);
            return true;
        }

        fightPicture = TakePicture(s, fight, fightBarFades, fightCamera, fightClock, fightWatching, fightPictureShows, 0, HandsLoweredAt(shot->hud), true);
        fightPicture.hudShown = shot->hud;
        return true;
    }

    void PlayIntroOver(const Snapshot& s, const ImRect& area, ImTextureID models, ImVec2 rendered) {
        const auto [start, shown] = PictureCrop(rendered, area.GetSize());
        PotgCard(s, listedPlay, listedHeading, area, listedPlay.shown, listedPlay.IntroSeconds() - PotgCutDip, {models, start, {start.x + shown.x, start.y + shown.y}, Metrics::WindowRounding});
    }

    void StopAtPlayEnd() {
        if (listedPlayEnd < 0 || listedIntro) return;
        // A frame at the fastest speed moves the clock well under a second.
        constexpr double Slack = 1;
        if (!fightPlaying || fightClock < listedPlay.play->start || fightClock > listedPlayEnd + Slack) {
            if (listedPlay.voiceToken) SoundPlayer::StopVoice(listedPlay.voiceToken);
            listedPlayEnd = -1;
            return;
        }
        if (fightClock < listedPlayEnd) return;
        if (listedPlay.voiceToken) SoundPlayer::StopVoice(listedPlay.voiceToken);
        fightClock = listedPlayEnd;
        fightPlaying = false;
        listedPlayEnd = -1;
    }

    namespace {
        void PotgTeams(const Snapshot& s, const FightPicture& picture, const ImRect& area) {
            const HudStage stage{area.Min, area.GetSize(), HudScale(area.GetSize())};
            if (HudArt::Get(HudArt::Piece::TeamHealthBlue) && HudArt::Get(HudArt::Piece::TeamHealthRed)) {
                TeamCardsArt(s, picture, stage, 0, false);
                TeamCardsArt(s, picture, stage, 1, false);
                return;
            }
            const float inset = std::round(ImGui::GetFontSize() * 0.8f);
            TeamRowOver(s, picture, 0, area.Min.x + inset, area.Min.y + inset, false, false);
            TeamRowOver(s, picture, 1, area.Max.x - inset, area.Min.y + inset, true, false);
        }

        // What goes over a show's picture. The card is part of the show, the rest is the game's interface.
        void ShowOver(const Snapshot& s, const PotgShow& show, const std::string& heading, const FightPicture& picture, const ImRect& area, const PotgFront& front, bool hud) {
            const ImVec2 size = area.GetSize();
            const double introSeconds = show.IntroSeconds();
            const bool intro = show.shown < introSeconds;
            if (intro && show.rewind) {
                if (show.shown >= RewindSeconds) PotgCard(s, show, heading, area, show.shown - RewindSeconds, BannerSeconds, front);
            } else if (intro) {
                PotgCard(s, show, heading, area, show.shown, introSeconds - PotgCutDip, front);
            } else if (hud) {
                const auto screen = ProjectToRect(picture.camera, size, area.Min);
                const float shown = picture.hudShown;
                // Bars show from outside the eyes too, so they stay as the camera goes into them; they come in as the play
                // starts.
                constexpr double BarsComing = 0.3;
                ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * static_cast<float>(std::clamp((show.shown - introSeconds) / BarsComing, 0.0, 1.0)));
                FightBars(s, picture, area.Min, size, screen);
                ImGui::PopStyleVar();
                HudPart(shown, HudLastPart, {}, [&] { FightNumbers(picture.numbers, area.Min, size, screen, NumberKeepOut(picture, area.Min, size, 0, true)); });
                if (const Player* player = picture.hud ? PlayerById(s, picture.watching) : nullptr) HudPart(shown, 1, {-60 * HudScale(size), 0}, [&] { HealthPanelOver(s, *player, *picture.hud, {area.Min, size, HudScale(size)}, picture.clock); });
                PotgTeams(s, picture, area);
                KillFeedOver(s, picture, area);
                KillRewardsOver(s, picture, area.Min, size);
                EyeOverlays(picture, area.Min, size);
                const ImVec2 middle(area.Min.x + size.x * 0.5f, area.Min.y + size.y * 0.5f);
                if (picture.watching && !picture.watchedDead && !picture.binoculars) HudPart(shown, 0, {}, [&] { FightCrosshair(middle); }, middle, CrosshairGrown);
            }
            if (const double fromCut = std::abs(show.shown - introSeconds); !show.rewind && fromCut < PotgCutDip) {
                const auto dip = static_cast<float>(1 - fromCut / PotgCutDip);
                ImGui::GetWindowDrawList()->AddRectFilled(area.Min, area.Max, UiColor::ScaleAlpha(IM_COL32_BLACK, dip * dip * (3 - 2 * dip) * ImGui::GetStyle().Alpha), front.rounding);
            }
        }

        void PotgOver(const Snapshot& s, const FightPicture& picture, const ImRect& area, const PotgFront& front) {
            ShowOver(s, potg, potg.moment == PotgMoment::Match ? "TOP PLAY" : "TOP PLAY OF THE ROUND", picture, area, front, true);
            const ImVec2 size = area.GetSize();
            const HudStage stage{area.Min, size, HudScale(size)};
            const float em = (std::max)(9.0f, 15 * stage.scale);
            const std::string skip = "CLICK TO SKIP";
            HudText({std::round(stage.Right(1880) - HudTextWidth(em, skip)), std::round(stage.Bottom(1036))}, em, skip, HudMuted, 0.8f);
        }

        // Once it is staged: its camera moves, its way out and the rewind's way in.
        void PlanShow(const Snapshot& s, PotgShow& show, const std::map<int, FightPose::Track>& tracks) {
            if (const auto pace = PickPlayPace()) DirectPlay(s, show, tracks, *pace);
            FlyAwayOf(s, show, tracks);
            if (show.rewind) show.heroSide = HeroSideOf(s, show, tracks);
            if (show.rewind || show.flyAway) WaysOf(s, show);
        }

        // What a show is at, at the seconds it has shown.
        struct ShowMoment {
            bool intro = false;
            double clock = 0; // The recording's.
            // Seconds past the play of the round's last kill, on its way home.
            double homeward = -1;
        };

        ShowMoment MomentOfShow(const PotgShow& show, double now) {
            const double introSeconds = show.IntroSeconds();
            if (show.shown < introSeconds) return {true, show.play->start};
            const double played = show.play->start + (show.shown - introSeconds);
            const double homeward = show.goesHome && show.flyAway ? played - *show.flyAway : -1;
            return {false, homeward > 0 ? HomeClock(show, homeward, now) : played, homeward};
        }

        FightPicture ShowPicture(const Snapshot& s, PotgShow& show, const ShowMoment& moment, float aspect) {
            if (moment.homeward > 0) return HomePicture(s, show, moment.homeward, s.seconds);
            if (moment.intro) return show.rewind ? RewindPicture(s, show, show.shown) : PotgIntroPicture(s, show, show.shown);
            const int player = show.play->player;
            const Fight fight = PotgFight(*show.play);
            const auto tracks = FightTracks(s, fight);
            const auto shot = DirectedCamera(s, show, tracks, moment.clock);
            if (shot && shot->camera) return DirectedPicture(s, fight, show.barFades, *shot, moment.clock, player, tracks, show.pictureShows);
            const float hud = shot ? shot->hud : 1;
            FightPicture picture = TakePicture(s, fight, show.barFades, {.aspect = aspect}, moment.clock, player, show.pictureShows, 0, HandsLoweredAt(hud), true);
            picture.hudShown = hud;
            return picture;
        }

    } // namespace

#ifdef _WIN32
    struct PlayShow::State {
        PotgShow show;
        std::string heading;
    };

    PlayShow::PlayShow(const Snapshot& s, const PlayOfTheGame::Play& play, const std::string& title) : state_(std::make_unique<State>()) {
        PotgShow& show = state_->show;
        show.play = play;
        show.rewind = PickRewindIntro();
        show.rewindFrom = s.seconds;
        show.pictureShows = true;
        state_->heading = Upper(title);
    }

    PlayShow::~PlayShow() = default;

    bool PlayShow::Stage(const Snapshot& s, bool reading) {
        PotgShow& show = state_->show;
        const auto tracks = FightTracks(s, PotgFight(*show.play));
        if (!reading) show.waited += ImGui::GetIO().DeltaTime;
        show.staged = StagePotg(s, show, tracks) || show.waited >= PotgStageWait;
        if (!show.staged) return false;
        PlanShow(s, show, tracks);
        // The first picture of a staged intro decides its dance, which says how long the intro is.
        if (!show.rewind) PotgIntroPicture(s, show, 0);
        return true;
    }

    double PlayShow::Seconds() const {
        const PotgShow& show = state_->show;
        return show.staged ? show.Seconds() : show.Seconds() + FlySeconds;
    }

    FightPicture PlayShow::Take(const Snapshot& s, double seconds, float aspect, BarFades& fades) {
        PotgShow& show = state_->show;
        show.shown = seconds;
        std::swap(show.barFades, fades);
        FightPicture picture = ShowPicture(s, show, MomentOfShow(show, s.seconds), aspect);
        std::swap(show.barFades, fades);
        return picture;
    }

    void PlayShow::Draw(const Snapshot& s, const FightPicture& picture, ImTextureID models, ImVec2 rendered, const ImRect& area, bool hud) const {
        const PotgShow& show = state_->show;
        const auto [start, shown] = PictureCrop(rendered, area.GetSize());
        ShowOver(s, show, state_->heading, picture, area, {models, start, {start.x + shown.x, start.y + shown.y}}, hud);
        ImGui::GetWindowDrawList()->AddRectFilled(area.Min, area.Max, UiColor::ScaleAlpha(IM_COL32_BLACK, 1 - show.FadedIn() * show.NotFadedOut()));
    }

    float PlayShow::SoundLevel() const {
        return state_->show.NotFadedOut();
    }

    SoundPlayer::Rendering::Opening PlayShow::Opening(const Snapshot& s) const {
        const PotgShow& show = state_->show;
        const Player& player = KnownPlayer(s, show.play->player);
        return {show.IntroSeconds(), show.VoiceStart(), player.profile, player.skin, player.voicePref};
    }
#endif

    void PotgPanel(const Snapshot& s) {
        using Clock = std::chrono::steady_clock;
        // Only one view can draw into the shared target in a frame, and the menu's may still be fading out. While
        // the menu's view is up the show plays on unseen.
        constexpr std::uint64_t MenuViewGoneMs = 100;
        KillcamLayer::Hide();
        const bool menuViewShown = Platform::TickMs() - fightViewDrawnAt < MenuViewGoneMs;
        const auto now = Clock::now();
        const auto since = [&](Clock::time_point at) { return std::chrono::duration<double>(now - at).count(); };
        if (!potg.decided) {
            if (since(potg.seenAt) < PotgSettleSeconds) return;
            potg.holdsPostMatch = potg.moment == PotgMoment::Match && KillcamLayer::CanHoldPostMatch();
            if (potg.moment == PotgMoment::Match && !potg.holdsPostMatch && !KillcamLayer::PostMatchUpFor(PotgPostMatchSettle) && since(potg.seenAt) < PotgPostMatchLongestWait) return;
            // The plays are worked out on a worker, so the show waits a moment for them.
            if (!PlayOfTheGame::Read(s.streams.get()) && since(potg.seenAt) < PotgSettleSeconds + PotgStageWait) return;
            potg.decided = true;
            potg.rewind = PickRewindIntro();
            potg.rewindFrom = s.seconds;
            potg.goesHome = potg.moment == PotgMoment::Round;
            potg.play = PotgPlayFor(s, potg.moment);
            potg.over = !potg.play || !s.players.contains(potg.play->player);
            potg.lastFrame = now;
            if (potg.over) return;
            potg.voiceToken = NextVoiceToken();
        }
        if (SkipClicked(potg.skipHeld)) {
            if (potg.voiceToken) SoundPlayer::StopVoice(potg.voiceToken);
            potg.over = true;
            return;
        }

        const auto& play = *potg.play;
        constexpr double LongestStep = 0.25;
        // The intro's picture is drawn unseen meanwhile, which brings the map in, and the wait counts once it is up.
        if (!potg.staged) {
            const auto tracks = FightTracks(s, PotgFight(play));
            ChampionAssets::Request(std::array{PotgLook(KnownPlayer(s, play.player))});
            if (potg.pictureShows) potg.waited += (std::min)(LongestStep, since(potg.lastFrame));
            potg.staged = StagePotg(s, potg, tracks) || potg.waited >= PotgStageWait;
            if (potg.staged) {
                // Pictures taken while waiting can show the champion standing before the dance was read.
                potg.pictureTaken = false;
                PlanShow(s, potg, tracks);
            }
        }

        // It waits for its first picture, then plays on whether in sight or not, as behind a menu.
        if (potg.staged && (potg.pictureShows || potg.shown > 0)) potg.shown += (std::min)(LongestStep, since(potg.lastFrame));
        potg.lastFrame = now;
        const double total = potg.Seconds();
        // A picture that stalls must not keep the game's post-match screen away.
        const bool heldTooLong = potg.holdsPostMatch && since(potg.seenAt) > PotgSettleSeconds + PotgStageWait + total + PotgHoldSpare;
        if (potg.shown >= total || heldTooLong) {
            if (potg.voiceToken) SoundPlayer::StopVoice(potg.voiceToken);
            potg.over = true;
            return;
        }
        if (menuViewShown) return;
        const ShowMoment moment = MomentOfShow(potg, s.seconds);
        const double homeward = moment.homeward;
        const bool inPlaceOfWorld = KillcamInPlaceOfWorld();
        const ImRect area = inPlaceOfWorld ? ImRect({0, 0}, ImGui::GetIO().DisplaySize) : ImmersiveRect();
        const ImVec2 size = area.GetSize(), pixels = inPlaceOfWorld ? KillcamLayer::TargetSize() : size;
        if (!potg.pictureTaken || FightView::NewPictureDue()) {
            potg.pictureTaken = true;
            potg.picture = ShowPicture(s, potg, moment, pixels.x / (std::max)(pixels.y, 1.0f));
        }

        const FightPicture& picture = potg.picture;
        auto frame = DrawFightView(s, picture, pixels);
        frame.loaded = EasedLoaded(frame.loaded);
        potg.pictureShows = frame.status == FightView::Status::Ready;
        potg.presence = potg.pictureShows ? potg.FadedIn() * potg.NotFadedOut() : 0;
        // The play's sound in place of the game's, as the killcam's. After the match the lobby holds only the local
        // champion's banks, so the match's are loaded. On the way home it stops where the play left the eyes and fades,
        // and the game's own comes back.
        const float home = homeward > 0 ? static_cast<float>(Math::Smoothstep(homeward / potg.flySeconds)) : 0;
        if (moment.intro) {
            if (IntroVoiceAllowed() && potg.staged && potg.pictureShows) {
                const Player& player = KnownPlayer(s, play.player);
                if (potg.shown >= potg.VoiceStart()) {
                    SoundPlayer::PlayVoice(potg.voiceToken, player.profile, player.skin, player.voicePref, !s.active, 1.0f);
                } else {
                    SoundPlayer::PrepareVoice(player.profile, player.skin, player.voicePref, !s.active);
                }
            }
        } else {
            SoundPlayer::Play(*s.streams, &potg, homeward > 0 ? *potg.flyAway : moment.clock, potg.pictureShows && homeward <= 0, ListenerOf(picture), EyesHearing(s, picture), !s.active, potg.presence * (1 - home));
        }
        if (SoundPlayer::Volume() > 0) SoundPlayer::SetGameLevel((std::max)(1 - potg.presence, home));
        if (frame.status == FightView::Status::Failed) {
            if (potg.voiceToken) SoundPlayer::StopVoice(potg.voiceToken);
            potg.over = true;
            return;
        }
        if (potg.pictureShows && potg.presence > 0.0f) worldViewReplaced.store(true, std::memory_order_release);
        if (inPlaceOfWorld) {
            if (potg.pictureShows) UnderInterface("Play of the game###WolperLedgerPotg", frame.texture, potg.presence, false, [&](ImVec2 display) { PotgOver(s, picture, ImRect({0, 0}, display), {frame.models}); });
            return;
        }

        // Over the game, which shows darkened round it. Behind every other panel.
        DrawFullscreenPictureWindow("Play of the game###WolperLedgerPotg", [&] {
            if (potg.pictureShows) {
                ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * potg.presence);
                ImGui::GetWindowDrawList()->AddRectFilled({0, 0}, ImGui::GetIO().DisplaySize, UiColor::ScaleAlpha(IM_COL32(0, 0, 0, 0x8c), ImGui::GetStyle().Alpha));
                ImGui::GetWindowDrawList()->AddImageRounded(frame.texture, area.Min, area.Max, {0, 0}, {1, 1}, UiColor::ScaleAlpha(IM_COL32_WHITE, ImGui::GetStyle().Alpha), Metrics::WindowRounding);
                PotgOver(s, picture, area, {frame.models, {0, 0}, {1, 1}, Metrics::WindowRounding});
                ImmersiveRim(area);
                ImGui::PopStyleVar();
            }
            LoadingOverPicture(area.Min, size, frame);
        });
    }

    PotgStatus CurrentPotgStatus() {
        return {
            potg.pictureShows && potg.presence > 0.0f,
            potg.moment == PotgMoment::Match,
            potg.play.has_value(),
            potg.decided,
        };
    }

} // namespace MatchLedger::Ui::Detail
