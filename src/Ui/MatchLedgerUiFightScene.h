#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "Assets/MatchLedgerChampionAssets.h"
#include "Audio/MatchLedgerSoundPlayer.h"
#include "FightView/MatchLedgerFightPose.h"
#include "FightView/MatchLedgerFightView.h"
#include "Hud/MatchLedgerHudArt.h"
#include "Hud/MatchLedgerHudFonts.h"
#include "Hud/MatchLedgerMovieArt.h"
#include "Hud/MatchLedgerTitles.h"
#include "Model/MatchLedgerPlayOfTheGame.h"
#include "Model/MatchLedgerPlayback.h"
#include "Ui/MatchLedgerUiCommon.h"

namespace MatchLedger::Ui::Detail {

    inline constexpr float UntilItGoes = 1e7f;
    // How long after an effect set off or was stopped it is still looked for: all but a few of the game's are over by then.
    inline constexpr float EffectsPlayOutWithin = 6;
    inline ImGuiID floatingTakesClicksId = 0;

    // From when on an effect plays, and for how long.
    struct EffectSpan {
        float since = 0, activeFor = Effects::PlaysOut;
    };

    // When what a device shows at some point of its use plays, None while that is still to come by the clock. FullCharge is
    // how many seconds the device charges for.
    std::optional<EffectSpan> SpanOf(ChampionAssets::AbilityEffect::When when, const FightPose::SupportUse& use, float fullCharge, float clock);

    struct PotgStatus {
        bool showing = false;
        bool matchPlay = false;
        bool hasPlay = false;
        bool decided = false;
    };

    inline FightView::Camera fightCamera;

    struct PlayRow {
        std::string title;
        PlayOfTheGame::Play play;
        bool ofMatch = false;
    };

    enum class FightEventKind {
        Kill,
        Ultimate,
        Respawn
    };

    struct FightEvent {
        double at = 0;
        FightEventKind kind = FightEventKind::Kill;
        int player = 0, victim = 0;
        Position where;
    };

    struct FightWalker {
        Position at;
        float yaw = 0, pitch = 0;
        // Their point, or the one after it, may be of a pawn they possess (FightPose::MayBePossessed).
        bool mayBeOnPawn = false;
        bool inSight = false; // The map leaves them in view. Looked for with opponents only.
    };

    struct FightEyes {
        Position at;
        float yaw = 0, pitch = 0;
        bool held = false;
    };

    struct FightMark {
        ImRect box;
        int player = 0;
    };

    enum class TargetLook : std::uint8_t {
        Healing,
        Kasumi,
        Jenos
    };

    // An ability's targeter on the player it is aimed at, around their body's middle.
    struct TargetMark {
        Position middle;
        float halfHeight = 0;
        float alpha = 0;
        TargetLook look = TargetLook::Healing;
    };

    struct FightBar {
        int player = 0;
        Position anchor;
        float distance = 0; // Along the floor, from the eye.
        Playback::BarShape shape;
        float shown = 0;           // An opponent's fades with whether they can be seen.
        bool throughWalls = false; // Shown wherever they are, as teammates and, by the setting, opponents are.
        Playback::StreakShown streak;
        bool pastFullDamage = false; // An opponent farther off than the viewer's weapon does all its damage.
        bool healingCut = false;     // A teammate who is healed for less than usual.
    };

    // The portrait the game puts over a teammate's body until they are back.
    struct DeadMark {
        int player = 0;
        Position anchor;
        float distance = 0; // Along the floor, from the eye.
        float waitLeft = 0; // The share of their wait still ahead of them.
        float shown = 0;
    };

    // What the game marks as the objective in the world: a capture point, or the payload.
    struct ObjectiveMark {
        Position place;
        int side = 0; // As FightView::PointState::status.
        bool payload = false;
    };

    // What the game puts over a deployable or a pet in the world: a round sign, which keeps to the picture's edge and points
    // the way while it is out of sight, and a bar of its health.
    struct WorldSign {
        Position place;
        float distance = 0; // Along the floor, from the eye.
        Effects::Relation whose = Effects::Relation::Owner;
        float shown = 1;
        bool marked = false;
        int icon = 0;
        float scale = 1;
        bool sameSize = false; // Far off as close by.
        bool onlyAtEdge = false;
        bool lit = false;
        float age = 0;
        float goneFor = -1; // Negative while it stands.
        bool broughtDown = false;
        float shellLeft = -1;   // The share of its way one of Viktor's Barrage shells still has, negative for anything else.
        Playback::BarShape bar; // No ticks for none.
    };

    // An opponent's shot or deployable that is about to go off, of which the game warns whoever is near.
    struct Threat {
        Position at;
        int icon = 0;          // EDeployableOverlayIcon.
        float radius = 0;      // Of its blast, in engine units.
        float scale = 1;       // Of its sign.
        bool flickers = false; // Its sign does, for whoever its blast would reach.
    };

    struct BarPlace {
        float scale = 1, left = 0, top = 0, width = 0, height = 0, armorTop = 0, armorHeight = 0, caratTop = 0;
        float nameTop = 0, namePixels = 0; // As HudText takes them.
    };

    enum class NumberLook {
        Damage,
        Immune,
        Crit,
        Headshot,
        Shield,
        Capped,
        Healing,
        CritText
    };

    struct FightNumber {
        Position at;
        float distance = 0; // Along the floor, from the eye.
        Playback::NumberMotion motion;
        NumberLook look = NumberLook::Damage;
        int amount = 0;
    };

    struct FightHud {
        std::optional<VitalsRecord> vitals;
        Playback::PanelBar bar;
        // Under the health bar while in combat and hurt: how much of the time to healing is left, 0 to 1.
        struct CombatBar {
            float share = 0, alpha = 0;
        };

        std::optional<CombatBar> combat;
        std::optional<PlayerStateRecord> state;
        Playback::PanelStreak streak;
        // The part of the map they are in, empty outside of all. ObjectiveMap keeps the maps it has read, and so the text.
        std::string_view area;
        // The signs beside the panel of the marks others have put on them: which of TgPawn.HudSkillsMarkTypes each is, 0 for
        // none, and for how long it has been there.
        struct Mark {
            std::uint8_t type = 0;
            float age = 0;
        };

        std::array<Mark, 6> marks{};
        std::optional<LoadoutRecord> loadout;
        std::optional<int> credits;
        // Alternate fire, ultimate, Q and F.
        std::array<Playback::AbilityState, 4> abilities{};
        // How the game draws the square of a device, by what it asks in this order (UIComponent_HudSkillIcon).
        struct Square {
            enum class State : std::uint8_t {
                Cooling,
                InUse,
                Locked,
                Ready
            };

            State state = State::Ready;
            // Seconds since it became ready, for as long as the flash over it lasts, else negative.
            float readyFor = -1;
            int charges = 0; // Left of an ability that holds several uses.
            float cooldownLeft = 0;
            float cooldownLength = 0;
        };

        // The weapon's, then those of `abilities` in their order. The ultimate's is Cooling until it is charged.
        std::array<Square, 5> squares{};
        // A champion with two stances (HudArt::ChampionDevices::secondWeapon) has the weapon and the alternate fire of the one
        // they are in up there, and here those of the other, which stand small and dim beside the row.
        bool secondStance = false;
        std::array<Square, 2> otherStance{};
        // Seconds since they last changed it.
        float stanceAge = FLT_MAX;
        // Which of `squares` shows an icon of its pawn's (HudArt::PawnIcon) in place of its device's, -1 for none.
        int pawnIconSquare = -1;
        // VII's (FireModeAt), whose weapon shows there once more for each of the other two.
        std::optional<int> fireMode;
        // Whether they have changed stance or mode in the match, from when on the game shows those beside the row fainter.
        bool changedOnce = false;
        // Seconds since the ultimate became ready, or not ready, as it is now, and its charge then.
        float ultAge = 0;
        int ultFrom = 0;
        // Only some players' ammo reaches the recording client; the rest read 0 throughout.
        bool ammoRecorded = false;
        // The weapon by the device its shots carry, 0 before any, and the rounds it holds, 0 when unknown.
        int weapon = 0, magazine = 0;
        // The rounds give way to a reload's ring, which grows as it goes.
        struct Reload {
            float done = 0; // 0 to 1.
            float ring = 0, ringScale = 1;
            float rounds = 1;
        };

        Reload reload;
        // How far the charge the weapon is held at has got, 0 to 1, negative while none is held.
        float charge = -1;
        // The needles round the crosshair of the hits the player landed lately, all their damage together.
        struct HitMarker {
            float age = 0, damage = 0;
            bool headshot = false;
        };

        std::optional<HitMarker> hit;
        // Where damage came from: the angle from straight ahead, clockwise in radians.
        struct HitBearing {
            float angle = 0, age = 0;
            Playback::HitBearingKind kind;
        };

        std::vector<HitBearing> bearings;
        // The signs round the crosshair of what is about to go off near the player.
        struct ThreatSign {
            // Red, yellow and white, in the order of the movie's frames.
            enum class Light : std::uint8_t {
                Reached,
                Near,
                Flicker
            };

            Light light = Light::Near;
            int icon = 0;
            float angle = 0; // As a HitBearing's.
            float scale = 1;
        };

        std::vector<ThreatSign> threats;
        // The timer bars over the ability row, the lowest first and three at most, as the game stacks them: whose
        // name each carries and how much of it is filled.
        struct CastBar {
            int device = 0;
            float share = 0;
        };

        std::vector<CastBar> castBars;
        // The signs over the middle of the view of what holds, slows or hurts the player, in the order the game places
        // them, with how much of its time each has left, how far it has come in and its middle on the stage.
        struct StatusSign {
            HudArt::Piece icon = HudArt::Piece::Count;
            const char* name = "";
            float left = 0;
            float alpha = 1;
            float middle = 0;
        };

        std::vector<StatusSign> statusSigns;
        Playback::HealFeedShown healFeed;
    };

    struct BinocularsView {
        // The pawn's heading, 0 to 65535 as the engine turns.
        int yaw = 0;
        // The targeting aim's trace ended on an opponent (nTargets), and how far that is from the pawn, in engine units
        // as the scene writes them.
        bool target = false;
        float range = 0;
        int shellsUsed = 0;
        float timeLeft = 1; // Of the time the binoculars can stay up, 0 to 1.
        // How much of the wait after a shell is still to go, 0 to 1 (fRefireTimerPercent).
        float refire = 0;
        // How far the reticule's arrows have moved from where the last change of lock left them toward where the lock
        // puts them now, 0 to 1 over the scene's 0.1 s tween.
        float arrowsMoved = 1;
        bool Locked() const {
            return target && refire <= 0;
        }
    };

    struct SevenView {
        // HO_SevenUlt is up, while Decree 77 fires.
        bool ult = false;
        // CircleTarget's frame, 0 based: 99 less the distance to the nearest opponent the mask has locked, in 16s of
        // engine units (TgPawn_Seven.r_nClosestTargetDistance).
        int circleFrame = 49;
        // The Heavy SMG's fire mode: 0 Burst, 1 Mag Dump, 2 Automatic.
        int fireMode = 0;
    };

    // Koga's energy, which UIHudKoga shows in three boxes.
    struct EnergyView {
        static constexpr int Boxes = 3;
        static constexpr float PerBox = 40;
        static constexpr int PulseFrames = 9;
        static constexpr float FramesPerSecond = 24;

        float filled = 0;                // How many of the boxes, 0 to 3.
        std::array<int, Boxes> pulses{}; // How far each box's white pulse is since it last got full, 0 for none.
    };

    // A champion's own gauge round the crosshair: the parts of its movie that show, and how.
    struct GaugeView {
        // What a mask leaves of a part, in degrees clockwise from 12 o'clock about a point of the stage.
        struct Wedge {
            float x = 0, y = 0;
            float reach = 0;
            float from = 0, to = 0;
        };

        // Or from one place across the stage to another.
        struct Span {
            float left = 0, right = 0;
        };

        struct Part {
            int part = 0;
            int frame = 0;
            float alpha = 1;
            std::optional<Wedge> wedge;
            std::optional<Span> span;
        };

        MovieArt::Art art{};
        float alpha = 1;
        std::array<Part, MovieArt::ManaPipsParts::Count> parts{}; // The gauge of the most parts.
        std::size_t count = 0;

        void Show(const Part& part) {
            parts[count++] = part;
        }
    };

    // UIHudSniper's marks behind Kinessa's scope, by the seconds since each last began, negative for one that hasn't.
    struct SniperMarks {
        static constexpr float ClosingSeconds = 0.05f; // The movie fades in and out over them.
        float opened = 0;
        float closed = -1;
        float charging = -1;
        float chargeSeconds = 0; // What a full charge takes.
        float shot = -1;
        bool valentina = false; // In the look of that skin of hers.
    };

    struct TeamTile {
        int player = 0;
        bool hidden = false, dead = false;
        std::optional<VitalsRecord> vitals;
        float health = 0; // The share of the card's bar that is filled, which runs behind the vitals.
        float respawnIn = -1;
        int ult = -1; // The charge in percent, negative when unknown. Some ultimates need less than 100.
        bool ultReady = false;
        float ultSince = 0; // When the ultimate became ready, or not ready.
        Playback::StreakShown streak;
    };

    struct TopBar {
        std::array<std::vector<TeamTile>, 2> sides;
        std::array<int, 2> kills{};
        // Negative for a match that has neither points nor an objective recorded.
        std::array<int, 2> points{-1, -1};
        int goal = 0; // The points that win.
        std::array<int, 2> teams{-1, -1};
        std::optional<ObjectiveRecord> objective;
        int setupSeconds = 0; // Counted until the gates open, 0 for none.
        // How far the clips of the capture, the push and the overtime have come in, 0 to 1.
        float captureShown = 0, pushShown = 0, overtimeShown = 0;
        float overtimeLeft = 0; // Its share.
        float payload = 0;      // The share of its way it has come.
        int payloadPushed = 0;  // 1 forward by the attackers, -1 while it rolls back.
        bool payloadContested = false;
    };

    enum class Accolade : std::uint8_t {
        FirstBlood,
        DoubleKill,
        TripleKill,
        QuadraKill,
        PentaKill,
        HexaKill,
        KillingSpree,
        Rampage,
        Unstoppable,
        Savage,
        Immortal,
        Godlike,
        Annihilation,
        Shutdown
    };

    struct KillNotices {
        struct FeedLine {
            int killer = 0, victim = 0;
            float y = 0, alpha = 0;
        };

        struct RewardLine {
            Playback::RewardNote note;
            float y = 0, scale = 1, alpha = 0;
        };

        // The notify clip over the middle, which shows the newest accolade or objective alert.
        struct NotifyLine {
            std::string text;
            float scale = 1, alpha = 0;
            bool opponents = false; // It tells what they got.
        };

        std::vector<FeedLine> feed;
        std::vector<RewardLine> rewards;
        std::optional<NotifyLine> notify;
        // Seconds since the newest kill or elimination of the watched player's, whose mark flashes over the crosshair.
        std::optional<float> killAge;
        // Whose side the colours take: the watched player's, else the recording player's.
        int viewersTeam = -1;
    };

    // When something else than the player's own doings keeps the camera out of their eyes: the pawn they possess, a status,
    // a blow they get up from again.
    struct HeldOut {
        float from = 0;
        float until = 0;
        float distance = 1; // ChampionAssets::DeviceView::CameraWay::distance.
    };

    struct FightPicture {
        FightView::Camera camera;
        double clock = 0;
        std::map<int, FightWalker> walkers;
        std::vector<FightView::Actor> actors;
        std::vector<FightView::ShotShape> shots;
        std::vector<FightView::Piece> pieces;
        std::vector<FightView::Bubble> bubbles;
        std::vector<Effects::Placement> effects;
        std::vector<FightView::PointState> points;
        std::vector<FightView::MoverState> movers;
        // Whose eyes these are, or 0, and whether that player is dead at this moment.
        int watching = 0;
        bool watchedDead = false;
        // What the game lays over the view of a dead player. It goes as the rest of the HUD comes back with the respawn.
        struct DeathScreen {
            float shown = 1, topShown = 1; // The bands, 0 to 1. The upper one slides in.
            int respawnIn = -1;            // Whole seconds, negative when unknown.
            int killer = 0;
        };

        std::optional<DeathScreen> deathScreen;
        // How much earlier than the clock everyone but the watched player is shown, as that player's game had them.
        double othersEarlier = 0;
        // The camera stands behind the watched player, or is on its way there or back, as the game's does for some abilities, emotes and mounts.
        bool outsideEyes = false;
        std::vector<HeldOut> heldOut; // Around this moment, or their death, on the clock of the watched player's own doings.
        // Whether what the game's camera has in front of the eye in first person shows: from the start of the way back, and
        // with the camera so close behind them, as by a wall at their back, that their own body isn't drawn.
        bool lensShown = false;
        // The effects on the watched player's joints don't show, those on their pawn itself do.
        bool ownSocketsHidden = false;
        std::string spectating; // The teammate a dead player watches.
        std::optional<FightView::Hands> hands;
        float ownShieldLeft = 1; // The share of its health left to Vivian's own shield, which her weapon draws.
        // The game's overlay over these eyes while a scope is up, and what UIHudSniper shows on it, a moment longer.
        std::optional<MovieArt::Art> scope;
        std::optional<SniperMarks> sniper;
        // The scenes an ultimate puts over its user's own eyes.
        std::optional<BinocularsView> binoculars;
        std::optional<SevenView> seven;
        std::optional<GaugeView> gauge;
        std::optional<EnergyView> energy;
        // Every living player whose health is recorded, farthest first, and which of them to ask the map about.
        std::vector<FightBar> bars;
        std::vector<FightView::Sight> sights;
        std::vector<DeadMark> deadMarks;
        std::vector<ObjectiveMark> objectiveMarks;
        std::vector<WorldSign> worldSigns;
        std::vector<Threat> threats;
        // Oldest first, so the newest lie on top.
        std::vector<FightNumber> numbers;
        // Through living eyes only.
        std::optional<FightHud> hud;
        // How far jumps and landings throw the bottom of the HUD, in pixels of a stage 1920 wide.
        std::array<float, 2> hudShake{};
        // Heads Kinessa's Headhunter has locked on to, through her eyes, and how long it has been running.
        std::vector<Position> lockedHeads;
        float lockedFor = 0;
        std::vector<TargetMark> targetMarks;
        TopBar top;
        KillNotices notices;
        // A directed play's shot from outside the player's eyes: the player whose eyes its sound is still heard
        // through, and those eyes, so a cut doesn't move the sound.
        int heardThrough = 0;
        FightView::Camera ears;
        // Through the eyes of a directed play as its camera arrives in them or is about to leave: how far the HUD has
        // come in, 0 to 1.
        float hudShown = 1;
    };

    enum class Outlined : std::uint8_t {
        Player,
        BodyLeft,
        Pet,
        Deployable,
        PetSign,
        DeployableSign
    };

    // How opponents' bars and everyone's outlines come in and go out.
    struct BarFades {
        struct OutlineFade {
            float share = 0;
            std::uint32_t picture = 0; // The one it was last asked for in.
        };

        std::map<int, float> shown;
        std::map<std::pair<Outlined, int>, OutlineFade> outlines;
        std::uint32_t picture = 0; // Counts them.
        std::chrono::steady_clock::time_point at;
        double clock = -1; // The moment of the match the last one showed.
        float step = 0;    // Seconds from the picture before to this one.
        // Whose eyes the fades were for. A cut to other eyes or to another moment starts them over, since what the old view saw
        // says nothing about the new one.
        int watching = 0;
        bool startOver = false; // This picture did.
        // Who can be seen is worked out against the map at once, for pictures drawn faster than the graphics card answers.
        bool atOnce = false;
    };

    using SocketKey = std::tuple<const void*, const void*, float, float, std::string>;

    struct ScopeView {
        float fieldOfView = 0;
        std::optional<MovieArt::Art> overlay;
        float share = 1;     // How far the view has narrowed toward fieldOfView.
        float lensShift = 0; // Degrees the first-person weapon's own lens changes by meanwhile.
        std::optional<SniperMarks> sniper;
        float Narrowed(float usual) const {
            return fieldOfView > 0 ? usual + (fieldOfView - usual) * share : usual;
        }
    };

    // What a device in use does to its user's own view (ChampionAssets::DeviceView::WhileFiring), eased as the game eases it:
    // units the eyes move up, and degrees the view widens.
    struct ViewWhileFiring {
        float eyeShift = 0;
        float fieldOfView = 0;
    };

    enum class Outside : std::uint8_t {
        No,
        Mount,
        Other
    };

    // The sixtieths of a second CameraOutAt walks back over to settle how far out the camera is.
    inline constexpr int CameraMoveSteps = 24;

    struct CameraOut {
        float zoom = 0; // How far behind the eyes, 1 for the usual way.
        float back = 0; // The seconds its way back takes.
        Outside why = Outside::No;
        Outside now = Outside::No; // Why it should be out at this moment.
    };

    struct OutOfEyes {
        FightView::Camera camera;
        float zoom = 0;
    };

    struct StatusSpan {
        EffectRecord entry;
        float start = 0, lasted = UntilItGoes;
        const Player* causer = nullptr; // Whose skin it shows in, null for the wearer's own.
    };

    struct StatusList {
        std::vector<StatusSpan> spans;
        std::vector<float> changes; // When any of them came, went or was renewed, in order.
    };

    // The share left of a status that runs out. Extra counts up when it starts over, which its recorded end may have missed.
    float StatusLeft(const PlayerStreams& streams, const EffectRecord& status, float clock);

    // What the game lays over a player's own materials (TgPawn's OverlayMaterials) while they hold a shield, and while no
    // crowd control takes hold of them.
    inline const ChampionAssets::OverlayMaterials ShieldSheen{.everyone = "fx_generic_status.materials.mic_shield_overlay_a", .enemy = "fx_generic_status.materials.mic_shield_overlay_a_enemy"};
    inline const ChampionAssets::OverlayMaterials ControlImmunitySheen{.everyone = "fx_generic_status.materials.mic_shield_overlay_immortal_a", .enemy = "fx_generic_status.materials.mic_shield_overlay_immortal_a_enemy"};

    inline FightPicture fightPicture;
    inline bool fightPictureShows = false;
    inline float fightBarShown = 0;
    inline std::uint64_t fightViewDrawnAt = 0;
    inline BarFades fightBarFades;
    // The card's icons and names as last drawn. A click finds its player here instead of on a
    // button of its own, so wheel and drag keep working over a crowd of icons.
    inline std::vector<FightMark> fightMarks;
    // The team cards over the fullscreen view as last drawn; a click on one watches through that player's eyes.
    inline std::vector<FightMark> fightCards;
    inline bool floatingOverTimeline = false;

    PotgStatus CurrentPotgStatus();
    bool KillcamSkippedFor(double diedAt);

    const std::vector<PlayRow>& PlayRows(const Snapshot& s);
    Fight PlayFight(const Snapshot& s, const PlayRow& row);
    bool PlayListed(const Snapshot& s, const PlayRow& row);
    const std::vector<FightEvent>& FightEvents(const Snapshot& s, const Fight& fight);
    std::span<const FightEvent> MarkedEvents(const Fight& fight, std::span<const FightEvent> events, double clock);
    std::span<const FightEvent> EventsSoFar(std::span<const FightEvent> events, double clock);
    bool HasObjective(const Snapshot& s);
    const std::vector<Playback::Moment>& FightMoments(const Snapshot& s, const Fight& fight);
    std::vector<double> SkipTargets(const Snapshot& s, const Fight& fight, const std::vector<Fight>& fights);
    std::array<int, 2> KillsUntil(const Snapshot& s, const std::vector<FightEvent>& events, double clock);
    bool KnownSpot(const Position& where);
    double EyeHeight(const Player& player);
    std::map<int, FightPose::Track> FightTracks(const Snapshot& s, const Fight& fight);
    // The track of the player in a stream slot between two moments.
    FightPose::Track TrackBetween(const Snapshot& s, int slot, double from, double to);
    // How someone who fell off the edge of the map, whom nobody killed, went on from their last point of the life they are in
    // at a moment or had before it.
    std::optional<FightPose::Fall> FallOffMap(const FightPose::Track& track, const Player& player, double clock);
    std::optional<FightWalker> BodyAt(const FightPose::Track& track, float clock);
    // Whether the body jumps from one place to the other between two moments, as by a teleport, rather than moving there.
    bool JumpsBetween(const FightPose::Track& track, double from, double to);
    // Whether an event is the game's word that the player in a stream slot came out of a portal or a respawn beacon.
    bool LeavesPortal(const FlashRecord& event, int slot);
    // Turned to where they aim, and as everyone else sees their body turn after that.
    std::optional<FightWalker> AimingBodyAt(const FightPose::Track& track, float clock);
    std::optional<FightWalker> FacingBodyAt(const FightPose::Track& track, float clock);
    // As a picture shows it: players see their own body turn with their view.
    std::optional<FightWalker> ShownBodyAt(const FightPose::Track& track, float clock, bool watched);
    std::optional<FightView::LightFade> LightFadeOf(const FightPose::Track& track, int player, double clock);
    std::optional<FightEyes> EyesAt(const std::map<int, FightPose::Track>& tracks, const Player& player, double time);
    // Moves a player's eyes from their place on the pawn to where their game has them: they follow stairs and slopes late,
    // and the recording player's follow late when the server throws them.
    void TrailPawn(const Snapshot& s, const Player& player, const FightPose::Track& track, double clock, FightEyes& eyes, float share = 1);
    // Lillith's armour is her blood (TgPawn_Vampire's UIHBAT_BloodHealth).
    Playback::BarShape BarOf(const Player& player, const VitalsRecord& vitals, float trail);
    const FightBar* BarOfPlayer(std::span<const FightBar> bars, int player);
    BarPlace PlaceBar(const FightBar& bar, ImVec2 anchor, float hudScale);
    bool FightHasHeight(const Snapshot& s, const Fight& fight);
    void AimCameraAtFight(const Snapshot& s, const Fight& fight, const std::vector<FightEvent>& events, float aspect);
    int FightMarkAt(ImVec2 point);
    void TakeMouse();
    // Back to the small view, through the same eyes.
    void LeaveFullscreen();
    // Pauses on the moment, through the same eyes or from the same place.
    void EnterPhotoMode();
    // Back to the view it was entered from.
    void LeavePhotoMode();
    void StopWatching();
    void WatchPlayer(const Snapshot& s, const Fight& fight, int id);
    void MoveFightCamera(const Snapshot& s, const Fight& fight, ImVec2 at, ImVec2 pixels, bool pictureShows);
    void CheckWatching(const Snapshot& s, const Fight& fight);
    std::optional<Position> StandingAt(const FightPose::Track& track, float at);
    std::array<float, 3> AlongJoint(const float (&m)[3][4], const std::array<float, 3>& v);
    std::optional<Effects::Stand> SocketOnBody(const ChampionModel::Clips& clips, const ChampionModel::Pose& pose, const Position& where, float yawDegrees, float bodyScale, float feet, const ChampionAssets::MeshSocket& socket);
    std::optional<Effects::Stand> SocketOnModel(const ChampionAssets::Model& model, const ChampionModel::Clips& clips, const ChampionModel::Pose& pose, const Position& where, float yawDegrees, const ChampionAssets::MeshSocket& socket);
    // A clip played once and then another looped, or without one the first's end held. Empty without either (-1).
    ChampionModel::Pose IntroThenLoop(const ChampionModel::Clips& clips, int intro, int loop, float age);
    std::optional<Position> KeptSocket(const SocketKey& key, bool keep, const std::function<std::optional<Position>()>& work);
    // As FightPose::Choose, with the player's DoingsOf or DoingsOfDead and their ActionsLead. One picture asks for a body at
    // the same moment several times, to draw it and for what hangs on its sockets: each stand is kept until the next picture.
    const FightPose::Stand& StandInPicture(const ChampionAssets::Model& model, const FightPose::Track& track, const FightPose::Doings& doings, int player, double time, float yaw, float pitch, const ChampionAssets::Emote* emote, double lead);
    Effects::Vec3 EffectVector(const Position& p);
    bool PlaceSystems(std::span<const Effects::Placed> systems, Effects::Placement placement, std::vector<Effects::Placement>& out);
    ChampionAssets::Look LookOf(const Player& player);
    // To whose view it is. With no team to go by, as in a replay's free camera, the first team is taken as the viewer's.
    Effects::Relation RelationTo(const Player& player, int watching, int viewersTeam);
    // A deployable as its owner's skins dress it. The stamp left where someone was killed is an item of its killer's own.
    ChampionAssets::WornPiece WornDeployable(int type, const Player* owner);
    int PlayerOfSlot(const Snapshot& s, std::uint8_t slot);
    int SlotOfPlayer(const Snapshot& s, int player);
    bool HitCode(const CombatRecord& record);
    std::vector<float> TakeHitsShown(const Snapshot& s, int player, double clock);
    int WeaponAt(std::span<const ShotRecord> shots, float clock);
    // The rounds a weapon holds. What the tables say grows with cards, talents and items: the most it held lately says how far.
    int MagazineAt(std::span<const PlayerStateRecord> states, int weapon, float clock);
    void RequestHudArt(const Snapshot& s, double moment);
    void PreloadMatch(const Snapshot& s, const Fight& fight, const Position& eye, double clock, bool models);
    // The recording player's own camera, shakes and scope and all, where the recording has it with a player's pawn.
    struct RecordedView {
        FightView::Camera camera;
        int target = 0; // Whose pawn it goes with, their own unless they are dead.
        bool outsideEyes = false;
    };
    std::optional<RecordedView> RecordedViewAt(const Snapshot& s, const std::map<int, FightPose::Track>& tracks, const Player& player, double clock);
    std::optional<FightView::Camera> OwnEyesCamera(const Snapshot& s, const std::map<int, FightPose::Track>& tracks, const Player& player, double clock);
    // One that is drawn next has its map drawn while the crew does the rest (FightView::DrawMapAhead).
    FightPicture TakePicture(const Snapshot& s, const Fight& fight, BarFades& fades, const FightView::Camera& camera, double clock, int watching, bool mayLoad, int sideOf = 0, float handsLowered = 0, bool drawnNext = false);
    void TakeFightPicture(const Snapshot& s, const Fight& fight);
    ScopeView ScopeAt(const Snapshot& s, const Player& player, double clock, bool mayLoad);
    FightPose::Magazine HeldMagazine(const Snapshot& s, const Player& player, double clock);
    // Io's Moonlight, 0 to 1 of the most she holds, by her heal's view.
    float MoonlightAt(const Snapshot& s, const Player& player, const ChampionAssets::DeviceView& view, float at);
    // Nothing for a champion without one, nor while it is hidden. Koga's is EnergyAt's.
    std::optional<GaugeView> GaugeAt(const Snapshot& s, const Player& player, double clock, bool mayLoad);
    // Koga's energy; nothing for another champion.
    std::optional<float> EnergyOf(const PlayerStreams& streams, float at);
    // When it last rose to an amount after `from` and up to `at`.
    std::optional<float> EnergyReached(const PlayerStreams& streams, float amount, float from, float at);
    // His gauge; nothing for another champion, nor while it is full in the item shop.
    std::optional<EnergyView> EnergyAt(const Snapshot& s, const Player& player, double clock);
    // Which of its three VII's weapon is in.
    int FireModeAt(const PlayerStreams& streams, float clock);
    void TakeUltimateScenes(const Snapshot& s, const Fight& fight, const std::map<int, FightPose::Track>& tracks, const Player& player, const FightEyes& eyes, double moment, bool mayLoad, FightPicture& picture);
    std::optional<FightView::Hands> HandsAt(const Snapshot& s, const Player& player, const std::map<int, FightPose::Track>& tracks, double clock, bool mayLoad);
    // None for a socket at or behind the eyes, which the hands' lens can't show, unless behindEyes asks where it stands anyway.
    std::optional<Position> SocketThroughEyes(const FightView::Camera& camera, const ChampionAssets::Hands& seen, float handsFieldOfView, const ChampionModel::Pose& pose, const ChampionAssets::MeshSocket& socket, Effects::Vec3* facing = nullptr, float lowered = 0, Effects::Vec3* socketUp = nullptr, bool behindEyes = false);
    std::optional<Position> OwnSocketAtMoment(const Snapshot& s, const Player& player, const std::map<int, FightPose::Track>& tracks, const std::string& socket, double moment, bool keep, bool behindEyes = false);
    FightPose::Doings DoingsOf(const Snapshot& s, int id);
    // How much later than their own game showed them a player's doings were recorded: for the recording player, the
    // server's echo of what their game did at once; 0 for everyone else. Their doings show at the clock plus this.
    double ActionsLead(const Snapshot& s, int id);
    // The middle of a player's recorded pings in seconds (PlayerReplicationInfo.Ping is in 4 ms), 0 without any.
    double PingSeconds(std::span<const ScoresRecord> scores);
    // DoingsOf with the devices that switch the first-person tree's toggles, for the hands.
    FightPose::Doings HandDoingsOf(const Snapshot& s, int id, double clock);
    ViewWhileFiring WhileFiringAt(const Snapshot& s, const Player& player, double clock, bool mayLoad);
    // HeldOut near the moment and on its clock.
    CameraOut CameraOutAt(const FightPose::Track* track, const FightPose::Doings& doings, double moment, bool mayLoad, std::span<const HeldOut> heldOut);
    float MountOffsetShare(std::span<const PlayerStateRecord> states, float clock);
    double ClearShare(const Position& pivot, const Position& eye);
    Position ClearOfWalls(const Position& pivot, const Position& eye);
    std::span<const Playback::GateChange> GateChangesOf(const Snapshot& s);
    FightView::Camera CameraFrom(const Snapshot& s, const Player& player, double clock, const Position& pivot, const Position& from, float yaw, float pitch, const std::array<double, 3>& offset);
    OutOfEyes BehindEyes(const Snapshot& s, const Player& player, double clock, const FightEyes& eyes, const CameraOut& out, const ChampionAssets::Mount* mount, float mountArrived);
    TopBar TakeTop(const Snapshot& s, const Fight& fight, double moment);
    KillNotices TakeKillNotices(const Snapshot& s, const Fight& fight, const FightPicture& picture, int viewersTeam);
    std::optional<float> HeldShowsSince(ChampionAssets::HeldWhen when, const FightPose::Doings& doings, float clock, float ammoShare = 0);
    // Calls place(started, activeFor) for each time a play started an effect of this system `at` seconds into its clip that
    // may still show, the latest first. The game leaves such an effect to run out by itself, whatever the model plays by
    // then. The few that never would stop with the clip here. Null for a system not read yet.
    template<class Place>
    void EachNotified(const FightPose::ClipPlay& play, float at, float clock, const Effects::System* system, Place&& place) {
        constexpr float AtLeast = 0.1f;
        const auto latest = FightPose::PlayReached(play, at, clock);
        if (!latest) return;
        const bool runsOut = !system || Effects::RunsOut(*system);
        const float begins = (std::max)(play.from, play.start);
        for (float started = *latest; started >= begins; started -= play.seconds) {
            const float activeFor = runsOut ? Effects::PlaysOut : play.lasts == FLT_MAX ? UntilItGoes : (std::max)(AtLeast, play.lasts - started);
            if (system && Effects::Over(*system, clock - started, activeFor)) return;
            place(started, activeFor);
            if (!system || !play.loops || play.seconds <= 0) return;
        }
    }

    // What a Generic1 or one of its kin tells (ATgPawn::FlashEventUpdate).
    std::uint8_t ToldBy(const FlashRecord& generic);

    // Calls play(index, event, activeFor) for each of a player's latest events that plays something of the list
    // (ChampionAssets::CuedEffect and its kin).
    template<class Cued, class Play>
    void EachCued(const std::vector<Cued>& list, const FightPose::Doings& doings, float clock, const Play& play) {
        if (list.empty()) return;
        const auto events = Window(doings.flash, clock - EffectsPlayOutWithin, clock);
        for (auto event = events.begin(); event != events.end(); ++event) {
            if (event->player != doings.slot) continue;
            for (std::size_t each = 0; each < list.size(); ++each) {
                const ChampionAssets::RingCue& cue = list[each].cue;
                const auto is = [&](const FlashRecord& record, std::uint8_t type) {
                    if (record.player != doings.slot || record.code != static_cast<std::uint8_t>(cue.code)) return false;
                    return cue.told ? record.slot == cue.slot && ToldBy(record) == type : record.slot == type;
                };
                if (!is(*event, cue.told.value_or(cue.slot))) continue;
                const auto end = cue.endsAt ? std::find_if(event, events.end(), [&](const FlashRecord& later) { return is(later, *cue.endsAt); }) : events.end();
                play(each, *event, !cue.endsAt ? Effects::PlaysOut : end != events.end() ? end->at - event->at : UntilItGoes);
            }
        }
    }

    // A cued effect's system with what its event tells it.
    Effects::SystemId CuedSystem(const ChampionAssets::RingCue& cue, Effects::SystemId system, const FlashRecord& event);

    Effects::Vec3 Facing(double yawDegrees, double pitchDegrees);
    // The way a body went over its last `reach` seconds and more: as far back as the body was there, so from where it came
    // back to life on. None while it stood still.
    std::shared_ptr<const Effects::Way> WayOf(const FightPose::Track& track, float clock, float reach);
    // The body that wears effects, for what they leave in the world behind it and what they spawn by the distance it went
    // (Placement::carriedBy): its way is worked out for the first effect that needs it, and again for one that needs more of it.
    struct Carrier {
        const FightPose::Track* track = nullptr;
        float clock = 0;
        // Where a socket of its mesh stood at a moment. Unset while no mesh of its own is drawn: what is on it then goes the
        // body's way.
        std::function<std::optional<Effects::Stand>(const ChampionAssets::MeshSocket& socket, float moment)> socketAt;
        std::shared_ptr<const Effects::Way> way; // Null while it stands still.
        float reaches = 0;                       // Seconds back that `way` was worked out for.
        // The way of a body that has no track, as a pet's.
        std::function<std::shared_ptr<const Effects::Way>(float reach)> wayOver;
        bool socketsHidden = false; // Nothing on its mesh's sockets is drawn.
    };

    // Socket is the one of the carrier's that `stand` is of, if it is one.
    bool AddEffects(std::span<const Effects::Placed> systems, const Effects::Stand& stand, float age, float activeFor, float told, std::uint32_t seed, Effects::Relation relation, std::vector<Effects::Placement>& out, Carrier* carrier = nullptr, const ChampionAssets::MeshSocket* socket = nullptr);
    // A deployable's effects over the area that the talent and cards its owner took give it.
    std::vector<Effects::Placed> OverItsArea(std::span<const Effects::Placed> systems, const ChampionAssets::PieceLook& look, const PlayerStreams& owner);
    constexpr int MostFireHeat = 3;
    // What burns where Tyra's fire spreads to, by its heat from 1 on (TgDeploy_Molotov.UpdateParticleParams).
    std::vector<Effects::Placed> FireOf(std::span<const Effects::Placed> spots, float radius, int heat);
    // Where a shot stopped on the map.
    struct MapHit {
        double at = 0; // By the clock that is showing.
        Position where;
        Effects::Vec3 normal;                       // The surface's.
        Effects::Vec3 way;                          // The shot's there, a unit vector.
        float distance = 0;                         // From the shooter's eyes.
        std::uint32_t seed = 0;                     // Its own.
        Effects::Role role = Effects::Role::Impact; // What it shows there: that, Detonated or TalentBurst.
        // Null for none, as what the shooter sees of it.
        std::shared_ptr<const Effects::ShotEffects> effects, ownEffects;
    };

    struct MapHits {
        std::vector<MapHit> hits;
        bool known = true; // Whether everything they depend on was read and worked out.
    };

    // The hits on the map of the shots a player fired between two moments. Only of shots that leave marks.
    MapHits MapHitsOf(const Snapshot& s, const Fight& fight, const std::map<int, FightPose::Track>& tracks, const Player& player, double from, double to);
    // A bomb that its owner set off where it lay (ChampionAssets::PieceLook::setOffBySlot).
    struct SetOffBomb {
        float at = 0;
        std::int32_t id = 0;
        std::uint8_t owner = NoStreamPlayer; // Stream slot.
        Position where;
        Effects::Vec3 normal;                                // Of the surface it was on.
        std::shared_ptr<const Effects::ShotEffects> effects; // Of the shot it came from.
    };

    struct SetOffBombs {
        std::vector<SetOffBomb> bombs;
        bool known = true; // Whether everything they depend on was read.
    };

    // Those set off from one moment until just before another, of the ones that the recording's lists hold.
    SetOffBombs BombsSetOff(const Snapshot& s, float from, float to);
    // The decals that shots left on the map. With `atOnce` all that this moment needs are worked out before it returns.
    void PlaceMarks(const Snapshot& s, const Fight& fight, double clock, int watching, int viewersTeam, bool atOnce, bool mayLoad, std::vector<Effects::Placement>& out);
    // The round shadow of a pawn on the floor at this height.
    void PlaceDropShadow(const Position& over, double floor, bool mayLoad, std::vector<Effects::Placement>& out);
    // The one under a body that is where its track has it at a moment.
    void PlaceDropShadow(const FightView::Actor& actor, const FightPose::Track& track, double moment, bool mayLoad, std::vector<Effects::Placement>& out);
    // What whoever caused an effect wears, whose skins can swap how it shows (UTgEffectForm::GetSkinOverrideForFX): the
    // bearer's own for one that names nobody known, as most come from themselves.
    ChampionAssets::Look CauserLook(const Snapshot& s, const Player& bearer, const EffectRecord& entry);
    // A little over the time between two reads of a player's statuses.
    inline constexpr float StatusesReadApart = 0.25f;
    // As their list was read. The timer is the one it was last given.
    std::vector<StatusSpan> StatusesAround(std::span<const ListIndexRecord> index, std::span<const EffectRecord> entries, float clock);
    // From when they came to when they went, as far as what caused them and how long they last tell it.
    StatusList StatusesOn(const Snapshot& s, const Player& player, const PlayerStreams& own, float clock);
    // From when to when the statuses around the clock show the player in a stream slot from behind, each so much later.
    void AddForcedThirdPerson(const Snapshot& s, int slot, const PlayerStreams& own, float clock, float later, bool mayLoad, std::vector<HeldOut>& spans);
    // Whether shots a device fired during a use of it, by what shows them (ShotsAt), show its rows of a role themselves
    // (AbilityEffect::ofShots).
    bool ShotsShow(const FightPose::Doings& doings, const ChampionAssets::Look& look, bool own, std::uint8_t equip, float start, float end, Effects::Role role);
    // The looks of what the player's ability and support shots put on them for no time (DeviceView::firedGroups), as
    // statuses from each shot.
    void AddFiredStatuses(const PlayerStreams& own, float clock, std::vector<StatusSpan>& spans);
    // The same of what opponents' hits put on them (ChampionAssets::ShotStyle::hitGroups).
    void AddHitStatuses(const Snapshot& s, const Player& player, float clock, std::vector<StatusSpan>& spans);
    // With each change of a player's statuses the game starts what those still there show on the body anew, wherever it has
    // run out (UTgSpecialFx::Activate).
    void PlaceStatus(const ChampionAssets::StatusLook::System& shown, StatusSpan span, std::span<const float> changes, const Effects::Stand& stand, const ChampionAssets::MeshSocket* socket, std::uint32_t seed, Effects::Relation relation, float clock, bool mayLoad, Carrier& carrier, std::vector<Effects::Placement>& out);
    class Outlines;
    // Its points and movers, which TakePieces goes by.
    void TakeMapState(const Snapshot& s, FightPicture& picture, int viewersTeam, bool mayLoad);
    // Bodies are everyone drawn as one, and what is posed besides them goes to `posed`.
    void TakePieces(const Snapshot& s, const Fight& fight, const std::map<int, FightPose::Track>& tracks, const std::map<int, FightWalker>& bodies, FightPicture& picture, int viewersTeam, Outlines& outlines, bool mayLoad, std::vector<FightView::Actor>& posed, std::vector<ChampionAssets::Look>& notLoaded);
    // What shows on one body, which may be one of the dead (DeadBodyOf): what their abilities, statuses and clips put there.
    // Of the picture it changes only what lies over that body and, on the watched player's, over their hands, so that several
    // threads can each do one.
    void PlaceWorn(const Snapshot& s, int id, const FightWalker& walker, const std::map<int, FightPose::Track>& tracks, const std::map<int, FightPose::Track>& dead, const std::map<int, FightWalker>& bodies, FightPicture& picture, int viewersTeam, bool mayLoad, std::vector<Effects::Placement>& out);
    // The glow of the watched player's heals that the camera came back into with their eyes, for whom it is a haze.
    void PlaceGlowRoundEyes(const Snapshot& s, const FightWalker& walker, const FightPose::Track& track, const FightPicture& picture, bool mayLoad, std::vector<Effects::Placement>& out);
    float RespawnIn(const Snapshot& s, const Player& player, double clock);
    SoundPlayer::Listener ListenerOf(const FightView::Camera& camera);
    SoundPlayer::Listener ListenerOf(const FightPicture& picture);
    SoundPlayer::Hearing EyesHearing(const Snapshot& s, const FightPicture& picture);
    void ReplayPage(const Snapshot& s);
    bool SkipClicked(bool& held);
    bool KillcamShows(const Snapshot& s);
    bool KillcamInPlaceOfWorld();
    float KillcamRecapFoot();
    void UnderInterface(const char* name, ImTextureID texture, float presence, bool coversWorld, const std::function<void(ImVec2)>& draw);
    void KillcamPanel(const Snapshot& s);
    bool PotgShows(const Snapshot& s);
    void StartPlayIntro(const Snapshot& s, const PlayRow& row, const Fight& fight);
    bool PlayIntroStep(const Snapshot& s, const Fight& fight);
    // From StartPlayIntro until the play itself starts, staged or not.
    bool PlayIntroRuns();
    bool PlayIntroShows();
    bool PlayIntroVoice(const Snapshot& s);
    bool TakeDirectedPicture(const Snapshot& s, const Fight& fight);
    void PlayIntroOver(const Snapshot& s, const ImRect& area, ImTextureID models, ImVec2 rendered);
    void StopAtPlayEnd();
    void PotgPanel(const Snapshot& s);

#ifdef _WIN32
    // A play shown as the play of the game is, for a clip of it: the intro with its card, the play with its camera moves and
    // the way up into the sky. Its pictures are taken for moments of the show, however fast the game runs meanwhile.
    class PlayShow {
    public:
        PlayShow(const Snapshot& s, const PlayOfTheGame::Play& play, const std::string& title);
        ~PlayShow();

        // Once a frame until it is true: the champion, their intro and the map are there, and the camera's moves are planned.
        // `reading` while some of what was asked for is still being read.
        bool Stage(const Snapshot& s, bool reading);
        // Only about right until it is staged.
        double Seconds() const;
        // The picture that many seconds in, and the moment the calls below are for.
        FightPicture Take(const Snapshot& s, double seconds, float aspect, BarFades& fades);
        // What goes over the picture, with the game's interface or only the intro's card.
        void Draw(const Snapshot& s, const FightPicture& picture, ImTextureID models, ImVec2 rendered, const ImRect& area, bool hud) const;
        // 0 to 1.
        float SoundLevel() const;
        SoundPlayer::Rendering::Opening Opening(const Snapshot& s) const;

    private:
        struct State;
        std::unique_ptr<State> state_;
    };
#endif

} // namespace MatchLedger::Ui::Detail
