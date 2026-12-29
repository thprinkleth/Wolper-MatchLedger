#pragma once

#include <array>
#include <cfloat>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include "Assets/MatchLedgerChampionAssets.h"
#include "Assets/MatchLedgerChampionLook.h"
#include "Model/MatchLedgerModel.h"

// How a player stands at a moment of a fight, chosen from their recorded points. A pose depends
// on nothing but the recording and the moment: nothing builds up from one picture to the next, so
// pausing draws nothing new, a seek is right at once and a moment looks the same every time.
namespace MatchLedger::FightPose {
    // What the game shows of somebody killed (TgPawn.PlayDyingEffects).
    enum class Death : std::uint8_t {
        Usual,     // They burst, fall over and lie there.
        Covered,   // By their killer's weapon skin (ChampionAssets::KillLook): they burst and are held in their pose once they
                   // are down, under the skin's effect until it hides them.
        Executed,  // Held in their pose from the kill on.
        Shattered, // Killed while frozen: gone at once, with the ice breaking.
        Eaten      // Gone at once.
    };

    // How a killed player's body comes down. The game takes all speed from it, so in the air it falls from rest.
    struct Fall {
        double killedAt = 0;
        Position from;   // Where they were killed.
        double drop = 0; // How far down it goes: 0 on the ground, infinite where no floor is under it.
        Position speed;  // What it keeps when no kill but the edge of the map ended them, with no floor under it.
        Death death = Death::Usual;
        int killer = 0;
        double hiddenAt = DBL_MAX; // From then on the body isn't drawn.
        double LandsAt() const;
        Position At(double time) const;
    };

    // One player's points in order, with how far they had moved along the floor by each.
    struct Track {
        std::span<const TrackRecord> points;
        std::span<const float> travelled;
        // What FightAim works their aim out from, beyond the points: their aim where the recording kept it, their shots,
        // their weapon's accuracy, how high their eyes are, whether they made the recording, and whether their aim in it is
        // exact: whoever made it has theirs so, and a match server everyone's.
        std::span<const AimRecord> aims;
        std::span<const ShotRecord> shots;
        std::span<const MeterRecord> meters;
        float eyeHeight = 0;
        bool own = false;
        bool exactAims = false;
        // A weapon of theirs whose shots say nothing of where they looked (ChampionAssets::DeviceView::swings), 0 for none.
        int swingingDevice = 0;
        // Alternate fire, Q, F and ultimate uses, which say where a teleport made a step.
        std::array<std::span<const AbilityRecord>, ChampionMoves::AbilitySlots> uses{};
        // The points less what the payload moved them (PayloadRides), empty where it never did, and what holds them.
        std::span<const TrackRecord> ownSteps;
        std::shared_ptr<const void> stepsHeld;
        // Everyone's kills and who this is in them, for where a life went after its last point.
        std::span<const KillEvent> kills;
        int player = 0;
        // Where the body of who lies dead went from the kill on, which the points go no further than. Unset for the living.
        std::optional<Fall> fall;

        // What the animation trees see of how they move.
        std::span<const TrackRecord> Steps() const {
            return ownSteps.empty() ? points : ownSteps;
        }
    };

    // Whether a player is stunned, feared, pulled or held in stasis at a point.
    bool Helpless(const TrackRecord& point);

    // When a posture really changed, and the point that shows it first.
    struct PostureChange {
        float shown = -FLT_MAX;
        float at = 0;
    };

    // The latest ones into and out of being helpless, the newest first.
    using HelplessChanges = std::array<PostureChange, 4>;

    // What a player did with their abilities and emotes. Empty in recordings from before the ability
    // streams, where the abilities' flags on the points stand in.
    struct Doings {
        // Alternate fire, Q, F and ultimate, as ChampionMoves::AbilityChains.
        std::array<std::span<const AbilityRecord>, ChampionMoves::AbilitySlots> abilities;
        // The same as recorded, where those are at the moments the player's own game had them (OwnDoings).
        std::array<std::span<const AbilityRecord>, ChampionMoves::AbilitySlots> recorded;
        // The player's own flash-ring events (Streams::OwnFlash): every reader leaves out other players' ones, which, where
        // the ring isn't kept apart by player, are here too.
        std::span<const FlashRecord> flash;
        // When the whole ring's last event is, of any player's, -FLT_MAX where it has none.
        float ringEnd = -FLT_MAX;
        std::span<const ShotRecord> shots; // The player's own, for the fire mode they shoot in.
        std::span<const EmotesRecord> emotes;
        std::span<const PlayerStateRecord> states; // For the mount state, which says when a mount is being summoned.
        std::span<const IdleMoveRecord> idleMoves; // The breaks of their idle. Empty where the recording doesn't have them.
        // Everyone's deployables lists, for the drones Vivian's ultimate puts out.
        std::span<const ListIndexRecord> deployableIndex;
        std::span<const DeployableRecord> deployables;
        // The player's whole track, whose points say when their pawn's ability devices were active.
        std::span<const TrackRecord> points;
        std::uint8_t slot = NoStreamPlayer;
        // By equip slot, the devices that switch the first-person tree's toggles on at their start and back at their stop,
        // over toggleSeconds each way, as Lex's slide does (ChampionAssets::DeviceView::WhileFiring). Only what the hands need.
        std::uint64_t togglingEquips = 0;
        float toggleSeconds = 0;
        // Seconds the player's own game gives a reload over the server's time for it, the recording's. Only what the hands need.
        float reloadLonger = 0;
        // How much later than in the recording, at most, a use that runs out ends in the player's own game, which gives it its
        // whole time: the server's word of it is from its last tick within that time. Only what the hands need.
        float stopsLater = 0;
        // Whether these are the player's own game's, which plays a device as it is used and not as the server's word of it
        // comes in. Only what the hands need.
        bool ownGame = false;
        // How long after the player's game did something the recording has the server's word of it.
        float lead = 0;
        // When the camera last came back into the player's eyes, which raises the weapon anew, FLT_MAX for not lately. Only
        // what the hands need.
        float drawn = FLT_MAX;
        bool newlyMade = false; // The weapon then is a new one, as after a mount or a death.
        // Since when the camera had been out by then. Only what the hands need.
        float hidden = FLT_MAX;
        // Only what the hands and the view through the player's eyes need.
        HelplessChanges helplessChanges{};
        // When that camera set off for the eyes, which holds every device back for a moment. FLT_MAX for not lately and
        // from a death. Only what the ability squares need.
        float cameraBack = FLT_MAX;
        // When they were killed, which ends every use of an ability. FLT_MAX for the living.
        float killedAt = FLT_MAX;
    };

    // One use of an ability: from its start until it was over, FLT_MAX while it goes on past what is recorded.
    struct Use {
        float start = 0, end = 0;
    };

    // The newest use that started at or before the clock, whether or not it is still going on.
    std::optional<Use> LatestUse(std::span<const AbilityRecord> stream, float clock);
    // A use's first fire by the clock, FLT_MAX before it: Drogoz's Dragon Slam takes off 2 s before it fires.
    float FirstFireOf(std::span<const AbilityRecord> stream, const Use& use, float clock);
    // The same for one of the player's abilities (as ChampionMoves::AbilityChains), over where their pawn's own state says
    // the device went quiet though no record does: Imani's ultimate and Bomb King's Poppy Bomb flash no Stop, and their
    // streams run on to the next respawn.
    std::optional<Use> LatestUse(const Doings& doings, std::size_t ability, float clock);
    // Whether the player holds the second of their two weapons, as Imani in her fire stance: told by the shots nearest to the
    // clock and the swaps between (the ability with a second stance). None for a champion without such an ability.
    std::optional<bool> InSecondStance(const ChampionMoves::AbilityChains& chains, const Doings& doings, float clock);
    // A stretch of a player's points that are of a pawn they possess in place of their champion's own body, as Imani her
    // dragon: where its points are in the track, when the first point after it comes, and their own body's last point
    // before it, null where the track doesn't hold one.
    struct Possession {
        std::size_t first = 0, last = 0;
        float until = FLT_MAX;
        const TrackRecord* body = nullptr;
    };

    // Whether a point may be of such a pawn, before anything is read to tell.
    bool MayBePossessed(const TrackRecord& point);
    // The stretch going on at a moment, for a champion whose ultimate makes such a pawn (Model::possessedBot). Its points
    // say so themselves in recordings since 2026-11-27 (TrackAvatar). In older ones a stretch of flying without the
    // movement ability counts, when it starts within a second of the ultimate going quiet on their own body.
    std::optional<Possession> PossessionAt(std::span<const TrackRecord> points, double time);
    // A support device's latest use by a moment, from its equip slot's ring events: from its Start, or a fire with none
    // before it, until it stops or is interrupted. A held device starts again before each fire (Imani's flame cannon)
    // and Makoa's smash builds up anew, so the use's latest Start by the moment and the first fire after it are kept,
    // with its first and latest fire by the moment and that fire's mode, and the latest of each of four guns that fire in
    // turn. The use's last fire of all is kept too once its end is recorded.
    struct SupportUse {
        float start = 0, end = FLT_MAX, latestStart = 0, fired = FLT_MAX, firstFire = FLT_MAX, lastFire = -1;
        float finalFire = FLT_MAX;
        std::uint8_t mode = 0;
        std::array<float, 4> gunFired = {-1, -1, -1, -1};
        std::size_t fires = 0;
    };

    std::optional<SupportUse> SupportUseOf(const Doings& doings, std::uint8_t equip, float clock);
    // TgDevice_Emote's equip slot (EQP_EMOTE).
    inline constexpr std::uint8_t EmoteSlot = 7;
    // A dance and its emote item, 0 when the recording doesn't say which.
    struct Dance {
        float start = 0;
        int emote = 0;
    };

    // A dance going on at the clock: the emote device fires from its start until it stops.
    std::optional<Dance> EmoteAt(const Doings& doings, float clock);
    // A reload that the use of another device cut short, as most do in the game, and the next shot or reload after it.
    struct ReloadCut {
        float at = 0;
        float next = 0;
        int found = 0; // The rounds the next one found.
    };
    // Tells one by the next finding less than a full magazine (clip). None for a reload that went through.
    std::optional<ReloadCut> CutOf(const Doings& doings, const FlashRecord& reload, int clip);
    // The rounds in the held weapon at a moment, as its scripts are told them: each shot's start says how many it found
    // (TgDeviceForm.StartFire's nAmmoRemaining, the top byte of its ring event), a reload fills the weapon and a respawn
    // hands it over full. Clip is a full magazine, 0 where it isn't known. Without its fire modes' ammo a shot takes one
    // round and a reload fills the weapon only once it is over. None where nothing says.
    std::optional<int> AmmoAt(const Doings& doings, double time, int clip, std::span<const ChampionAssets::DeviceView::ModeAmmo> modes = {});
    // How far a charge being held at a moment has got, as a share of a full one (fullCharge seconds, as
    // ChampionMoves::TreePlays::chargeSeconds): from the device's newest ToggleOn until it is let go or interrupted. None
    // while the device holds no charge.
    std::optional<float> ChargingAt(const Doings& doings, std::uint8_t equip, float fullCharge, double time);
    // How far a weapon had been charged as it was last let go by a shot: that shot's own hold, or an earlier one's for a free
    // shot, whose projectile keeps what the game was told last (TgRepInfo_Player.SetSimProjRemoteProximity). None where
    // nothing says.
    std::optional<float> LastCharge(const Doings& doings, std::uint8_t equip, float fullCharge, float shot);
    // What AmmoAt takes of the held weapon.
    struct Magazine {
        int clip = 0;
        std::shared_ptr<const ChampionAssets::DeviceView> weapon;
    };
    // What a champion's own scripts set on the materials of their meshes at a moment, by the champion's name: the first-person
    // meshes' through their own eyes, else the third-person ones'. MagazineOf is asked only where needed.
    ChampionLook::MeshSettings ScriptedSettings(std::string_view champion, const Doings& doings, double time, bool firstPerson, const std::function<Magazine()>& magazineOf);
    // Adds the colours of the stance a champion with two is in to their meshes, either of which may be null: Imani's arms
    // and body glow orange in her fire stance (TgDeviceForm_ImaniSwap.SetMaterialState).
    void AddStanceSettings(const ChampionMoves::AbilityChains& chains, const Doings& doings, double time, const ChampionModel::Body* body, const ChampionModel::Body* weapon, ChampionLook::MeshSettings& settings);
    // Adds what the clips of a pose set, over what is there, for the mesh they play on and the one that goes along with it, and
    // for a material laid over the first.
    void AddClipSettings(std::span<const ChampionAssets::ClipSetting> keyed, const ChampionModel::Pose& pose, std::vector<ChampionLook::Setting>& own, std::vector<ChampionLook::Setting>& other, std::vector<ChampionLook::Setting>* laidOver = nullptr);

    struct Stand {
        ChampionModel::Pose pose; // No layers draws a capsule.
        float yaw = 0;            // Where the model faces, in degrees.
        bool danced = false;      // The pose is of the emote's clips, not the model's.
        bool inUltimateForm = false;
    };

    // yaw and pitch are where the player looks at this moment. The id keeps a crowd out of step. An emote is the
    // clips of the dance going on, when they are read: without them the champion stands as usual. The lead is as for
    // ChooseHands. Someone killed falls as in any other fall, then plays the clip of their death, which stays at its end.
    // Who has none, as Sha Lin and Yagorath, goes on standing.
    Stand Choose(const ChampionAssets::Model& model, const Track& track, const Doings& doings, int player, double time, float yaw, float pitch, const ChampionAssets::Emote* emote = nullptr, double lead = 0);
    // What a polymorphed player's body is swapped for: the assembly the game's pawn names for the polymorph a point is in
    // (TgPawn's TG_PAWN_POLYMORPH_CHICKEN_MESH_ID and TG_PAWN_POLYMORPH_RIDER_MESH_ID), and when the stretch began. None
    // while they are themselves.
    struct Polymorph {
        int assembly = 0;
        float began = 0;
    };

    std::optional<Polymorph> PolymorphAt(const Track& track, double time);

    // A polymorph beginning or ending, as EPolymorphType: 0 for themselves. A kill ends one too.
    struct PolymorphChange {
        float at = 0;
        std::uint32_t from = 0, to = 0;
    };

    // The last one within so many seconds before a moment.
    std::optional<PolymorphChange> LastPolymorphChange(const Track& track, double time, double within);
    // A polymorphed player as that assembly's model (ChampionAssets::AssemblyLook): it stands, runs and jumps on its own
    // clips where the player goes, after the clip its tree plays once as it appears.
    Stand ChoosePolymorphed(const ChampionAssets::Model& shape, const Track& track, int player, double time, float yaw);
    // A possessed pawn `since` seconds after it arrived: as Choose, under the introduction its tree holds and then plays.
    Stand ChooseArrived(const ChampionAssets::Model& model, const Track& track, const Doings& doings, int player, double time, float since, float yaw, float pitch, double lead = 0);
    // A champion `since` seconds into a use of an ability that holds them where they stand: the chain's start once, then
    // its hold, as Imani's body through her ultimate.
    ChampionModel::Pose HeldIn(const ChampionAssets::Model& model, std::size_t ability, float since);
    // A player on their mount: how the rider and the mount stand, in step, and which way both face in degrees, which is where
    // they go or looked last while they did, not where the player looks.
    struct Riding {
        ChampionModel::Pose rider; // Of the mount's riderClips.
        ChampionModel::Pose mount;
        float yaw = 0;
    };

    // Nothing while the player is on foot, as the recorded posture says.
    std::optional<Riding> Ride(const ChampionAssets::Mount& mount, const Track& track, double time);
    // Someone on their way into the saddle or out of it, which their tree's posture node blends over.
    struct SaddleChange {
        double before = 0; // The last moment they were as they no longer are.
        float share = 0;   // How far they have come to how they are now.
    };

    std::optional<SaddleChange> SaddleChangeAt(const ChampionAssets::Mount& mount, const Track& track, double time);
    // Has a pose take over from another, which turns to where this one faces at once.
    void TakeOver(ChampionModel::Pose& pose, ChampionModel::PoseLeft left);
    // The start of the stretch on a mount going on at the moment, as recorded.
    std::optional<float> MountedSince(const Track& track, double time);

    // What a player's own hands do at a moment, seen through their eyes. No layers when the game
    // shows none, as on a mount. The recording has their doings `lead` seconds later than their game showed them
    // (Ui::ActionsLead), but how they moved, looked, jumped and landed as it was.
    ChampionModel::Pose ChooseHands(const ChampionAssets::Hands& hands, const Track& track, const Doings& doings, double time, double lead = 0);
    // Throws the arms and what they hold about as a hit does that came `since` seconds before. What the game draws at random
    // for it comes from the seed.
    void AddHitReaction(ChampionModel::Pose& pose, std::span<const ChampionMoves::HitReaction> reactions, ChampionMoves::HitFrom from, float damage, float since, std::uint32_t seed);
    // The deployables of the drones a player's latest ultimate put out that their first-person model shows instead, as
    // TgPawn_Churchill.DroneSpawned hides them from their own view. None when the hands have no drones.
    std::vector<std::int32_t> OwnDrones(const ChampionAssets::Hands& hands, const Doings& doings, float clock);
    // A play of one of the hands' clips from its start at a rate, over by `ends` where something took its slot. A loop starts
    // over every `seconds`. What it starts keeps going until `lasts`, when the use, reload or burst it belongs to is over,
    // FLT_MAX while that goes on past the recording: Androxus's ultimate keeps the dragon its first clip starts.
    struct ClipPlay {
        int clip = -1;
        float start = 0, rate = 1, ends = 0, seconds = 0;
        bool loops = false;
        float lasts = 0;
        // It starts nothing before this moment, for a loop that goes on where it was as it comes back into its tree.
        float from = -FLT_MAX;
    };

    // The hands' plays a moment may still show the doings of: the weapon's recent shots, its latest reload, the latest use of
    // each ability and of each of the champion's own slots, and the support device's recent plays. Behind a scope too, where
    // the game plays them on its hidden model all the same.
    std::vector<ClipPlay> HandPlays(const ChampionAssets::Hands& hands, const Track& track, const Doings& doings, double time);
    // And for a ridden mount, as Ride plays them: its idle, its forward run and its jumps, a loop once for each stretch of
    // the ride it was in the tree for.
    std::vector<ClipPlay> MountPlays(const ChampionAssets::Mount& mount, const Track& track, double time);
    // When a play reaches a moment `at` seconds into its clip, at or before the clock and before the play is over, the
    // latest pass for a loop. None when it doesn't.
    std::optional<float> PlayReached(const ClipPlay& play, float at, float clock);
    // A clip of a third-person pose, how far into it, and whether it sends off what is set along it: when the pose shows it
    // by more than the game's AnimNodeSequence.NotifyWeightThreshold, and of a direction node's clips only the one shown
    // most, as UTgAnimNodeBlendAnimsByDirection plays them all under that one's name.
    struct ClipShown {
        int clip = -1;
        float time = 0;
        bool sends = false;
    };

    // Each clip of a pose once. The moves are null for a dance's clips.
    std::vector<ClipShown> ClipsShown(const ChampionModel::Pose& pose, const ChampionMoves::Moves* moves);
    // How long before the later of two looks at a body, `seconds` apart, a clip sent off what is set at the moment `at` of
    // its own. None when it didn't between the two. A clip that the earlier look lacks, or had further on, started between.
    std::optional<float> PlayedPast(std::span<const ClipShown> before, const ClipShown& now, float length, float at, float seconds);
    // How the camera animations the hands' clips start (ChampionAssets::CameraKick) turn the view at a moment, as the game
    // turns its own player's alone: Kinessa's scoped shot, Lian's reload. The aim stays where it was. `plays` are its
    // HandPlays.
    RecoilTurn KickAt(const ChampionAssets::Hands& hands, std::span<const ClipPlay> plays, double time);
    // What the camera animation of a posture the player is in or just left (ChampionAssets::PostureCamera) does to their own
    // view: a stun tips it down and lowers the eye. Degrees, and units ahead, right and up in the view's frame.
    struct PostureView {
        float pitch = 0, yaw = 0;
        std::array<float, 3> move{};
    };

    PostureView PostureViewAt(const ChampionAssets::Hands& hands, const Track& track, const Doings& doings, double time);
    // What camera shakes playing at once add to the view, in degrees (CameraModifier_CameraShake sums them), and how far
    // they move the bottom of the HUD, in pixels of a stage 1920 wide.
    struct ViewShake {
        float pitch = 0, yaw = 0, roll = 0, fieldOfView = 0;
        float hudRight = 0, hudDown = 0;
    };

    // Adds a shake `since` seconds after it started, at this scale. Its random starting phases come from the seed.
    void AddShake(const ChampionAssets::CameraShake& shake, float since, float scale, std::uint32_t seed, ViewShake& out);
    // How much of a radial shake an eye this far from where it starts feels (Camera.CalcRadialShakeScale); all of any other.
    float RadialShare(const ChampionAssets::CameraShake& shake, float distance);
    // Adds the shakes still playing at a moment of leaving the ground, which only one's own eyes feel, and of landing, each
    // as strong as the fall was fast (TgPawn's landing: the vertical speed's share of 2000 units a second, from a tenth up).
    void AddFalls(const ChampionAssets::CameraShakes& shakes, const Track& track, const Doings& doings, double time, bool ownEyes, ViewShake& out);
    // How far the view leans toward the side its player strafes to, in degrees, right positive. The game plays the camera
    // animations PC_Gen.cameras.StrafeRight and StrafeLeft while the key is down (TgControlModule_ThirdPerson.PlayerMove);
    // the recording has no keys, so here the way the player goes says it.
    float StrafeTilt(const Track& track, double time);
    // The last point at or before a moment, or nullptr.
    const TrackRecord* PointAt(const Track& track, double time);
    // When they last had ground under them up to a moment: that moment itself unless they jump, fall, fly, climb or dash.
    double LastOnGround(const Track& track, double time);
} // namespace MatchLedger::FightPose
