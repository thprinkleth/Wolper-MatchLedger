#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>
#include "Assets/MatchLedgerChampionAssets.h"
#include "Assets/MatchLedgerChampionLook.h"
#include "FightView/MatchLedgerEffects.h"
#include "Model/MatchLedgerModel.h"
#include "ext/imgui/imgui.h"

// Fights on the real map: the map's geometry, each player's champion, or a capsule for one whose
// model isn't ready, and their shots and where those stopped, drawn into a texture the page shows. Positions are in engine units.
namespace MatchLedger::FightView {
    // The widest field of view the game's settings allow, which every camera here uses but a free one set narrower. Like
    // the game's (LocalPlayer's AspectRatio_MaintainXFOV), it is the angle from the view's left edge to its right in
    // degrees, whatever the view's shape.
    constexpr float GameFieldOfView = 120;
    // As wide as it gets by about three times as far away as what is sharp.
    constexpr float UsualBlurRadius = 0.024f;
    constexpr float UsualBlurRise = 1 / 0.7f;

    // What a photo's settings do to the finished picture. As it stands it changes nothing.
    struct Grade {
        float exposure = 0; // Stops: twice the light for each one up.
        // These three from -1 to 1.
        float contrast = 0;
        float saturation = 0;
        float warmth = 0;
        float vignette = 0; // How much darker the corners are, 0 to 1.
        bool operator==(const Grade&) const = default;
    };

    // The black fog around the eye of whoever is blinded (TgMidnightFogVolumeDensityInfo). As it stands there is none.
    struct Darkness {
        float from = 0;    // Engine units from the eye.
        float density = 0; // Each unit past that leaves e^-density of the light.
        bool operator==(const Darkness&) const = default;
    };

    struct Camera {
        Position target;
        float yaw = 0.6f, pitch = 0.85f; // Radians. Pitch is the height of the eye over the target.
        float distance = 3000;
        // Made by ThroughEyes: the eye is at target and looks along yaw and pitch.
        bool firstPerson = false;
        // Degrees from the view's left edge to its right.
        float fieldOfView = GameFieldOfView;
        // The view's width over its height. What the game's camera lays over the view is placed by it.
        float aspect = 1.77778f;
        float roll = 0; // Radians about the view, as a camera shake tilts it. Through eyes only.
        // How far every pixel goes towards its own grey, 0 to 1, as TgPlayerController.SetDesaturation does while dead.
        float desaturation = 0;
        // Engine units from the eye to what stays sharp, as through a wide-open lens: nearer and farther blur. 0 keeps all of it sharp.
        float focus = 0;
        // How far open that lens is, 0 to 1: the blur grows with it, and 0 keeps all of it sharp.
        float aperture = 1;
        // The widest that blur gets, as a share of the picture's height.
        float blurRadius = UsualBlurRadius;
        // How soon past what stays sharp it gets that wide.
        float blurRise = UsualBlurRise;
        Darkness darkness;
        Grade grade;
        // Also hands back the finished picture with only the models showing (Frame::models), to lay over what is drawn on it.
        bool modelsApart = false;
        // What marks things out besides their own look: the outlines and the plain marker of a deployable with nothing of its
        // own to show.
        bool outlines = true;
        bool rings = true; // At the feet of players.
        // The team that sees the map's team-coloured meshes in their friendly colours, 0 for the colours the map gives them.
        int viewersTeam = 0;
        bool operator==(const Camera&) const = default;
    };

    // What an ability does to the look of a whole model, in linear light. As it stands it changes nothing.
    struct Glow {
        std::array<float, 3> added{};       // Light added all over, as the game material's selection colour.
        float ramp = 1;                     // Times the material's own glow, as its fx_glowramp.
        std::array<float, 3> tint{1, 1, 1}; // Times the diffuse image.
        std::array<float, 3> rim{1, 1, 1};  // Times the material's rim light.
        bool operator==(const Glow&) const = default;
    };

    // The game's stealth material (mat_stealth) in place of every material a stealthed player wears and holds: see-through,
    // tinted towards its edges and bending what is behind it. Its friend instance for the player's own eyes and team, its
    // enemy instance for the other team (TgPawn.ActivateClientStealthFx).
    enum class StealthLook : std::uint8_t {
        None,
        Friend,
        Enemy
    };

    struct Stealth {
        StealthLook look = StealthLook::None;
        float clock = 0; // Seconds, which keep what is behind shivering.
        // A pulse of stealth leaves the first-person weapon as it is (STEALTH_TYPE_PULSED).
        bool keepsWeapon = false;
        // How much of the material shows, as the enemy instance's SCAL_Visible: from a quarter at the edge of the eyes' soft
        // reveal distance to all of it at their eye (TgPawn::IsStealthed).
        float visible = 1;
        bool operator==(const Stealth&) const = default;
    };

    // A material the game lays over a whole model in place of every one of its own (ChampionAssets::OverlayLook), as Mal'Damba's
    // Slither and his serpent's ethereal skin: its game shader where the look has one, blended as the material says, and
    // otherwise a see-through glow of its colour, brightest at the model's edges. The body and what it holds take it.
    struct Overlay {
        std::shared_ptr<const ChampionLook::Look> look;
        std::array<float, 3> glow{}; // Linear light. All 0 draws no overlay.
        float clock = 0;             // Seconds, which move the view's own glow.
        float age = 0;               // Seconds since it was laid on, which move a time-varying material (ChampionLook::Material::aging).
        std::vector<ChampionLook::Setting> settings;
        bool Any() const {
            return look || glow != std::array<float, 3>{};
        }

        bool operator==(const Overlay&) const = default;
    };

    // A see-through material the game lays over a player's own ones, as on everyone with a shield (TgPawn's OverlayMaterials).
    struct Sheen {
        std::shared_ptr<const ChampionLook::Look> body, weapon; // Null for none.
        float strength = 1;                                     // 0 to 1.
        std::string_view share = "fade";                        // The scalar of theirs the strength goes into.
        bool operator==(const Sheen&) const = default;
    };

    // A light an ability or a shot puts in the world. Each model takes the few that reach it most strongly.
    struct PointLight {
        Position where;
        float reach = 0;              // Engine units. Nothing past it.
        std::array<float, 3> color{}; // Linear light.
        float falloff = 2;            // The engine's exponent: (1 - (distance / reach)^2)^falloff.
        bool operator==(const PointLight&) const = default;
    };

    // The light a thing's outline adds around its whole shape, in linear light, with nothing hiding any of it: a soft glow on the
    // walls it stands behind and on what stands before it (the game's TgSilhouetteComponent). It never falls on an outlined
    // thing, which one that gives no light is outlined for: the body of the player whose view it is.
    using Outline = std::array<float, 3>;

    // The light a pawn stands in: its light environment looks for it now and then, and until the next look fades from what it
    // found the time before to what it found last.
    struct LightFade {
        Position from, to;
        float share = 1; // Of the light at `to`.
        bool operator==(const LightFade&) const = default;
    };

    struct Actor {
        Position where;           // The middle of the player, as the game places them.
        float yaw = 0, pitch = 0; // Degrees.
        ImU32 color = 0;          // Its ring's, and the capsule's.
        // Who they are and how they stand. A capsule shows while the pose has no layers and
        // while the look's model isn't ready to draw.
        ChampionAssets::Look look;
        ChampionModel::Pose pose;
        std::optional<Outline> outline; // Round the body and what they hold and ride.
        bool ring = true;               // At their feet.
        // What the actor's body and pose's clips are when not the model's own: an ultimate form's body, or an emote's or mount's clips.
        std::shared_ptr<const ChampionModel::Body> body;
        std::shared_ptr<const ChampionModel::Clips> clips;
        // What they ride and how it stands, null on foot. The two show once both are on the graphics card.
        std::shared_ptr<const ChampionAssets::Mount> mount;
        ChampionModel::Pose mountPose;
        bool riderHidden = false; // Only the mount shows, as where the game's camera is pushed into its rider.
        int player = 0;           // Only for the caller to find them by; not drawn.
        Glow glow;                // On the body, and on what they hold and ride.
        Stealth stealth;
        Overlay overlay; // Not with stealth, which takes its place.
        Sheen sheen;     // Not with stealth either.
        // Lit as a pawn whose light environment makes no harmonics light (bSynthesizeSHLight off, as the payload's): the
        // engine gives what is left of the light all round as a sky light, which changes only from up to down.
        bool skyLight = false;
        bool thrown = false;          // A projectile, lit as one (MapLight::Receiver::Thrown), which casts no shadow.
        std::optional<LightFade> lit; // Without, the light where it stands.
        // Degrees its mesh is turned besides its yaw, as a bomb that lies against a wall. A player stands upright.
        float meshPitch = 0;
        float meshRoll = 0;
        // The material parameters the game's scripts set on their meshes as they go, as Vivian's gun shows the rounds left.
        // Only sections drawn with the game's own shaders show them.
        ChampionLook::MeshSettings settings;
        bool operator==(const Actor&) const = default;
    };

    // A shot's model at this moment, drawn once read.
    struct ShotShape {
        Position from, to;
        ImU32 color = 0; // Of a model with no colours of its own.
        // A projectile row whose model is drawn at `to` facing away from `from`.
        int projectile = 0;
        // A ShotStyle::chain whose model has its far end at `to` and runs back to `from`, no longer than they are apart.
        int chain = 0;
        float age = 0;              // Seconds since a projectile left, which turns one whose model spins.
        int projectileAssembly = 0; // As ShotStyle's: the projectile's model as the shooter's skin swaps it.
        std::optional<Outline> outline;
        bool operator==(const ShotShape&) const = default;
    };

    // A deployable or pet at this moment, in its mesh's place: a body solid in its own images, a barrier see-through in the
    // team's colour as strong as its health, and with neither a plain marker.
    struct Piece {
        std::shared_ptr<const ChampionAssets::PieceMesh> body, barrier;
        Position where;                     // The mesh's origin.
        float yaw = 0, pitch = 0, roll = 0; // Degrees, as the engine turns a mesh.
        float scale = 1;
        ImU32 color = 0;
        float strength = 1;             // 0 to 1.
        std::optional<Outline> outline; // Round the body alone.
        float tall = 1;                 // Its own height's share, as a wall rising out of the ground.
        bool operator==(const Piece&) const = default;
    };

    // A shield a player holds: a see-through sphere round them in the team's colour, as strong as the shield.
    struct Bubble {
        Position center;
        float radius = 0; // Engine units.
        ImU32 color = 0;
        float strength = 1; // 0 to 1.
        bool operator==(const Bubble&) const = default;
    };

    // Whose hands and what they hold to draw over a first-person view, and how they stand.
    struct Hands {
        ChampionAssets::Look look;
        ChampionModel::Pose pose;
        Glow glow;
        Stealth stealth;
        Overlay overlay;                     // As an actor's.
        ChampionLook::MeshSettings settings; // As an actor's, the body's being the arms'.
        float fieldOfView = 0;               // Their own lens, degrees across; 0 for the model's usual one.
        float lowered = 0;                   // Tipped down out of sight as they are put away, 0 to 1 for gone.
        bool showOnDemand = false;           // Their on-demand sections show (ChampionModel::ShownOnDemand).
        // The game lights the first-person meshes with the light environment of whoever holds them. Without, the light at the eye.
        std::optional<LightFade> lit;
        bool operator==(const Hands&) const = default;
    };

    // A capture point's state, for the meshes on it the game recolours as it is taken (TgStaticMeshActor_CapturePoint).
    struct PointState {
        Position where;    // The point's place.
        int status = 0;    // 0 nobody's, 1 the viewing team's, 2 the other team's.
        float percent = 0; // 0 to 1.
        bool operator==(const PointState&) const = default;
    };

    // Where the map's script has one of its InterpActors at a moment, by the actor's level and export, as MapScript::PosesAt
    // gives it: hidden, or moved from where its level puts it by a turn and a move in game units (rows of x, y and z).
    struct MoverState {
        std::string level;
        std::size_t exportIndex = 0;
        bool hidden = false;
        std::array<float, 12> moved{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
        bool operator==(const MoverState&) const = default;
    };

    // Two places on a player, and whether the map hides them from the eye is asked of the graphics card.
    struct Sight {
        int player = 0;
        Position head, chest;
        bool operator==(const Sight&) const = default;
    };

    enum class Status {
        Loading,
        Failed,
        Ready
    };

    struct Frame {
        Status status = Status::Loading;
        ImTextureID texture = ImTextureID_Invalid;
        // With Camera::modelsApart: the same picture, see-through but where a model shows. Invalid otherwise.
        ImTextureID models = ImTextureID_Invalid;
        std::string error;
        // While the map asked for and the champions the picture shows aren't all there yet, and for a moment
        // once they are: how much of it has loaded, 0 to 1, never less than last frame. Opacity 0 means no bar.
        float loaded = 0, loadedOpacity = 0;
        // What loads now, in a few plain words, as "Building the map". Never null.
        const char* loading = "";
    };

    // Whether this renderer can draw the view: Direct3D 11 only.
    bool Supported();
    // Why the game's look can't be shown for the map in view. Empty when nothing is wrong.
    // On the presentation thread.
    const std::string& GameLookProblem();
    // Whether to hand Draw a new picture this frame, at most once per monitor refresh.
    bool NewPictureDue();
    // Call while the menu builds, on the presentation thread. Redraws when anything
    // passed in has changed, and the texture shows in this same frame. A new size
    // recreates the render targets, so don't animate it. Hands show once they are read and whole.
    // The plain map is only read when the game's look is off or can't be shown. Effects whose systems aren't read yet draw nothing.
    // Models are lit by the map's own light where they stand, which shows once it is read, and by the lights given.
    // Capture points not given show their meshes as nobody's, and movers not given stand where their level puts them.
    // Materials that move with the time, as water and glows do, show the clock's moment in seconds.
    Frame Draw(const std::string& map, double clock, const Camera& camera, std::span<const Actor> actors, std::span<const ShotShape> shots, std::span<const Piece> pieces, std::span<const Bubble> bubbles, std::span<const Effects::Placement> effects, ImVec2 size, ImU32 background, const Hands* hands = nullptr, std::span<const Sight> sights = {}, std::span<const PointLight> lights = {},
               std::span<const PointState> points = {}, std::span<const MoverState> movers = {});
    // Draws the solid map of the picture that the next Draw is given, while the crew still works out the rest of it. Draw
    // starts over where it is given another clock, view or background. Presentation thread. Nothing in a browser, where
    // the shadows' pass would break the map's in two.
    void DrawMapAhead(const std::string& map, double clock, const Camera& camera, ImU32 background, std::span<const PointState> points, std::span<const MoverState> movers);
    // Has the crew work out what the effects of the picture that the next Draw is given show. Draw starts over where it is
    // given others or another view. Presentation thread.
    void SimulateAhead(const std::string& map, double clock, const Camera& camera, std::span<const Effects::Placement> effects, bool hands);
    // Whether the map left a player asked about in a Sight in view, head or chest, in the newest picture the graphics card has
    // answered for. That is a frame or a few behind, and none until an answer comes. Nothing ever waits for one. Presentation thread.
    std::optional<bool> CanBeSeen(int player);
    // Drops every answer, given and still to come, for a view that has just cut to somewhere else. Presentation thread.
    void ForgetSights();
    // A view that has to be there at a moment's notice: the map at its size, the players' models
    // and whose hands may be looked through.
    struct Readied {
        std::string map;
        int width = 0, height = 0;
        std::vector<ChampionAssets::Look> models, hands;
        bool operator==(const Readied&) const = default;
    };

    // Loads it a little per presented frame, with no stand-in map, and holds it past the idle
    // release, so that the first picture drawn has nothing left to do. Draw still goes first: while
    // a picture is on screen this waits. Nothing asked for, as with no map, leaves everything to
    // the idle release. Presentation thread.
    void KeepReady(Readied wanted);
    // Puts bodies on the graphics card before any actor wears or rides them: made when first seen, a player would be a capsule
    // until it is there, for much of the second or two that what a polymorph turns them into shows. A little each call.
    // Presentation thread.
    void UploadAhead(std::span<const std::shared_ptr<const ChampionModel::Body>> bodies);
    // Lets go of the champions, effects and models read so far, for another match's to take their place. The map
    // stays while it is the one drawn, and what is kept ready is read again. Presentation thread.
    void ReleaseMatch();
    // Where a world position lands inside a view of this size, unless behind the camera.
    std::optional<ImVec2> Project(const Camera& camera, ImVec2 size, const Position& where);
    // Where the camera's eye is, in engine units.
    Position EyeOf(const Camera& camera);
    // A camera that sees what a player sees, from their eyes and along their aim in degrees.
    Camera ThroughEyes(const Position& eye, float yaw, float pitch);
    // Turns a view made by ThroughEyes where it is, by degrees.
    void Turn(Camera& camera, float yaw, float pitch, float roll);
    void Orbit(Camera& camera, float deltaX, float deltaY);
    // Turns the view on the spot, as looking around does.
    void Look(Camera& camera, float deltaX, float deltaY);
    // Forward and right follow the heading level with the ground; up changes height.
    void Fly(Camera& camera, float forward, float right, float up, float units);
    void Pan(Camera& camera, float deltaX, float deltaY, float viewWidth);
    void Zoom(Camera& camera, float wheel);
    // How far back the camera goes for this many engine units to fill the middle third of a view of this width over height,
    // across and up.
    float FitDistance(double span, float aspect);
    // Each presented frame: lets go of the map and models once the view has gone unused for a while,
    // and works on what KeepReady was asked for.
    void OnPresent();
} // namespace MatchLedger::FightView
