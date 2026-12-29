#pragma once

#include <array>
#include <cfloat>
#include <compare>
#include <concepts>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>
#include "Assets/MatchLedgerChampionLook.h"
#include "Assets/MatchLedgerChampionModel.h"
#include "Assets/MatchLedgerChampionMoves.h"
#include "FightView/MatchLedgerEffects.h"
#include "Assets/MatchLedgerGameFiles.h"
#include "FightView/MatchLedgerMapScene.h"
#include "Hud/MatchLedgerMovieArt.h"
#include "Model/MatchLedgerPellets.h"
#include "FightView/MatchLedgerShotFlight.h"
#include "Product/MatchLedgerQuality.h"

// Champion models and how their shots look for the fight view, read from the player's own game
// files on the same background thread as the map. Nothing goes through the disk. All
// functions are safe on any thread and never wait for the game's files, so they can be called
// while the menu builds.
namespace MatchLedger::ChampionAssets {
    // What a player wears, from Player::profile, skin, weaponSkin and champion. A profile of 0, as
    // in older saves, means the champion's default look, found by name.
    struct Look {
        int profile = 0, skin = 0, weaponSkin = 0;
        std::string champion;
        // As champion select and the play of the game's stage show them: the lobby meshes the skin's body and weapon have
        // in their place (each assembly's PREVIEW_ASM_ID), posed by the lobby assembly's tree and clips.
        bool lobby = false;
        bool inPieces = false; // In the body the game gives them as they die (Model::fallsToPieces).
        auto operator<=>(const Look&) const = default;
    };

    // Not a champion but a deployable's skinned assembly (a DATA_SET_ASSEMBLY_MESHES row), read and posed as one: its mesh,
    // its anim set's clips and its scale. Mal'Damba's serpent. With the skins of whoever it is made by, the assembly
    // those swap it for (DATA_SET_SKIN_MESH_XREF), as the chicken Pip's skins turn people into.
    Look AssemblyLook(int assembly, int skin = 0, int weaponSkin = 0);

    // A material the game lays over a whole model in place of its own (TgSpecialFx.ApplyMICFxToOwningPawn, TgMaterialStack):
    // a special effect's DATA_SET_SPECIAL_FX_MATERIALS row, or a deployable assembly's material group. The version each
    // viewer sees, by object path, lowercase; empty for none.
    struct OverlayMaterials {
        std::string everyone, owner, friendly, enemy;
        bool Any() const {
            return !everyone.empty() || !owner.empty() || !friendly.empty() || !enemy.empty();
        }

        const std::string& For(Effects::Relation relation) const {
            const std::string& own = relation == Effects::Relation::Owner ? owner : relation == Effects::Relation::Friendly ? friendly : enemy;
            return own.empty() ? everyone : own;
        }

        bool operator==(const OverlayMaterials&) const = default;
    };

    // One of them as the view draws it: the game's compiled shader for a skinned mesh where it has one, and the colour the
    // view's own shader glows in where it hasn't (Mal'Damba's default Slither has none in any package).
    struct OverlayLook {
        std::shared_ptr<const ChampionLook::Look> look; // One material, which has a pixel shader when the game's is drawn.
        std::array<float, 3> glow{1, 1, 1};             // Linear light.
        bool known = false;                             // Read, whether or not either can be drawn.
    };

    // On the tool's thread. Asking again does nothing.
    void RequestOverlay(const std::string& material);
    OverlayLook ReadOverlay(const std::string& material);
    // A socket of a mesh, as the game hangs effects on it: the joint it rides, and its place, facing (X) and up (Z) along
    // that joint's own axes, in engine units. A local-space emitter lays its axes along the socket's, as Io's heal wisps
    // run along her bow's limbs on its Z.
    struct MeshSocket {
        std::string joint;
        std::array<float, 3> offset{}, facing{1, 0, 0}, up{0, 0, 1};
    };

    // By the game's name for each, lowercase.
    using MeshSockets = std::map<std::string, MeshSocket>;
    // A particle system the game keeps on a mesh socket, by the socket's lowercase name.
    struct SocketEffect {
        Effects::Placed placed;
        std::string socket;
    };

    // One a clip starts partway through (TgAnimNotify_PlayParticleEffect), as the smoke of Lian's and Omen's reloads, the
    // skin's own where the notify names one for the player's skin.
    struct ClipEffect {
        int clip = -1;
        float at = 0; // Seconds into the clip, at the clip's own rate.
        SocketEffect effect;
        // The notify's bAttach. Without it the game spawns the effect where the socket stood as the notify went off, and it
        // stays there: a mount's footprints, footstep dust, some muzzle flashes and emotes.
        bool attached = false;
    };

    // A material's parameter a clip keys while it plays (TgAnimMetaData_MICScalarParameter), as the flames of Drogoz's wings
    // in his flight and the glow of a rifle's shot.
    struct ClipSetting {
        int clip = -1;
        std::string_view name;                     // From ChampionLook::SettingName.
        std::vector<std::pair<float, float>> keys; // Seconds into the clip, in order, and the value, which holds after the last.
        // The sections it is for, bits by their place in Body::sections: of the mesh the clip plays on, which is the held one in
        // first person, and of the other.
        std::uint32_t own = 0, other = 0;
        // It is for a slot of the mesh, so also for a material the game puts there in place of the mesh's own (OverlayMaterials).
        bool laidOver = false;
        // The material the sections wear in place of their own meanwhile, by object path, lowercase, empty for none, and the
        // images of their own it takes over (TgAnimMetaData_MICScalarParameterExtended's MaterialToReplace and
        // TexturesToHarvest), as Io's fox fades out.
        std::string instead;
        std::vector<std::string> takesOver;
    };

    template<typename Archive, typename Self>
        requires std::same_as<std::remove_const_t<Self>, ClipSetting>
    void BlobFields(Archive& archive, Self& setting) {
        std::string name(setting.name);
        archive(setting.clip, name, setting.keys, setting.own, setting.other, setting.laidOver, setting.instead, setting.takesOver);
        if constexpr (!std::is_const_v<Self>) setting.name = ChampionLook::SettingName(name);
    }

    // When the game shows an effect row of what a player holds: always (display group AlwaysOn), while their ultimate is
    // charged (UltimateReady) or while it is in use (UltimateActive), as the glow on Androxus's revolver.
    enum class HeldWhen : std::uint8_t {
        Always,
        UltimateReady,
        UltimateActive,
        AmmoAbove,        // While the weapon holds more than HeldEffect::ammoShare of its ammo.
        UltimateNotReady, // Whenever UltimateReady's row doesn't show, as Furia's 1P ambient (TgWeaponMeshActor_FuriaInhand).
        // From the weapon's toggle going on (ring code 0x56) until it goes off, stops or is interrupted: TransitionInFull, as
        // Seris's and Torvald's forms turn it on in PlayToggleTransitionAnimations.
        WeaponToggled,
        // From the alternate fire's start until its cooldown starts as the shot it loaded flies, or it is interrupted: Sha Lin's
        // bow glows with Crippling Arrow loaded (TgPawn_Longbow.r_bImpalerArrowIsActive).
        AlternateLoaded,
    };

    struct HeldEffect {
        SocketEffect effect;
        HeldWhen when = HeldWhen::Always;
        float ammoShare = 0;
    };

    // How much lower than its collision cylinder the game hangs a pawn's mesh, in engine units, so that a cylinder held just
    // over the floor has its feet on it (ATgPawn::SetCollisionFromMeshAssembly).
    inline constexpr float MeshBelowCylinder = 3;

    struct Model {
        // Everything visible, head included: one skinned mesh at the second level of detail, with
        // its images at up to 256 pixels. Players in the same body share it.
        std::shared_ptr<const ChampionModel::Body> body;
        // What they hold, made and shared the same way and posed by the same clips. Null when it
        // is part of the body, as Rei's and Yagorath's, or can't be read.
        std::shared_ptr<const ChampionModel::Body> weapon;
        // Every third-person clip, for this body and weapon and no other.
        std::shared_ptr<const ChampionModel::Clips> clips;
        // The sockets of what they hold, where its shots and muzzle flashes start, or of the champion's skeleton when
        // the weapon is part of the body. Their joints are kept in the clips.
        MeshSockets sockets;
        ChampionMoves::Moves moves;
        // What the third-person clips start on those sockets and set on the materials, read with the tree.
        std::vector<ClipEffect> clipEffects;
        std::vector<ClipSetting> clipSettings;
        // The place in the world its tree turns the whole mesh towards wherever it stands, as Mal'Damba's serpent.
        std::optional<std::array<float, 3>> faces;
        // A lobby look's champion-select intro (its tree's "matchlobbyintro") and the clip it then rests in, -1 for none.
        int lobbyIntro = -1, lobbyRest = -1;
        // What champion select shows on a lobby look: its preview assemblies' AlwaysOn rows, as Zhin's burning blade, and
        // through its intro the rows of the groups the intro's clips turn on, as Vivian's drones.
        std::vector<SocketEffect> lobbyEffects, lobbyIntroEffects;
        float scale = 1;      // The game scales the skeleton, which the files leave out.
        float halfHeight = 0; // Half the pawn's collision cylinder, whose middle a recorded position is, in engine units.
        float radius = 0;     // Of that cylinder.
        // Engine units from a recorded position down to the feet.
        [[nodiscard]] float Feet() const {
            constexpr float TypicalHalfHeight = 68;
            return (halfHeight > 0 ? halfHeight : TypicalHalfHeight) + MeshBelowCylinder;
        }

        // Engine units the mesh sits ahead of the pawn's place, along its facing (the skeleton assembly's TRANSLATION_X,
        // as a deployable's mesh is placed from its actor): Imani's dragon 300.
        float ahead = 0;
        // The bot the ultimate's fire mode makes for its owner to possess in place of their own body (the mode's BOT_ID,
        // of a pawn class with a Possessed below), as Imani her dragon. 0 for none.
        int possessedBot = 0;
        bool fallsToPieces = false; // Dies in another body, Look::inPieces, as Terminus with most skins.
        // A pawn its owner possesses, from its class's defaults (TgPawn_ImaniAvatar): the view across the game's camera
        // holds while it follows the pawn (m_fLockedFOV), and how far down and up that camera swings about its pivot with
        // the view (m_fMinCameraRotationPitch, m_fMaxCameraRotationPitch).
        struct Possessed {
            float fieldOfView = 0, lowestPitch = 0, highestPitch = 0;
        };

        std::optional<Possessed> possessed;
        struct UltimateForm {
            std::shared_ptr<const ChampionModel::Body> body;
            std::shared_ptr<const ChampionModel::Clips> clips;
            int intro = -1, loop = -1;
            std::vector<ChampionMoves::ScaleKeys> scales;
        };

        std::optional<UltimateForm> ultimateForm;
        // What the champion rides through their ultimate on a socket of their own, until it is fired: Betty's rocket.
        std::shared_ptr<const struct PieceMesh> ultimateRide;
        std::string ultimateRideSocket;
        // What each bomb a bomb bag of theirs throws shows as it flies, and as it goes off: Betty's.
        std::vector<Effects::Placed> bagBombFlight, bagBombBlast;
    };

    enum class Status {
        Loading, // Waiting its turn, being read, or not asked for yet.
        Failed,  // Draw a capsule. Asking again doesn't retry until Release.
        Ready
    };

    struct Loaded {
        Status status = Status::Loading;
        std::shared_ptr<const Model> model; // Set when ready.
        std::string error;                  // Set when failed.
    };

    // Starts loading each look not yet asked for, after any map. Looks that resolve to the same
    // files share them.
    void Request(std::span<const Look> looks);
    Loaded Read(const Look& look);
    // The looks asked for through Request since the last Release, and how many of them are no longer loading.
    struct Counts {
        std::size_t asked = 0, done = 0;
    };

    Counts Count();

    // A camera animation a first-person clip starts partway through (TgAnimNotify_ViewShake), which the game plays on its own
    // player's view alone, as the lift of Kinessa's view after a scoped shot: the turn it gives, pitch and yaw in degrees,
    // KickSamplesPerSecond times a second of its own time.
    constexpr float KickSamplesPerSecond = 60;
    struct CameraKick {
        int clip = -1;
        float at = 0; // Seconds into the clip, at the clip's own rate.
        float rate = 1, scale = 1;
        float blendIn = 0, blendOut = 0;
        std::vector<std::array<float, 2>> turns;
    };

    // A camera animation the first-person tree's posture node plays on its player's view while a posture holds, as a
    // stun lowers it (TgAnimBlendByPosture's m_CameraAnim): the turn, and the eye's move ahead, right and up in the view's
    // frame, both KickSamplesPerSecond times a second. Blended in as the posture begins and out once it ends.
    struct PostureCamera {
        int posture = -1;
        float blendIn = 0;
        float blendOut = 0;
        std::vector<std::array<float, 2>> turns;
        std::vector<std::array<float, 3>> moves;
    };

    // What a player sees of themselves in first person, in space where the eye looks along +X with
    // +Y up and +Z right, at their fullest detail with images at up to 512 pixels.
    struct Hands {
        // The arms, or everything for a champion with no weapon apart from them, as Rei.
        std::shared_ptr<const ChampionModel::Body> arms;
        std::shared_ptr<const ChampionModel::Body> weapon; // Null for such a champion.
        std::shared_ptr<const ChampionModel::Clips> clips;
        ChampionMoves::HandMoves moves;
        float fieldOfView = 65; // Degrees across the view: these draw through a lens of their own, as the game's do.
        // The lens while the second weapon is held (FightPose::InSecondStance), where that in-hand device at EQP_SUPPORT02
        // sets its own: Imani's flames (TgDevice_ImaniLMB2, 90) beside her frost (73). 0 for none.
        float swappedFieldOfView = 0;
        // The held model's sockets, where the game starts this player's own tracers and muzzle flashes in first person.
        // Their joints are kept in the clips.
        MeshSockets sockets;
        std::vector<CameraKick> kicks;
        std::vector<PostureCamera> postureCameras;
        std::vector<ClipEffect> clipEffects;
        std::vector<ClipSetting> clipSettings;
        // The held model's own effect rows, as the glow on Evie's staff, with the skin's swaps.
        std::vector<HeldEffect> held;
        // The ability whose use shows the held model's on-demand sections (ChampionModel::ShownOnDemand), -1 for none:
        // Androxus's ultimate.
        int onDemandAbility = -1;
    };

    struct LoadedHands {
        Status status = Status::Loading;
        std::shared_ptr<const Hands> hands; // Set when ready.
        std::string error;                  // Set when failed.
    };

    // Ahead of anything waiting by default, as when someone is looking through these eyes.
    void RequestHands(const Look& look, GameFiles::Priority priority = GameFiles::Priority::Urgent);
    LoadedHands ReadHands(const Look& look);

    enum class ShotKind {
        Unknown, // Not asked for yet, or still being read.
        None,    // An ability's blow, or a mode that can't be read: it draws only its weapon's loop while it fires.
        Line,    // Instant, so it is at its end at once.
        Flying
    };

    // Where on the held model a mode's shot starts, as mesh sockets by lowercase name: its tracer's (the weapon's tracer
    // effect row), its muzzle flash's (its fire effect row) and its firing loop's. Empty where the weapon has no such row.
    struct ShotSockets {
        std::string tracer, muzzle, loop;
    };

    // The muzzle of every weapon as the game's scripts ask for it (TgWeaponMeshActor.GetFiringSocketTransform).
    inline const std::string FiringSocket = "wso_emit_01";

    // A further row of a group the game turns on whole, on another socket of the held model than the role's own: Raum's second
    // barrel, Grohk's range ring around his beam. Only muzzle and loop rows.
    struct SocketRow {
        Effects::Role role = Effects::Role::Muzzle;
        std::vector<Effects::Placed> systems;
        std::string socket;
    };

    struct ShotStyle {
        ShotKind kind = ShotKind::Unknown;
        // When flying: how, from the projectile's class defaults and the mode's table row, and which
        // projectile row it is, for its model. 0 when the mode names none. An instant shot's has its range and the
        // mode's speed, which a latch's end travels at.
        ShotFlight::Ballistics ballistics;
        int projectile = 0;
        int projectileAssembly = 0; // The model the shooter's skin swaps the row's for, 0 for the row's own.
        // A TgProj_FreeGrenade, whose hit on a player just after a bounce shows the wall effect instead.
        bool grenade = false;
        bool grumpyBomb = false;       // A TgProj_GrumpyBomb, never tilted, that flashes from its landing on.
        bool outlined = false;         // Its projectile has an outline: a TgProj_GrumpyBomb or a TgProj_Seedling.
        float bounceEffectSpeed = 200; // How fast it leaves a bounce for that to show (m_fSpeedToActivateBounceFX).
        float shadowReach = 0;         // How high over the floor its shadow has shrunk to nothing (m_fMaxDecalHeight).
        // How full its thrower's meter (MeterRecord) is for it to leave charged: Azaan's Ire (TgPawn_Azaan.IsAboveThreshold).
        // 0 for one that never does.
        float chargedFrom = 0;
        // Its projectile leaves larger the longer it was charged, up to this many times its size after chargeSeconds: Imani's
        // fireball (TgProj_Pyreball.InitializeSimulated).
        float growsTo = 1;
        float chargeSeconds = 0;
        // Its flight effects stop once it lands, as Dredge's RMB shell (TgProj_DredgeRMB) turns off its AlwaysOn group.
        bool flightEndsOnLanding = false;
        // The sign the HUD warns opponents near it with (m_eOverlayIcon), as PieceLook::Sign::icon.
        int warningIcon = 0;
        // The game's particle effects for the mode, null when it has none. Shared, as every shot of the mode reads it.
        std::shared_ptr<const Effects::ShotEffects> effects;
        // What the shooter sees through their own eyes instead: the first-person model's tracer and muzzle flash with the
        // rest as above. Null when that model has neither.
        std::shared_ptr<const Effects::ShotEffects> ownEffects;

        // Both, for a shot while the shooter uses an ability that swaps the weapon's groups: Kinessa's Headhunter, Talus's
        // Overcharge.
        struct Swapped {
            std::size_t ability = 0; // As ChampionMoves::AbilityChains.
            std::shared_ptr<const Effects::ShotEffects> effects, ownEffects;
            std::vector<SocketRow> moreRows, ownMoreRows;
        };

        std::vector<Swapped> swapped; // The first whose ability is in use counts.
        // The talents that take the blast off its projectiles, by their devices, and what those show where they end then, for
        // everyone: Ash's Slug Shot. Null for none.
        std::vector<int> blastlessTalents;
        std::shared_ptr<const Effects::ShotEffects> blastlessEffects;
        // On the third-person model, and on the first-person one through the shooter's own eyes.
        ShotSockets sockets, ownSockets;
        std::vector<SocketRow> moreRows, ownMoreRows;
        // The sockets a weapon fires from in turn, one a shot, where its form names a left and a right one (dual pistols):
        // each shot's tracer and muzzle flash take the next. With bothAtOnce every shot leaves from all of them, as Koga's.
        std::vector<std::string> turnSockets;
        bool bothAtOnce = false;
        // An instant mode whose tracer runs from the ally the shot heals back to where it left the weapon, for as long as
        // the shot takes to reach them at the mode's speed: Io's healing arrows.
        bool tracerFromHealed = false;
        // Engine units a second at which the game flies an instant mode's tracer to the shot's end on a projectile of its
        // own (the weapon's Tracer group on a TgProj_Tracer), as Skye's bolts, for everyone and through the shooter's own
        // eyes; 0 for a beam drawn at once.
        float tracerSpeed = 0;
        float ownTracerSpeed = 0;
        // Its loop's systems take the particle parameter DistanceFade from the beam's length, 0 out to 800 engine units and
        // 0.7 by 3000, as TgWeaponMeshActor_OracleInhand.SetBeamTangent sets it on Seris's heal beam.
        bool loopFadesWithDistance = false;
        // Its loop's systems take the particle parameters beamImpact and beamAlpha from whether the latest shot hit, as
        // TgDeviceForm_GrohkInhand.SetBeamFXForHit sets them on Grohk's lightning.
        bool loopTellsHits = false;
        // Its loop's beam stays on whoever the latest shot hit for everyone but the shooter, as Grohk's and Ying's do
        // (r_InhandTarget in their weapon actors' GetSimulatedBeamTarget).
        bool loopStaysOnHit = false;
        // Its loop shows only while it holds a player, and its beam ends on them through every pair of eyes: Seris's
        // Restore Soul (r_RestoreSoulTarget in TgWeaponMeshActor_OracleInhand), Terminus's beams.
        bool loopHoldsTarget = false;
        // Its beam goes on from whom it holds to everyone it heals with them, as others see it from the weapon
        // (TgPawn_Oracle.UpdateRestoreSoulSecondaryBeams).
        bool loopHealsOn = false;
        // Its loop points where its owner looks for everyone else: Moji's spray.
        bool loopFollowsAim = false;
        // Where the game starts a projectile of this weapon, from the shooter's eyes along their aim: ahead, right and up
        // in engine units (the device class's m_vProjectileSpawnOffset), and the other hand's for a weapon that throws
        // from each in turn (m_vProjectileSpawnOffset2 of a dual-wield class). None when the class can't be read.
        std::optional<std::array<float, 3>> launch, otherLaunch;
        // When flying with a chain: the socket of the held model the chain runs from (the form's m_ChainSocket), lowercase.
        std::string chainSocket;
        // Rounds a full magazine holds, before cards and items, 0 for a weapon with none.
        int clip = 0;
        // Engine units out to which the mode does all its damage, and any (properties 153 and 5), 0 where it has none: what the
        // game colours opponents' outlines by.
        float fullDamageWithin = 0;
        float reach = 0;
        // An instant mode's pellets a shot (its Shots Per Fire) and how they spread: its accuracy and its curves' spread
        // tendency. 1 for a single shot. Only shots flashed as a FireMulti are volleys.
        int pellets = 1;
        Pellets::Spread spread;
        // When flying: the assembly of a chain the device's form stretches from its owner to what it threw and then to whoever
        // that caught, until the device stops (the form class's m_nChainMeshID). 0 for none.
        int chain = 0;
        // When flying: the projectiles each recorded shot throws.
        ShotFlight::Burst burst;
        // Effect groups a hit puts on an opponent that last no time, as DeviceView::firedGroups: the ice that bursts from
        // whoever Cassie's Disengage throws back. In the shooter's skin.
        std::vector<int> hitGroups;
    };

    // Starts reading each weapon's fire modes from the game's tables, by default ahead of any models waiting.
    // The models of their projectiles follow, behind any champion's, and their effects. Read ahead of need (Idle),
    // those effects wait for an idle tool too, until asked for again in turn.
    void RequestShotStyles(std::span<const int> devices, GameFiles::Priority priority = GameFiles::Priority::Urgent);
    // An ability's or support device's shots with the champion it belongs to. A device with no model of its own is drawn
    // with its owner's held weapon's effect rows for the device's slot (Lian's Presence beam on her rifle), and a support
    // device the weapon names no rows for with the weapon's own (Lian's Grace shot).
    struct AbilityShots {
        int device = 0;
        Look owner;
        auto operator<=>(const AbilityShots&) const = default;
    };

    void RequestAbilityShotStyles(std::span<const AbilityShots> shots, GameFiles::Priority priority = GameFiles::Priority::Urgent);
    // The mode is the number a fire event carries, counting from 0. Read with the shooter's skins, which swap some of the
    // effects, as asked for with RequestAbilityShotStyles; RequestShotStyles reads the unskinned look. Never null.
    // With a projectile, as the mode throws when its device's script swaps the mode's own for that one (Sha Lin's bow throws
    // Crippling Arrow's while it is loaded), and with a radius where that projectile's explosion has another than the mode's,
    // read the first time it is asked for: unknown until then.
    std::shared_ptr<const ShotStyle> ReadShotStyle(int device, int mode, const Look& shooter = {}, int projectile = 0, float radius = 0);

    // Whose fire mode one is and which of theirs, as ReadShotStyle takes it. No device for one the game doesn't have.
    struct FireMode {
        bool known = false; // False while being read.
        int device = 0, mode = 0;
        // Of its projectile's explosion, in engine units, which the server sends with each. None while being read, and for an
        // arrow of Sha Lin's, which comes with its speed there (TgProj_Greatbow.ApplySpawnParams).
        std::optional<float> radius;
    };

    // By the ID that projectiles the server spawned carry, read the first time it is asked for.
    FireMode ReadFireMode(int id);

    // A projectile as the game draws it: its own mesh, or the solid one among its effect's meshes,
    // which carries no particles, glow or trails. In metres in the map's axes, flying along +X: its own mesh as its component
    // holds it, any other and one that turns centred with its longest side that way.
    struct ProjectileMesh {
        std::vector<MapScene::Vertex> vertices;
        std::vector<std::uint32_t> indices;
        std::vector<Image> images; // None or one: without, it takes its shooter's team colour.
        float radius = 0;          // Around its origin.
        bool ownMesh = false;      // Not taken from its effect, which then flies around it, as Grover's axe's rings.
        // A skinned one whose tree plays clips of its own, as Bomb King's bombs swell and Tyra's bottle tumbles: drawn as the
        // model AssemblyLook(posed), its intro once as it leaves and then its loop. This mesh stands in until that is read. 0
        // for none.
        int posed = 0;
        std::string intro;
        std::string loop;
        // Its tree turns it once in this long, 0 for none: end over end about its side with its broad face upright, as Grover's
        // axe, or flat about its up.
        float turnSeconds = 0;
        bool turnsFlat = false;
        // A chain's, whose far end (the hook) is at the origin and which runs along +X: how far along +X each triangle in index
        // order reaches, increasing, so that a chain this long draws the triangles up to it. Empty for a projectile.
        std::vector<float> reach;
    };

    // Null while being read, and for a projectile with no mesh to draw, which keeps its plain shape. The assembly is a
    // ShotStyle::projectileAssembly.
    std::shared_ptr<const ProjectileMesh> ReadProjectile(int projectile, int assembly = 0);
    // A ShotStyle::chain's mesh, read with its weapon's styles. Null while being read and for one that can't be.
    std::shared_ptr<const ProjectileMesh> ReadChain(int assembly);

    // A deployable's or pet's mesh in its own space, as the game's component holds it, in metres with the map's axes.
    struct PieceMesh {
        struct Section {
            std::uint32_t firstIndex = 0, indexCount = 0;
            int image = -1; // None draws in the team's colour.
        };

        std::vector<MapScene::Vertex> vertices;
        std::vector<std::uint32_t> indices;
        std::vector<Section> sections;
        std::vector<Image> images;
        std::array<float, 3> low{}, high{}; // Its bounds.
    };

    // What a deployable or pet looks like. A body is solid in its own images. A barrier is a shield's shape: an
    // invisible collision mesh, or a see-through effect mesh, drawn see-through in the team's colour. With
    // neither, and no champion to stand in, the view draws a plain marker.
    struct PieceLook {
        std::shared_ptr<const PieceMesh> body, barrier;
        float scale = 1;       // The assembly's, for recordings that hold no mesh place.
        bool illusion = false; // A deployable that stands in for its owner, as Ying's illusions: drawn as the owner's champion.
        bool champion = false; // A pet whose bot has a skeleton and clips, drawn as a champion of that bot.
        // The game draws the barrier itself, see-through: an effect's mesh (sized as its mesh is, as the effect's own scale isn't
        // read), or the deployable's own mesh in an effect's material. Otherwise it is a collision shape that nothing draws.
        bool barrierSeen = false;
        // The body is a mesh its alive effects draw themselves, in the viewer's version, as Dredge's Abyss Spike harpoon: it
        // stands in only until they are read.
        bool bodyInEffect = false;
        bool carried = false; // A shield its owner carries, as Makoa's shell: one made at its owner's own place.
        // Its class comes down until it meets the ground (bCollideWorld), as Ash's Siege Shield, and has no way of moving of its
        // own (Physics), as Io's Luna, who runs along the ground.
        bool falls = false;
        // A shield whose effect the game turns on natively (Fernando's): the effect covers its collision shape, at the shape's
        // scale and around its middle, which puts the bottom edge just over the floor. Around the actor it sank into it.
        bool effectOnShape = false;
        bool tellsHealth = false; // A shield that tells its effects the share of health it has left, for their cracks.
        std::string name;         // The game's class, for reports.
        // The game's effects for it (TgDeployable's display groups) by when they show: from its birth until its actor is gone,
        // from its birth until it ends, and from when it has deployed until it ends. A shield's dome is one.
        std::vector<Effects::Placed> always, alive, deployed;
        // As it ends: `fading` hangs on it and goes with its actor. The others stay behind where it stood: `gone` however it
        // ended, `killed` when it was brought down and `timedOut` when it wasn't.
        std::vector<Effects::Placed> fading, gone, killed, timedOut;
        // While it deploys (TgDeployable's Deploy state, for a recorded deploy time), and once from blastLead seconds before it
        // has deployed: Viktor's Barrage marks where a shell will land, then its blast hits there (TgDeploy_Barrage.TriggerHitFX).
        std::vector<Effects::Placed> deploying, blast;
        float blastLead = 0;
        float shellFalls = 0; // Seconds until such a shell has deployed, for a match that doesn't hold them.
        // From secondAfter seconds after it was set down: the second blast of Octavia's ultimate, or the beam that takes the
        // place of the deployed effects of Omen's (`secondInstead`).
        std::vector<Effects::Placed> second;
        float secondAfter = 0;
        bool secondInstead = false;
        // While the other one of a pair its owner set down stands (`paired`) or doesn't (`alone`), as Dredge's portals.
        std::vector<Effects::Placed> paired, alone;
        // At each place Tyra's fire spreads to from where her bomb broke (FireSpotRecord).
        std::vector<Effects::Placed> spots;
        // While it has less than half its health (LowHealth), as Vivian's drones.
        std::vector<Effects::Placed> hurt;
        // As it fires (Fire), `shots` times, one each refire, and where something hits it (TakeHit). It fires firstFire after it
        // has deployed, or as what it does first hurts somebody, or as it ends with an opponent within trapReach engine units.
        std::vector<Effects::Placed> fired, struck;
        int shots = 0;
        bool firesOnHit = false;
        float trapReach = 0;
        // What its class's script shows for an owner with a talent, by its device, in place of the lists of the same names.
        struct WithTalent {
            int talent = 0;
            std::vector<Effects::Placed> alive, deployed, gone;
        } withTalent;
        // Its actor stays this long after its end, with its mesh unless the class hides that.
        float afterlife = 0;
        bool hiddenAtEnd = false;
        // The radius its script gives its effects, in table units, 0 for none, and by how much of it each level of a talent or
        // card widens it for whoever took that device, as Totemic Ward does Grohk's totem.
        float radius = 0;
        std::map<int, float> widenedBy;
        // How large its deployed effects are when it is set down and when its time is up, of their size in the table: Omen's
        // pool spreads all the while (TgDeploy_OmenAltfire.ScaleAbilityFX).
        float firstSpread = 1, lastSpread = 1;
        // Its device's fire mode, as it fires once deployed: its first shot this many seconds after (Fire Pre-Hit Delay), then
        // one each refire. 0 for a deployable whose device has neither.
        float firstFire = 0, refire = 0;
        // A skinned mesh that plays its tree's clips, drawn as the model AssemblyLook(animated) in its material group's
        // overlay, its intro once from its birth and then its loop, and its outro once it has ended; with no loop it holds the
        // intro's end. Mal'Damba's serpent plays one clip once, and the payload's ghost, which has none, stands at rest. 0 for
        // none.
        int animated = 0;
        std::string intro, loop, outro;
        OverlayMaterials overlay;
        // Inara's Impasse (TgDeploy_GeometryBarrierTank): its own mesh is a box nothing draws, along which the game lines up
        // rock pillars of these two assemblies (m_WallMeshIDCenter, m_WallMeshIDEndCap) and raises them over wallRiseSeconds
        // once it has deployed (its device's Custom Value 1). 0 for any other deployable.
        int wallMiddle = 0, wallEnd = 0;
        float wallRiseSeconds = 0;
        // Its class asks for an outline (m_bUseSilhouettes, m_bUseSilhouettesOverride), which a deployable that can be hurt has
        // anyway. An opponent sees one within so many engine units, as the sign the HUD puts over it, 0 for never
        // (m_nInitHUDOverlayDisplayMask, m_InitHUDOverlayEnemyViewDist).
        bool outlined = false;
        float opponentsOutlineWithin = 0;
        // What the HUD puts over it in the world: a round sign with an icon, and a bar of its health.
        struct Sign {
            int shows = 0; // m_nInitHUDOverlayDisplayMask
            int icon = 0;  // EDeployableOverlayIcon
            float scale = 1;
            float raised = 0; // Over its actor, over a skinned deployable's mesh or over a pet's collision.
            bool onMesh = false;
        } sign;
        // A bomb that lies where it stuck until its owner presses the key of this slot (ShotFlight::SetOffAt), 0 for any other.
        std::uint8_t setOffBySlot = 0;
        // A pet its owner sends at an opponent, as Io her Luna (TgDevice_GuardianStunRush): the device whose hit ends the rush,
        // 0 for any other pet, the seconds it gathers itself first (Fire Pre-Hit Delay) and the engine units a second it then
        // goes (its class's m_fSeekingSpeedFeetPerSec).
        int rushDevice = 0;
        float rushGathers = 0;
        float rushSpeed = 0;
        // What it is instead of its body while it is on its way to where it should stand (its IoFoxWispForm group).
        std::vector<Effects::Placed> wisp;
        // What it stretches to an opponent it holds within its radius, as Kinessa's mine (TgDeploy_OppressorMine.m_nBeamFXID),
        // and the effect groups its device puts on them for as long.
        std::vector<Effects::Placed> tether;
        std::vector<int> tetherGroups;
        // An illusion of Ying's (TgPawn_Illusion): the see-through material a teammate's always wears (its Generic3 group),
        // which any goes into as it dies, to fade away with `gone` over so many seconds (m_fTimedDestroyedFXDuration), 0 for
        // any other pet.
        OverlayMaterials seeThrough;
        float fadeSeconds = 0;
        // Her Shatter gives it another one (Generic2) and a trail for so many seconds (that device's Custom Value 1), and then
        // it goes off in `blast`.
        OverlayMaterials pulsing;
        float shatterSeconds = 0;
        std::vector<Effects::Placed> shatterTrail;

        // Nothing is known of some of the table's rows.
        bool Empty() const {
            return name.empty() && !body && !barrier && !ShowsEffects();
        }

        std::array<std::span<const Effects::Placed>, 14> WhileThere() const {
            return {always, alive, deployed, deploying, blast, second, paired, alone, hurt, fired, struck, tether, withTalent.alive, withTalent.deployed};
        }

        std::array<std::span<const Effects::Placed>, 5> AtEnd() const {
            return {fading, gone, killed, timedOut, withTalent.gone};
        }

        bool ShowsEffects() const {
            return !always.empty() || !alive.empty() || !deployed.empty() || !alone.empty();
        }
    };

    // The parameters by which a deployable's script hands its systems the radius it acts in (TgDeployable.ScaleFXList), which
    // sizes the rings and columns that mark its area.
    inline std::array<Effects::Parameter, 2> AreaParameters(float radius) {
        constexpr float UnitsPerTableUnit = 16;
        return {{{"damageradius", radius}, {"damageradiusuu", radius * UnitsPerTableUnit}}};
    }

    // A deployable's or pet's table row with the skins that swap its mesh and effects: its owner's for a deployable, their
    // weapon's ahead of their body's (ATgDeployable::GetMeshOverrideFor), and its own for a pet.
    struct WornPiece {
        int id = 0;
        int skin = 0;
        int weaponSkin = 0;
        auto operator<=>(const WornPiece&) const = default;
    };

    // DATA_SET_DEPLOYABLES rows, behind any champion waiting.
    void RequestDeployables(std::span<const WornPiece> deployables, GameFiles::Priority priority = GameFiles::Priority::Normal);
    // Null while being read.
    std::shared_ptr<const PieceLook> ReadDeployable(const WornPiece& deployable);

    // A wall's pillar (PieceLook::wallMiddle, wallEnd) as its owner's skin swaps the assembly, with the effects the game turns
    // on for each pillar: Buildup while the wall deploys, Generic3 as it rises, AlwaysOn while it stands, and as it goes
    // Generic1 when broken or Generic2 when its time is up or it is put away (TgDeploy_GeometryBarrierTank).
    struct WallPillar {
        std::shared_ptr<const PieceMesh> mesh;
        float scale = 1; // The assembly's.
        std::vector<Effects::Placed> deploying, rising, standing, broken, expired;
    };

    void RequestWallPillar(int assembly, int skin, GameFiles::Priority priority = GameFiles::Priority::Normal);
    // Null while being read.
    std::shared_ptr<const WallPillar> ReadWallPillar(int assembly, int skin);
    // DATA_SET_BOTS rows of pets, as their r_nProfileId names them.
    void RequestPets(std::span<const WornPiece> pets, GameFiles::Priority priority = GameFiles::Priority::Normal);
    std::shared_ptr<const PieceLook> ReadPet(const WornPiece& pet);

    // How the game's camera treats a device in use, from its class's defaults: whether it pulls back to third
    // person while the device fires, and while it is being aimed before that. A scope narrows the view to
    // scopeFieldOfView degrees across, 0 where the recording gives the angle (Kinessa's r_fZoomAmt), and may cover
    // the screen with one of the HUD's overlays, as some ultimates do too.
    struct DeviceView {
        bool known = false; // False while not asked for or being read.
        bool thirdPerson = false, thirdPersonWhileAiming = false;
        // While the server has an effect on its user that it puts there for as long as it fires, as Evie's Ice Block does.
        bool thirdPersonByEffect = false;
        // Only until it hits someone, whereupon the view is back at once, as it is when it ends without a hit.
        bool thirdPersonUntilHit = false;
        // Only from its first hit on, as Khan's ultimate once it has someone.
        bool thirdPersonOnceHit = false;
        // Not while the hammer of Azaan's ultimate winds up, whose throw is a device of its own.
        bool eyesForThrow = false;

        // How the camera leaves its user's eyes for it and comes back.
        struct CameraWay {
            float out = 0.2f;   // Seconds.
            float back = 0.2f;  // Seconds.
            float distance = 1; // How far behind it goes, as a share of the usual way.
            float past = 0;     // Seconds it is out for once the use has ended, up to LongestPast.

            static constexpr float LongestPast = 0.5f;
        };

        CameraWay cameraWay;
        // Its fire moves its user at once (TgPawn.AdvancedTeleport and kin in its class's script), not by a dash's velocity.
        bool teleports = false;
        // A weapon whose shots end where its swing reached, not where its user looked: its first mode's range (property 5)
        // is a melee reach, as Terminus's axe's 18 feet.
        bool swings = false;
        // Whoever it kills is held in the pose they are in (its damage is TgDamageType_PaladinsExecute), or is gone at once
        // (the script of Moji's and Yagorath's ultimates sets r_eDeathReason).
        bool executes = false;
        // What it does to several at once, as TgDamageType_PaladinsExplosive and _PaladinsIce mean it.
        bool explodes = false;
        bool eats = false;
        // Its hits knock back or up, by the properties of the effect groups they put on whoever they hit.
        bool throws = false;
        float scopeFieldOfView = 0, setupTime = 0;
        // The seconds this weapon takes to charge behind its scope, 0 for one that doesn't: Kinessa's, the custom value 1 of
        // the fire mode it has there (TgDevice_SniperMode.RefreshZoomState).
        float scopeChargeSeconds = 0;
        // Its first mode's pre-hit delay in seconds, over which a sight's (TgDevice_ToggleADS) view narrows, and its post-hit
        // delay, over which it widens again from all the way in. Viktor's binoculars stay up for the second.
        float sightIn = 0;
        float sightOut = 0;
        // Degrees a sight adds to the first-person weapon's own lens by how far it has zoomed in, 0 to 1 (its curves'
        // ScopeWeaponFOV set): Viktor's narrows by 32, Vivian's by 40.
        std::optional<Pellets::Curve> sightLens;
        std::optional<MovieArt::Art> overlay;
        // The bar the game's HUD shows over the ability row while the device runs a timer: which of its timers the bar
        // follows (TgDevice.m_DeviceTimerBarType), and whether it fills where the others drain (m_DeviceTimerBarCountsUp).
        // FireHold and Custom are worked out by the device's own code, which isn't read.
        enum class TimerBar : std::uint8_t {
            None,
            PreHit,  // From its start to its fire.
            PostHit, // From its fire until its refire time is up.
            Persist, // From its fire for its persist time.
            Refire,  // From its start for its refire window.
            FireHold,
            Custom,
            Period // As Persist, but on through its stop and further uses.
        };

        TimerBar timerBar = TimerBar::None;
        bool timerBarFills = false;
        // Per fire mode in the device's order, in seconds and 0 where the mode has none: the pre-hit delay (property
        // 1016), the persist time (150) and the refire window (53).
        struct ModeTimes {
            float preHit = 0, persist = 0, refire = 0;
        };

        std::vector<ModeTimes> modeTimes;

        // What it does to its user's first-person view from its start to its stop. TgDevice_CombatSlide (Lex's slide) and
        // TgDevice_PrincessF move the eyes by eyeShift units (their first mode's custom value 1); a looping camera animation
        // of the first mode (c_WhileFiringCameraAnim with m_bLoopWhileFiringCameraAnim) widens the view by fieldOfView
        // degrees; TgDeviceForm_CombatSlide and _DemonStim switch the first-person tree's toggles on and back off over
        // toggleSeconds.
        struct WhileFiring {
            float eyeShift = 0;
            float fieldOfView = 0;
            bool toggles = false;
            float toggleSeconds = 0;
        };

        WhileFiring whileFiring;
        // Effect groups it puts on its user at each fire that last no time, so the recorded effect list never holds them:
        // their look alone (Fired per shot, lifetime 0), as Koga's Skewer flames over his screen and around him. By fire mode.
        std::vector<std::vector<int>> firedGroups;

        // Effect groups of no length its user has while it fires (TgDevice's state DeviceFiring): from its start or its first
        // fire, until that fire or its end.
        struct GroupWhileFiring {
            int group = 0;
            bool fromFire = false, untilFire = false;
        };

        std::vector<GroupWhileFiring> groupsWhileFiring;
        // Its ammo is Io's Moonlight (TgDevice_DruidRMB), which her HUD's UIHudIo shows as a crescent by the crosshair; and
        // its first mode's ammo before cards change it: what a clip holds (property 426) and what comes back a second (1854).
        bool moonlight = false;
        float clip = 0;
        float ammoPerSecond = 0;

        struct ModeAmmo {
            float perShot = 0; // What a shot spends (1853).
            // The share of a reload after which the clip is full (435). The rest of it (425) only holds the next shot back.
            float reloadFills = 1;
        };

        std::vector<ModeAmmo> modeAmmo;

        int deployable = 0; // What its first mode sets down.
        // A shield whose health is its user's mana, which UIHudCenter shows beside the crosshair (TgDevice_ShieldFernando and
        // TgDevice_VanguardShield).
        enum class ManaShield : std::uint8_t {
            None,
            Fernando,
            Khan
        };

        ManaShield manaShield = ManaShield::None;
        // While Fernando's is up and for `lockFor` seconds after, only `lockedShare` of the mana comes back that does
        // otherwise (custom values 5 and 4 of each fire mode), and none for `brokenSeconds` after it was shot down.
        struct ModeMana {
            float lockedShare = 1;
            float lockFor = 0;
        };

        std::vector<ModeMana> modeMana;
        float brokenSeconds = 0;
        // What each level of a card or talent adds to its user's mana, in percent: to what comes back (property 1003) and to
        // the most they can hold (1001).
        float manaRefill = 0;
        float mostMana = 0;
        // Of a use, by its first mode (property 1012). A talent's is what it sets the cost of the device `setsCostOf` to.
        float manaCost = 0;
        int setsCostOf = 0;
        // The seconds Vatu's ultimate is held until it hits hardest, which UIHudVatu's bar fills over (custom value 1 of
        // TgDevice_ShadowUlt).
        float holdSeconds = 0;

        // Its kind (DATA_SET_DEVICES.SLOT_USED_VALUE_ID), and whether it is held in the hand, as every weapon and a few
        // alternate fires are.
        static constexpr int Movement = 11070, WeaponKind = -1;
        int kind = 0;
        bool inHand = false;
        // Which other devices its class keeps its user from while it is in use (the classes' own TgDevice.ShouldLockFiring):
        // the first rule that fits the other one decides. With none that fits it locks every other one until `lockPast` after
        // it stops, and one held in the hand only the others held there until it stops.
        struct LockRule {
            enum class Until : std::uint8_t {
                Never,
                Fired,    // And for `past` seconds more.
                ShotGone, // What it shot burst, as the second Generic1 of a use of Imani's frost bomb says.
                Stopped   // And for `past` seconds more.
            };

            int device = 0; // This one alone, or 0.
            int kind = 0;   // Those of this kind, WeaponKind for the ones held in the hand, or 0.
            Until until = Until::Stopped;
            float past = 0;
        };

        std::vector<LockRule> lockRules;
        float lockPast = 0.1f; // TgDevice.GetLockoutExtensionTime, or the class's own outro lockout.

        // The uses it can hold at once before cards and talents change it, 0 for a weapon or an ability that holds a single
        // one, and the seconds until one comes back.
        int charges = 0;
        float chargeSeconds = 0;
        bool setsOffShots = false; // Bomb King's Detonate, of no use until the weapon has thrown a bomb since the last one.
        bool neverLocked = false;  // Imani's change of stance, whose square stays free while something keeps her from it.
        bool locksItself = false;  // By its lockRules too, as the leaps of Tiberius's ultimate, which come one after a pause.
        bool spentAtStart = false; // An ultimate whose charge goes as it starts, where the others' goes as they fire.
        bool onlyForward = false;  // Viktor's sprint, of no use unless he runs the way he faces.
        bool cutsReload = false;   // Its start ends a reload of the weapon, but for a weapon that `reloadsThrough`.
        bool reloadsThrough = false;
        // The seconds a reload of the weapon may still take for it to start: a sight or a scope comes up at its end alone.
        float mostReloadLeft = FLT_MAX;
    };

    // Ahead of any models waiting, like shot styles, unless read ahead of need.
    void RequestDeviceViews(std::span<const int> devices, GameFiles::Priority priority = GameFiles::Priority::Urgent);
    // Never null: an unknown one until it is read.
    std::shared_ptr<const DeviceView> ReadDeviceView(int device);

    // A dance as one champion's model plays it: the clip set its emote item names (DATA_SET_DEVICES.OWNER_ANIMSET_RES_ID),
    // baked for that model's body and weapon so that a pose of these clips fills the model's palette. -1 where there is none.
    struct Emote {
        std::shared_ptr<const ChampionModel::Clips> clips;
        int start = -1; // Once from the start: the whole dance, or a lead-in when there is a loop.
        int loop = -1;  // Then over and over, while moving for a dance the player can walk in.
        int still = -1; // In place of the loop while standing, when the dance has one.
        // Seconds before the start ends that the loop fades in over it while it still plays, for a start that ends on the
        // move. 0 fades from the start's last pose once it has ended.
        float loopFadesIn = 0;
        // Through the champion's tree: dances shared between champions put the weapon away by scaling its joint to nothing.
        std::vector<ChampionMoves::ScaleKeys> scales;
        ChampionMoves::MovementTurn movementTurn;
        ChampionMoves::MovingParts parts;
        std::vector<ClipEffect> clipEffects; // What its clips start on the model's sockets.
    };

    // Reads an emote item's clips for a ready model, behind any model waiting. Asking again does nothing.
    void RequestEmote(const Look& look, int emote, GameFiles::Priority priority = GameFiles::Priority::Normal);
    // Null while being read, and for an emote whose clips can't be read or don't fit the model.
    std::shared_ptr<const Emote> ReadEmote(const Look& look, int emote);

    // The match-start intro the champion's match clips still hold, though no tree plays it any more ("intro", or Strix's
    // "rifle_intro", for 31 of them), then the idle the match tree stands in, read against a ready model of any look of
    // theirs.
    struct MatchIntro {
        Status status = Status::Loading;
        std::shared_ptr<const Emote> dance; // Null for a champion without one.
    };

    // Asking again does nothing.
    void RequestMatchIntro(const Look& look, GameFiles::Priority priority = GameFiles::Priority::Normal);
    MatchIntro ReadMatchIntro(const Look& look);

    // The mount a champion rides, from the mount device the champion carries (equip slot 23) worn as its mount skin
    // (Player::mountSkin), with the champion's riding clips for its kind: horse, cat or one ridden on a socket.
    enum class MountKind {
        Horse,
        Cat,
        Seat
    };

    struct Mount {
        std::shared_ptr<const ChampionModel::Body> body;
        std::shared_ptr<const ChampionModel::Clips> clips; // The mount's own, for its body only.
        ChampionMoves::Ride moves;
        // The champion's riding clips, baked for the model's body and weapon so that a pose of these fills its palette.
        std::shared_ptr<const ChampionModel::Clips> riderClips;
        ChampionMoves::Ride riderMoves;
        ChampionMoves::PostureBlend riderBlend; // Between how the champion stands and how they ride.
        // The joints of the riding clips in the model's own clips and the other way round, as PoseLeft has them.
        std::shared_ptr<const std::vector<int>> onFoot, inSaddle;
        std::vector<ChampionMoves::ScaleKeys> riderScales; // What the champion's tree puts away of theirs on this mount.
        MountKind kind = MountKind::Horse;
        int seat = -1; // In clips, the joint a rider sits on for MountKind::Seat. The rest are ridden from the pawn's place.
        // A mounted champion takes its class's m_fMountScaleOverride in place of its own scale, which riding clips leave
        // out (Pip's would float a metre over the saddle), and the mount takes it times its own.
        float riderScale = 1, scale = 1;
        float cameraZoom = 1; // How much further back the game's camera stands on this champion's mount.
        // Where the game's camera stands from the eyes on this mount kind, back, right and up along the aim: the class's
        // c_vMountCameraOffset from the game's DefaultGame.ini, or TgPawn's where its own section has none.
        std::array<float, 3> cameraOffset{-300, 0, 50};
        // The cylinder a pawn collides as besides its own while it rides (TgPawn_Character.m_MountedCollisionComponent), by its
        // own defaults where the mount's assembly has none.
        float hitRadius = 35, hitHalfHeight = 70;
        MeshSockets sockets; // The mount mesh's own, in terms of clips' joints.
        // What the skin's own clips start (TgAnimNotify_PlayParticleEffect), as the lion's burning mane and steps as it runs and
        // as it arrives.
        std::vector<ClipEffect> clipEffects;
        // Its assembly's rows: once as it arrives under its rider (display group Mount), and while it is ridden (AlwaysOn).
        std::vector<SocketEffect> arriving, ridden;
    };

    // Reads a ready model's mount, behind any model waiting. Asking again does nothing. A skin that can't be read rides the
    // champion's plain mount.
    void RequestMount(const Look& look, int mountSkin, GameFiles::Priority priority = GameFiles::Priority::Normal);
    // Null while being read, and when no mount could be read, which leaves the champion on foot.
    std::shared_ptr<const Mount> ReadMount(const Look& look, int mountSkin);

    // Where on a champion an effect goes, from its socket's name and placed about the recorded centre, when its joint isn't in
    // the model's skeleton or the model isn't posed.
    enum class Socket : std::uint8_t {
        Centre,
        Feet,
        Head,
        Back,
        LeftHand,
        RightHand
    };

    // An effect the game shows on a champion while one of their abilities is in use, or once as it starts or stops: rows of
    // the champion's and their devices' assemblies in the display groups WhileFiring, StartFire and StopFire for that
    // ability's equip slot (TgDeviceForm::StartFire's FxActivateGroupAllMesh), as Vatu's ultimate aura and Androxus's Reversal hands.
    struct AbilityEffect {
        enum class When : std::uint8_t {
            While,
            Start,
            Stop,
            // Once as the champion teleports during the ability, a beam back to where they stood: Corvus's dagger
            // (TgDeviceForm_CorvusDagger.Generic1 ends CorvusTeleport_Beam at r_vPreTeleportLocation).
            Teleport,
            // From the start until the device first fires: Makoa's smash building up (TgDeviceForm_Smash.Generic1).
            Charge,
            // As the device fires, at each fire of a support device: Nyx's chains (TgDeviceForm_NyxMovementSubdevice.DragChain),
            // the blast of Bomb King's ultimate. Of the groups an ability's own script turns on then, none: they are often a
            // talent's, which the script reader can't tell (Tiberius's Leap_Assault).
            Fire,
            // From the device's first fire until the use ends, a support device's until its last fire: Imani's flame cannon,
            // off in the Fire of the last shot (TgDeviceForm_ImaniRMB2.SetFireloopState), not through the 0.5 s her hands
            // take to come up.
            Firing,
            // While a charge is held full: the fire in Imani's hands. Support devices only.
            Full
        };

        Effects::Placed placed;
        Socket socket = Socket::Centre;
        MeshSocket onMesh; // Where the game attaches it. No joint when the mesh has no socket of that name.
        When when = When::While;
        HeldWhen heldWhen = HeldWhen::Always; // In AbilityEffects::held.
        // A beam's: which of the players its ability's shot hit it reaches, in order (Grohk's Tempest2 the second), and
        // whether it shows only on one, as Khan's pull and Grohk's arcs, or else reaches where the shot went.
        std::uint8_t beamTarget = 0;
        bool beamNeedsTarget = false;
        // Set for what a form's script spawns into the world instead of hanging on the champion: where they stand, turned
        // along their aim as the ability starts (Start) or fires its shot (Fire), its beam reaching this many engine units
        // along it. Jenos's ultimate (TgDeviceForm_SpaceTime.PlayBeamEffect).
        float aimedReach = 0;
        // For a row of the mesh the ability's shots leave from, the part of a shot's own style that shows it instead while
        // the ability fires shots: its loop or its flash.
        std::optional<Effects::Role> ofShots;
        // With Fire, which of four guns that fire in turn shows it, from 1, or 0 for every fire: the flashes of Ruckus's
        // ultimate (TgDeviceForm_HexaFireGuns.Fire).
        std::uint8_t gun = 0;
    };

    // A decal that an ability's effect leaves on the ground its user stands on (UTgSpecialFx::ActivateDecal, straight down),
    // as the scorch of Bomb King's ultimate.
    struct AbilityMark {
        AbilityEffect::When when = AbilityEffect::When::Start; // Start, Fire or Stop.
        Effects::Placed decal;
        float lifetime = 0;
        // Laid this many units ahead of them instead, its width along the way they face: the crack that Terminus's Shatterfall
        // breaks open (TgDeviceForm_Shatterfall.Generic1).
        float ahead = 0;
        // Laid instead by each hit of the crash of whoever Khan's ultimate threw (TgDeviceForm_VanguardUlt.Hit).
        bool crash = false;
    };

    // A row of the first-person held model that an ability turns on, seen through the owner's own eyes alone: its slot's
    // WhileFiring, FireLoop, BuildUp and Fire rows (TgDeviceForm.StartFire's FxActivateGroupAllMesh and
    // TgWeaponMeshActor.PlayFireFx), and what its form's script turns on on m_WeaponMesh1P, as Ash's charging gauntlet,
    // Khan's shield tethers and Kinessa's ultimate. Its StartFire and StopFire rows never play, as the form turns those
    // groups on on the body and the device's own mesh alone (TgDeviceForm.ActivateFxGroup). A camera system (Vatu's and
    // Omen's dashes) goes over the screen instead of on a socket.
    struct HandAbilityEffect {
        SocketEffect effect;
        AbilityEffect::When when = AbilityEffect::When::While;
        bool onScreen = false;
        std::optional<Effects::Role> ofShots; // As AbilityEffect's.
    };

    // One of the champion's ring events that plays an effect on them.
    struct RingCue {
        EventCode code = EventCode::Generic1;
        std::uint8_t slot = 0;
        std::optional<std::uint8_t> told; // What a Generic1 has to tell, none for any.
        // The slot of the same code's event that ends it, or what that one tells where `told` is set. None for one that plays
        // out.
        std::optional<std::uint8_t> endsAt;
        std::string parameter; // Set to what the event tells, empty for none.
    };

    struct CuedEffect {
        RingCue cue;
        AbilityEffect effect;
        bool leftBehind = false; // Spawned into the world where they stood then.
    };

    struct CuedHandEffect {
        RingCue cue;
        SocketEffect effect;
    };

    // A device the champion's own abilities fire, as Nyx's chains, Makoa's smash and Imani's flame cannon.
    struct SupportDevice {
        int device = 0;
        std::vector<AbilityEffect> effects;
        std::vector<HandAbilityEffect> firstPerson; // On the first-person held model, as AbilityEffects::firstPerson.
        float chargeSeconds = 0;                    // How long it takes to charge fully, 0 for one that isn't charged.
        // By fire mode, in engine units: how far its beams reach along the aim, as Nyx's chains do (r_fChainRange).
        std::vector<float> ranges;
    };

    // How whoever a golden or other special weapon skin kills goes (TgDamageType's death effect): held in the pose they are in
    // under the skin's effect and material, then hidden.
    struct KillLook {
        std::vector<Effects::Placed> systems; // On the body's CSO_COG.
        OverlayMaterials overlay;
        float hiddenAfter = 0; // Seconds. 0 for a skin whose kills die as usual.
    };

    // What bursts where a player stands as a polymorph begins and as it ends.
    struct PolymorphBursts {
        std::vector<Effects::Placed> begins, ends;
    };

    // A see-through material the champion's ultimate lays over them in place of a shield's: Grohk's Tempest
    // (ATgPawn_Grohk::TickOverlays).
    struct UltimateSheen {
        std::string material;     // By object path, lowercase; empty for none.
        float rise = 0, fall = 0; // Seconds from nothing to its most and back.
    };

    struct AbilityEffects {
        // By ability as ChampionMoves::AbilityChains: alternate fire, Q, F and ultimate.
        std::array<std::vector<AbilityEffect>, ChampionMoves::AbilitySlots> bySlot;
        std::array<std::vector<AbilityMark>, ChampionMoves::AbilitySlots> marks;
        // The material laid over the whole champion while an ability fires, by ability as bySlot: a WhileFiring row's effect
        // with a material of its own, as Grohk's Ghost Walk (its device's assembly, FX 6435's MIC_RES_ID).
        std::array<OverlayMaterials, ChampionMoves::AbilitySlots> overlays;
        // By the equip slot whose ring events are the device's: table slots 500, 502 and 998 are equipped at EQP_SUPPORT_2,
        // EQP_SUPPORT_3 and EQP_SUPPORT (12, 14, 18).
        std::map<std::uint8_t, SupportDevice> support;
        // What the champion shows for as long as they live, as the ring around Grover that his healing reaches, and on their
        // dead body too, as Bomb King's glow: rows of their own assemblies in the display groups WhileAlive and AlwaysOn for
        // no slot (TgPawn's FxActivateGroupSelf).
        std::vector<AbilityEffect> alive, always;
        // What the held weapon shows in third person, each when its heldWhen says, on its worn mesh's sockets: on a posed model only.
        std::vector<AbilityEffect> held;
        // What each ability turns on on the first-person held model, by ability as bySlot, on Hands::sockets.
        std::array<std::vector<HandAbilityEffect>, ChampionMoves::AbilitySlots> firstPerson;
        // What their ring events play: the dust as Ruckus lands, the souls that come back to Seris, a teleport's two ends.
        std::vector<CuedEffect> cued;
        std::vector<CuedHandEffect> cuedInHand; // On the first-person held model.
        // What the body shows while its weapon fires, turned to where the shots go: the weapon slot's FireAimed rows of
        // its own assemblies, as the dragon's breath (TgWeaponMeshActor_ImaniDragonInhand.ActivateFireAimed).
        std::vector<AbilityEffect> fireAimed;
        // What the champion plays when hurt (display group TakeHit, TgPawn.PlayGenericTakeHit) and as they die (PawnDied).
        std::vector<AbilityEffect> takeHit, died;
        KillLook kill;
        bool diesPlainly = false; // No weapon skin's kill shows on them (TgPawn_Lazarus.GetDamageTypeOverride).
        // By EPolymorphType less one, as the skins of whose polymorph it is have them (ATgPawn::PlayPolymorphEffects).
        std::array<PolymorphBursts, 2> polymorphs;
        // After showing a hit, the next hit this champion lands shows on its target only this many seconds later
        // (c_fNextTakeHitDisplayDelay: Ruckus 0.1).
        float takeHitDelay = 0.25f;
        // DATA_SET_DEPLOYABLES rows the champion's devices make, to read before their first use.
        std::vector<int> deployables;
        // What the champion's talents leave behind while in use, by talent device: the AlwaysOn systems of the marker its form
        // places, as Evie's Wormhole (TgDeviceForm_Wormhole, c_nWormholeMarkerAsmId).
        std::map<int, std::vector<Effects::Placed>> talentMarkers;
        // The talent device with which their projectiles show their Blast wherever they go off: Sha Lin's Sand Trap, whose
        // TgInvListener_ExplosiveImpalerArrow sets r_bExplosiveImpalerArrow. 0 for none.
        int blastTalent = 0;
        // The talent device with which their projectiles show their TalentBurst in place of their hit, wall and in-air
        // effects: Imani's Pyromania, whose TgDevice_DragonsFire sets TgProj_Pyreball's r_bIsDragonsFire. 0 for none.
        int burstTalent = 0;
        // The champion class's c_fFxScaleSize (Grover 1.4, Evie 0.9): how large the effects that go on anyone, as the glow
        // of an ultimate, are on this one.
        float effectSize = 1;
        // The glow on them while they are healed, as others see it, at their size (TgPawn.PlayHeal3P).
        Effects::Placed healed;
        // The bubble round them while they hold any shield, at their size (TgPawn.UpdateShieldFX).
        Effects::Placed shielded;
        // Whether they shimmer while no crowd control takes hold of them (TgPawn.m_bShouldApplyCCImmuneOverlay).
        bool showsControlImmunity = true;
        UltimateSheen ultimateSheen;
        // On them as their mount arrives, besides what that has on itself (TgPawn.m_MountSummonFX3P).
        Effects::Placed mounted;
        // Where the champion's own assemblies put each origin an effect group names (FXORIGIN_Back, lowercase), on the
        // body's joints: Furia's Inflame wings on her shoulder blades.
        MeshSockets origins;
    };

    // From the game's tables and the sockets of the meshes the rows hang on, behind any model waiting. Asking again does nothing.
    void RequestAbilityEffects(const Look& look, GameFiles::Priority priority = GameFiles::Priority::Normal);
    // Null while being read.
    std::shared_ptr<const AbilityEffects> ReadAbilityEffects(const Look& look);

    // What the game shows on a player while an effect group is on them, from its TARGET_FX_ID at its FX_DISPLAY_GROUP_RES_ID
    // origin: a stun's stars, burning, a curse's stacks, a damage reduction's glow, the glow of an ultimate in use (the
    // while-firing groups whose effect is Character Status UltGlow FX). None for a group with nothing to see.
    struct StatusLook {
        struct System {
            Effects::Placed placed;
            Socket socket = Socket::Centre;
            std::string name;    // The particle system's.
            std::string origin;  // The effect group's display group, lowercase, as AbilityEffects::origins names it, or else its own.
            std::string instead; // Its own, asked only for a champion whose assemblies don't have the group's.
            // Without one it hangs on the pawn itself, no joint of its model, and shows in first person too.
            bool OnPawn() const {
                return origin.empty() || origin == "none";
            }
        };

        std::vector<System> systems;
        // What the game puts in front of the player's own camera instead (TgEmitter_CameraEffect, display group
        // CameraEffect1pOnly), as the dragon of Androxus's ultimate: seen through their own eyes alone.
        std::vector<Effects::Placed> onScreen;
        bool leavesScreenAtOnce = false; // None of that plays out once the group has gone (TgPlayerCamera.RemoveCameraEffect).
        // A material over the whole body while it lasts, as Mal'Damba's Slither, Koga's dash and Grohk's Ghost Walk.
        OverlayMaterials overlay;
        // What kind of status it is, as slowed, rooted or burning, and what it behaves as: Cassie's Disengage is listed as a
        // freeze and only slows. The same for most.
        int category = 0;
        int behavior = 0;
        bool cutsHealing = false; // The healing they take is what it changes first of all.
        bool dazes = false;
        // Whoever it is on sees themselves from behind while it lasts, as one feared does. Not for what a player's own device
        // does to them while in use, whose times are known better (DeviceView::thirdPersonByEffect).
        bool forcesThirdPerson = false;
        bool seenThroughWalls = false; // By every opponent while it lasts, as those Kinessa's scope is on.
        bool resistsControl = false;   // No crowd control takes hold of whoever it is on.
        std::uint8_t locks = 0;        // Which devices whoever it is on can't use (StatusLock).
        bool known = false;            // Read, whether or not it shows anything.
    };

    // Kept loads also hold 1, for the stuns, which the player's own state tells better.
    enum StatusLock : std::uint8_t {
        LocksAbilities = 2, // Silenced: all but the weapon.
        LocksWeapon = 4,    // Disarmed.
        LocksMovement = 8   // Rooted or crippled: the movement abilities.
    };

    // Behind anything the tool is doing. Asking again only brings one read ahead of need forward.
    void RequestStatusLooks(std::span<const int> groups, GameFiles::Priority priority = GameFiles::Priority::Normal);
    // At a champion's AbilityEffects::effectSize, which the systems' CharacterSize parameter takes, and as it shows of someone
    // who wears the look's skins, which can swap the effect for one of their own (DATA_SET_SKIN_FX_XREF). Never null: an
    // unknown one until it is read.
    std::shared_ptr<const StatusLook> ReadStatusLook(int group, float characterSize = 1, const Look& causer = {});
    // StatusLook::seenThroughWalls and StatusLook::forcesThirdPerson alone.
    bool SeenThroughWalls(int group);
    bool ForcesThirdPerson(int group);

    // StatusLook's fields of the same names alone.
    struct StatusKind {
        int behavior = 0;
        bool cutsHealing = false;
        std::uint8_t locks = 0;
        bool resistsControl = false;
    };

    StatusKind KindOfStatus(int group);

    // A camera shake's oscillation (CameraShake): each axis a sine of its amplitude, in degrees or for the HUD in pixels of a
    // stage 1920 wide, at its frequency in radians a second from its starting phase, for `duration` seconds, blended in and
    // out over straight lines.
    struct Oscillator {
        float amplitude = 0, frequency = 0;
        bool randomStart = true; // EOO_OffsetRandom; else from zero.
    };

    struct CameraShake {
        float duration = 0, blendIn = 0.1f, blendOut = 0.2f;
        Oscillator pitch, yaw, roll, fieldOfView;
        Oscillator hudRight, hudDown;
        // One felt around where it starts (m_bRadialShake): in full within innerRadius, then as (1 - the way to
        // outerRadius) to the power of falloff.
        bool radial = false;
        float innerRadius = 0, outerRadius = 0, falloff = 1;
    };

    // The shakes every player's own camera takes: a hit's, by the side it came from in TgPlayerCamera.TakeHit's order (0
    // from the right, each next one 45 degrees further round toward the front: 2 ahead, 4 left, 6 behind), and those of
    // leaving the ground and landing. Then Terminus's (TgPawn_Lazarus): his axe's on whoever it hits, the first in ten
    // seconds and the ones after it; his Shatterfall's slam, on everyone around and on himself; and his own as Reanimate
    // brings him back.
    struct CameraShakes {
        std::array<CameraShake, 8> hits;
        CameraShake jump, land;
        CameraShake axeFirstHit, axeHit, shatterfall, ownShatterfall, revive;
    };

    // Read once; asking again does nothing.
    void RequestCameraShakes();
    // Null while being read.
    std::shared_ptr<const CameraShakes> ReadCameraShakes();

    // What the player's graphics settings decide of all that is read from now on.
    struct Limits {
        int lod = 1;
        Quality::TextureSizing textures{256};
        Quality::TextureSizing hands{512};
        Quality::TextureSizing overlays{256};
        int materialQuality = 0; // PackageObjects::ReadMaterial's.
        bool skyLight = false;   // ChampionLook::Read's.

        bool operator==(const Limits&) const = default;
    };

    // Whether these are others than before: what those had read stays until Release.
    bool SetLimits(const Limits& limits);
    // Forgets everything, and anything still being read is dropped when it arrives.
    void Release();
} // namespace MatchLedger::ChampionAssets
