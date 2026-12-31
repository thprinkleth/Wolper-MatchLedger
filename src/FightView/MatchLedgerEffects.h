#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <variant>
#include <vector>
#include "FightView/MatchLedgerEffectLook.h"
#include "Assets/MatchLedgerGameFiles.h"
#include "Support/MatchLedgerImage.h"
#include "FightView/MatchLedgerMapScene.h"
#include "FightView/MatchLedgerShotFlight.h"
#include "Product/MatchLedgerQuality.h"

// The game's own particle effects (UE3 particle systems), read from the player's game files and played
// back as a pure function of an effect's age: every particle's birth, place, size and colour come
// from its emitter's baked curves and a random number made from the effect's seed and its own index,
// so a picture at any moment is the same however that moment was reached. Engine units and seconds.
namespace MatchLedger::Effects {
    // A particle system by name, numbered for this process. 0 is none.
    using SystemId = int;
    // Any thread.
    SystemId Intern(const std::string& name);
    // The system with particle parameters set by name, as the game's script sets an area's radius on its effects
    // (ParticleSystemComponent.SetFloatParameter): a distribution fed by one takes the value through its own input and
    // output range, where it otherwise takes its constant.
    struct Parameter {
        std::string_view name;
        float value = 0;
    };

    SystemId Intern(const std::string& name, std::span<const Parameter> parameters);
    // The same system as `system` with these parameters set in place of its own, 0 for none. Any thread.
    SystemId WithParameters(SystemId system, std::span<const Parameter> parameters);
    // What a system was interned as, its parameters with it, which interns it again in any run. Empty for none. Any thread.
    std::string NameOf(SystemId system);
    // A picture the game lays on the map's surfaces around a point (a DATA_SET_SPECIAL_FX_DECALS row), as a system of its
    // own (System::decal), which Decals draws. Engine units and seconds.
    struct Decal {
        float width = 0, height = 0, thickness = 0;
        float lifetime = 0;        // 0 for one that shows for as long as its effect goes on.
        float fadeOut = 0;         // How long such a one takes to go once its effect stops.
        bool attached = false;     // With a lifetime: goes along with what carries its effect.
        bool surfaceColor = false; // The surface's own vertex colour counts in its material.
        bool flat = false;         // A flat mesh's stand-in, not cut out of the map: a drop shadow.
        // The row's own material, and its group's for the owner, their team and their opponents, empty for none.
        std::string material, owner, friendly, enemy;
    };

    SystemId InternDecal(const Decal& decal);
    // Whether it is one, which is known before it is read. Any thread.
    bool IsDecal(SystemId system);

    // What a weapon's fire mode shows, by when it shows it, each system with its scale.
    enum class Role : std::uint8_t {
        Flight, // Around a projectile while it flies.
        Impact, // Where a shot stops on the map.
        Hit,    // Where a shot stops on a player.
        Fizzle, // Where a shot runs out without hitting anything or going off.
        InAir,  // Where a projectile that goes off at its range does so.
        Bounce, // On a grenade each time it bounces off fast enough (TgProj_FreeGrenade's ProjectileBounce).
        Fuse,   // On a grenade from when it lands until it goes off (ProjectileLandExplodeTimer).
        Extra,  // Besides the hit or wall effect wherever a projectile goes off (a class's PlayAdditionalHitFX).
        // A projectile's Generic1 wherever it goes off, where its owner's talent asks for it: Sand Trap's blast
        // (TgProj_ImpalerArrow.PlayHitTargetFX while TgPawn_Longbow.r_bExplosiveImpalerArrow).
        Blast,
        // In place of its hit or wall effect where something else set it off (the server's special explosion): Fire Spit's
        // burst as Drogoz's rocket meets it (TgProj_Loogie.HideProjectile's Loogie_Explosion). Or its owner: Bomb King's bombs.
        Detonated,
        // In place of its hit, wall and in-air effects where its owner's talent asks for it, Pyromania's
        // (TgProj_Pyreball's ImaniPyromaniaExplosion while r_bIsDragonsFire), or where it was thrown charged.
        TalentBurst,
        // Besides its Flight on one thrown charged: Azaan's hammer (TgProj_AzaanHammer.m_FxForChargedHammer).
        Charged,
        Tracer, // An instant shot's beam from the muzzle to where it hit.
        Muzzle, // At the muzzle as it fires.
        Loop,   // On the weapon for as long as it keeps firing, as Fernando's flames.
        Screen, // Over the owner's own screen while the weapon's loop runs (a camera system of the loop's row).
        Shadow, // On the floor straight below a projectile while it flies.
        Count
    };

    struct Placed {
        SystemId system = 0;
        float scale = 1;
        bool operator==(const Placed&) const = default;
    };

    // What Blob keeps of one: the system by its name, as its number is this run's alone.
    template<typename Archive, typename Self>
        requires std::same_as<std::remove_const_t<Self>, Placed>
    void BlobFields(Archive& archive, Self& placed) {
        std::string name = NameOf(placed.system);
        archive(name, placed.scale);
        if constexpr (!std::is_const_v<Self>) placed.system = name.empty() ? 0 : Intern(name);
    }

    // A decal that a shot leaves on the surface it stops at (TgSpecialFx.SpawnDecalAt).
    struct ShotMark {
        Role role = Role::Impact; // Of the effect it comes with: Impact, Extra, Detonated or TalentBurst.
        Placed decal;
        float lifetime = 0;
        // The top of its picture points the way the shot went along the surface, or up on a wall, but for a turn at random of
        // at most this many degrees.
        float turnedBy = 180;
        // How far from the weapon it has its size, which grows with the distance. 0 for one size.
        float sizedAt = 0;
        bool operator==(const ShotMark&) const = default;
    };

    struct ShotEffects {
        std::array<std::vector<Placed>, static_cast<std::size_t>(Role::Count)> roles;
        std::vector<ShotMark> marks;
        const std::vector<Placed>& Of(Role role) const {
            return roles[static_cast<std::size_t>(role)];
        }
    };

    struct Vec3 {
        float x = 0, y = 0, z = 0;
        bool operator==(const Vec3&) const = default;
    };

    // Where in the ranges of a random curve its axes lie, each in [0, 1).
    using Numbers = std::array<float, 3>;

    // A baked distribution (FRawDistribution): entries over time, each a value or, for a random one, a low
    // and a high value, or for an extreme one, either. Empty when the game sets it at run time.
    struct Curve {
        static constexpr std::uint8_t EitherRange = 4;
        std::vector<float> values; // Without the table's leading low and high.
        std::uint8_t width = 1;    // 1 or 3.
        std::uint8_t op = 1;       // 1 plain, 2 random between, 3 one end or the other; EitherRange between the ends of one of two ranges.
        float start = 0, scale = 0;
        std::uint8_t lock = 0; // Which axes of a random one go together, as the engine writes it (FRawDistribution::Type).
        bool Present() const {
            return !values.empty();
        }

        // The same at any time and for any numbers.
        bool Constant() const {
            return op == 1 && values.size() == width;
        }

        // Values to an entry.
        std::size_t Chunk() const {
            return static_cast<std::size_t>(width) * (op == 1 ? 1 : op == EitherRange ? 4 : 2);
        }

        // Writes `width` values.
        void At(float time, const Numbers& numbers, float* out) const;
    };

    // How a distribution takes the parameter it is fed by (UDistributionFloatParameterBase): from its input range into its
    // output range, or as it is.
    struct Fed {
        float lowIn = 0, highIn = 1, lowOut = 0, highOut = 1;
        bool direct = false;

        float Of(float value) const {
            if (direct) return value;
            if (highIn <= lowIn) return lowOut;
            return lowOut + (std::clamp(value, lowIn, highIn) - lowIn) * (highOut - lowOut) / (highIn - lowIn);
        }
    };

    enum class Kind : std::uint8_t {
        Sprite,
        Mesh,
        Ribbon, // A strip through the particles in the order they were born.
        Beam    // A strip from the emitter to a target.
    };

    enum class Channel : std::uint8_t {
        Everyone = 0,
        Owner = 1,
        Friendly = 2,
        Enemy = 4
    };

    enum class Blend : std::uint8_t {
        Opaque,
        Masked,
        Translucent,
        Additive
    };

    enum class Facing : std::uint8_t {
        Camera,       // Square, facing the eye.
        Rectangle,    // As Camera, with its own width and height.
        Velocity,     // Stretched along where it moves.
        LockedFacing, // Lying across an axis, as rings on a wall.
        LockedRoll    // Turning about an axis to face the eye.
    };

    struct Burst {
        int count = 0, countLow = -1;
        float time = 0; // Seconds into the loop: one past its end never comes.
    };

    // A module that sets or scales size or colour, in the emitter's order.
    struct Step {
        enum class What : std::uint8_t {
            SizeMultiplyLife,
            SizeScale,
            // Size times value times the particle's speed, each axis then held between lowest and highest where those
            // are above zero (Paladins' ParticleModuleSizeMultiplyVelocity with CapMinSize and CapMaxSize).
            SizeMultiplyVelocity,
            SizeScaleByTime, // Size times value by the seconds it has lived.
            ColorOverLife,
            ColorScaleOverLife,
        } what;
        Curve value, alpha;
        std::array<bool, 3> axes{true, true, true};
        std::array<float, 3> lowest{}, highest{};
        std::optional<Fed> alphaFed; // Its alpha is a parameter's, which Placement::told may set.
    };

    // A value the emitter hands its material for each particle (ParticleModuleParameterDynamic).
    struct DynamicParameter {
        enum class From : std::uint8_t {
            Value,
            VelocityX,
            VelocityY,
            VelocityZ,
            Speed
        } from = From::Value;
        Curve value;
        bool emitterTime = false, spawnOnly = false, scaleVelocity = false;
    };

    struct Emitter {
        Kind kind = Kind::Sprite;
        std::uint8_t channels = 0;         // Channel bits, 0 for everyone.
        std::uint8_t levels = 1;           // The levels of detail it runs at, a bit each from the one up close.
        std::uint32_t number = 0;          // Of the game's emitter, which has another one here for each level that differs.
        int material = -1;                 // In System::materials, -1 for none. A mesh emitter's is its sections' first.
        int mesh = -1;                     // In System::meshes for a mesh emitter.
        std::vector<int> sectionMaterials; // A mesh emitter's material for each section of its mesh, -1 for none.
        EffectLook::Factory factory = EffectLook::Factory::Sprite;
        bool dynamic = false; // It has dynamic parameters; without, the material sees ones.
        std::array<DynamicParameter, 4> dynamicParameters;
        bool blendFrames = false; // Sub-images blend into the next.
        bool endless = false;     // A lifetime of zero or none: a particle lives until the effect stops.
        bool localSpace = false, killOnDeactivate = false, delayFirstLoopOnly = false;
        // Seconds a loop lasts and waits before it, each at most this and at least its low one: drawn once for an effect, or
        // for every loop.
        float duration = 1, durationLow = 1;
        float delay = 0, delayLow = 0;
        bool drawsEachLoop = false;
        int loops = 0; // 0 for ever.
        int framesX = 1, framesY = 1;
        bool randomFrame = false;
        // The one image all its particles show (ParticleModuleSubUVDirect), -1 without: of its size, or of none, which spreads
        // the point at its corner over the whole sprite.
        int onlyFrame = -1;
        bool onlyFramesCorner = false;
        Facing facing = Facing::Camera;
        bool rectangle = false; // Sized by its X and Y; any other sprite is a square of its X.
        // Which of its particles the game draws first (ParticleModuleRequired.SortMode).
        enum class Order : std::uint8_t {
            Born,
            Deepest, // Along where the eye looks.
            Farthest,
            MostLived, // By the share of its life.
            LeastLived
        } order = Order::Born;
        // Where more can be alive than it draws at once (ParticleModuleRequired.MaxDrawCount): how many, the first in that order,
        // 0 for all, or without an order the share of them, evenly.
        int mostDrawn = 0;
        float shareDrawn = 1;
        // A square one mirrors across by a negative X and up and down by a negative Y, else both by its X.
        bool mirrorsBySides = false;
        // What the engine makes of a locked one's axis (FParticleSystemSceneProxy::GetAxisLockValues), in the effect's axes for a
        // local emitter, else the world's. Unturned, one that lies across an axis has its width against the first and its
        // height against the second; one that turns about an axis has it along its width as the first, or down its height as
        // the second, the other zero.
        Vec3 lockUp, lockRight;
        Curve rate, rateScale; // Particles a second over the loop.
        // Where the rate changes over the loop, as an explosion's fire that starts a moment in and dies away: the particles
        // made by each of even steps through its first `madeUntil` seconds, and a second after that. Empty for a steady rate.
        std::vector<float> made;
        float madeUntil = 0;
        float madeAfter = 0;
        float perUnit = 0;          // Particles per unit travelled, 0 for none.
        float perUnitUntil = 1e9f;  // Seconds into a loop from which it makes none by distance.
        bool startsWithOne = false; // A ribbon that lays its first point as it starts to move (bSpawnInitialParticle).
        // What its ParticleModuleSpawnPerUnit does to its own rate: none of it at all (bProcessSpawnRate off), or none while
        // it moves faster than movingSpeed units a second (bIgnoreSpawnRateWhenMoving), as a mount's mane makes its own
        // only standing still. By distance it spawns nothing slower than leastSpeed (MinFrameDistance), nor where what
        // carries it jumps, faster than jumpSpeed (MaxFrameDistance), 0 for none.
        bool ownRate = true, ownRateOnlyStill = false;
        float movingSpeed = 0, leastSpeed = 0, jumpSpeed = 0;
        std::vector<Burst> bursts;
        // Particles made where another emitter's are born, die or meet the map (ParticleModuleEventGenerator and
        // ParticleModuleEventReceiverSpawn), as the glow and streaks on each of Koga's bullet holes and the bubbles where
        // the drops falling over Yagorath's acid pool reach the ground: the events its own particles raise, and those of
        // others it answers with `count` particles each. Events are numbered within the system.
        enum class Moment : std::uint8_t {
            Birth,
            Death,
            Contact
        };

        struct Raised {
            int event = 0;
            Moment moment = Moment::Birth;
        };

        struct Answered {
            int event = 0;
            Moment moment = Moment::Birth;
            Curve count;
            Curve velocityShare; // Of the speed of the particle the event is about, which its own start with. Empty for none.
        };

        std::vector<Raised> raises;
        std::vector<Answered> answers;
        // Its particles meet the map (ParticleModuleCollision), looked for `ahead` times their size before them from `delay`
        // seconds into their life, while the effect is within `within` units of the eye. Each meeting turns them back with
        // `keeps` of their speed, none for Fernando's flames, which stay at the wall. The last of `times` ends them, holds them
        // there or lets them through.
        struct Collision {
            enum class Last : std::uint8_t {
                Ends,
                Holds,
                LetsThrough
            };
            bool on = false;
            bool floorsCount = false; // Only what lies level is one of `times`.
            Last last = Last::Ends;
            float ahead = 0, delay = 0, within = 0;
            Curve times, keeps;
            std::uint32_t sizedBy = 0; // How many of `steps` have made their size by then.
        } collision;
        bool unseen = false; // Nothing of it can be drawn: it is kept for what others make of its particles.
        // Seconds beyond their lives that others may still ask about its particles, which start on them or answer their events.
        float askedFor = 0;
        // Each list has one curve for each module of its kind, added up.
        std::vector<Curve> lifetimes; // Seconds a particle lives.
        std::vector<Curve> startSizes, startRotations, rotationRates;
        Curve startColor, startAlpha, rotationRateLife;
        // Engine units toward the eye that a particle is drawn from where it is, over its life, or as it was born, which grows
        // with an effect whose particles live in the world (ParticleModuleCameraOffset).
        Curve cameraOffset;
        bool cameraOffsetStays = false;
        std::vector<Step> steps;

        // What places a particle as it is born and sets it going, a module each. A local emitter's particles live in the
        // effect's axes, any other's in the world, to which places and speeds are turned.
        struct Location {
            Curve at;
            bool inWorld = false; // Along the world's axes, whatever the emitter's.
        };

        struct Velocity {
            Curve speed;
            Curve radial;         // Away from the emitter.
            bool inWorld = false; // As Location's.
        };

        // To any side at an angle from a direction (ParticleModuleVelocityCone), as Fernando's flames leave his launcher.
        struct VelocityCone {
            Curve speed;
            Curve angle; // Degrees.
            Vec3 about{0, 0, 1};
        };

        // Each axis of what carries the effect's speed times its share (ParticleModuleVelocityInheritParent).
        struct ParentVelocity {
            Curve share;
        };

        // What a sphere and a cylinder have in common (ParticleModuleLocationPrimitiveBase).
        struct Shape {
            Curve startLocation; // Its middle.
            Curve velocityScale; // How many times its way out from the middle a particle goes in a second.
            // The sides of the middle it reaches to.
            std::array<bool, 3> positive{true, true, true}, negative{true, true, true};
            bool surfaceOnly = false, velocity = false;
        };

        struct Sphere {
            Curve radius;
            Shape shape;
        };

        struct Cylinder {
            Curve radius, height;
            Shape shape;
            int axis = 2;
            bool acrossOnly = true;   // A particle's speed has nothing along the axis (RadialVelocity).
            bool turnsMiddle = false; // The middle is taken off its place as it is turned to the world (bAdjustForWorldSpace).
        };

        // In place of where it is so far, on a particle of another emitter alive just then (ParticleModuleLocationEmitter), or
        // where a beam of that ends. With none alive it stays.
        struct OnOther {
            int emitter = -1;        // In System::emitters, -1 for none.
            bool inTurn = false;     // On each in turn, else on any.
            float velocityShare = 0; // Of that particle's speed, which it takes on.
        };

        std::vector<std::variant<Location, Velocity, VelocityCone, ParentVelocity, Sphere, Cylinder, OnOther>> starts; // In the emitter's order.

        // A box that ends the particles outside it, or those that come into it (ParticleModuleKillBox and
        // ParticleModuleKillHeight), as the sparks of a muzzle flash that would fly through the hands.
        struct Bound {
            Vec3 low, high;
            // Its corners are places in the world, or lie about the effect: along the world's axes, or the effect's own with
            // its size.
            enum class In : std::uint8_t {
                World,
                AboutEffect,
                Effect
            } in = In::AboutEffect;
            bool endsInside = false;
        };

        std::vector<Bound> bounds;

        // A point that draws particles to it, faster and faster, or drives them from it (ParticleModuleAttractorPoint), as the
        // marks of a hit run in from the edges of the view.
        struct Attractor {
            Curve at, reach, strength;
            bool byNearness = true; // Its strength goes by how near a particle is, else by the time into the emitter's loop.
            bool inWorld = false;   // Its place and strength are the world's, not the effect's.
        };

        std::vector<Attractor> attractors;
        // In System::emitters, whose particles this one's go along with, each with one of theirs for as long as that lives
        // (ParticleModuleLocationEmitterDirect), as the snow round someone who mounts. -1 for none.
        int follows = -1;

        // Where a particle is over its life in place of all the above (ParticleModuleLocationDirect), in the emitter's axes
        // about where the emitter is now, and what is added to that as it stands: the four corners of Fernando's shield fly
        // out from its middle this way.
        Curve directLocation, directOffset;
        // Its particles stay on the socket of System::onActor, where the placement's target is.
        bool onSocket = false;

        struct Acceleration {
            Curve by;
            // Along the world's axes for a local emitter. For any other it always is, unturned and unscaled, as the engine adds it.
            bool inWorld = false;
        };

        std::vector<Acceleration> accelerations;
        // Velocity over life as a multiplier of each axis, with its integral over relative life sampled at even steps for where
        // a particle has got to. It scales what a steady acceleration has added too: accelerationReach is how far that has
        // carried a particle by each step, per second squared of its life.
        Curve velocityLife;
        bool velocityLifeInWorld = false; // Its axes are the world's, else the effect's.
        std::vector<std::array<float, 3>> velocityLifeIntegral, accelerationReach;
        // Acceleration added over life (ParticleModuleAccelerationOverLifetime), with the speed and the distance it has given
        // by each step of relative life, per second and per second squared of the particle's life: arrows a skin leaves
        // stuck in a wall hang there for half their life, then drop.
        Curve accelerationLife;
        bool accelerationLifeInWorld = false; // As Acceleration::inWorld.
        std::vector<std::array<float, 3>> accelerationLifeSpeed, accelerationLifeReach;

        // What moves a particle round where it is (ParticleModuleOrbit), each value taken at the particle's birth, over its life
        // or both, by its own time or the emitter's.
        struct Orbit {
            struct Part {
                Curve value;
                bool atBirth = true, overLife = false, emitterTime = false;
            };

            Part offset, rotation, rate;
        };

        std::vector<Orbit> orbits; // Each turned by those before it.
        std::vector<Curve> meshRotations, meshRotationRates;
        // Rotation rates over life as multipliers (ParticleModuleRotationRateMultiplyLife and its mesh one), each with its
        // integral as velocityLifeIntegral's, for how far a particle has turned: one whose turning slows to a stop stays turned.
        Curve meshRotationRateLife;
        std::vector<std::array<float, 3>> rotationLifeIntegral, meshRotationLifeIntegral;
        // A rate over life on top of that (ParticleModuleMeshRotationRateOverLife), in turns a second, with its integral.
        Curve meshRotationRateAdded;
        std::vector<std::array<float, 3>> meshRotationAddedIntegral;
        Curve subImage;
        // Sub-images played as a film at this many a second, round and round (ParticleModuleSubUVMovie), from the image
        // movieStart, or from any when that is below zero: the wings of Lillith's bats.
        Curve movieRate;
        int movieStart = 0;
        // One end of a beam (ParticleModuleBeamSource and ParticleModuleBeamTarget).
        struct BeamEnd {
            Curve at;           // In the emitter's axes.
            Curve added;        // Added to that in the world's axes (ParticleModuleBeamModifier).
            bool stays = false; // Where it was as the beam began, wherever the emitter goes since.
            // Which way one drawn as a curve goes there, in the emitter's axes: along their x where it is zero, as far as the
            // strength pulls it.
            Curve tangent;
            Curve strength;
        } beamSource, beamTarget;

        // Where a beam reaches: beamAhead units along the emitter's x axis, its own beamTarget, or where the game says for
        // each effect (Placement::target).
        enum class Reaches : std::uint8_t {
            Ahead,
            Own,
            Given
        } reaches = Reaches::Ahead;

        float beamAhead = 0;
        float beamSpeed = 0;     // Units a second its far end goes out from its source at, 0 for at once.
        Curve taper, taperScale; // Its width along its length when it tapers, one times the other.
        bool tapers = false;
        int beamCount = 1;     // The most beams alive at once: a spawn while that many live is dropped.
        bool alwaysOn = false; // All of its beams stay lit, where one with a rate keeps only one so (bAlwaysOn).
        int beamPieces = 0;    // Pieces one drawn as a curve is made of, 0 for a straight one.
        int sheets = 1;        // Strips turned evenly about the beam's length, the first facing the eye.
        // Points along a beam pushed off its line by `range`, in the emitter's axes, times rangeScale over the beam's life
        // (ParticleModuleBeamNoise): lightning, whose points jump to new places every `lasts` seconds.
        struct Noise {
            int points = 0, fewest = 0; // How many, 0 for none.
            Curve range, rangeScale;
            float lasts = 0; // 0 for as long as the beam.
            // At least this many units lie between two points: a shorter beam has fewer, pushed by shortScale at the share
            // it has of them. 0 for as many whatever its length.
            float each = 0;
            Curve shortScale;
        } noise;
        float tileDistance = 0; // Ribbons and beams: units per repeat of the image along them, 0 for once.
        int trailLimit = 0;     // A ribbon's most particles, 0 for no limit of its own.
        // Which way a ribbon spreads (ETrailsRenderAxisOption): across its way as the eye sees it, or along what was up for the
        // effect as each particle was born, as the thin streaks of swings, or up in the world.
        enum class Spreads : std::uint8_t {
            ToEye,
            ByEffect,
            Upright
        } spreads = Spreads::ToEye;
        // How the meshes of a mesh emitter are turned (FDynamicMeshEmitterData::Render).
        struct MeshTurn {
            enum class By : std::uint8_t {
                Rotation, // As much about each of its axes as a sprite turns, for an emitter without the modules of the next.
                Modules,  // By its mesh rotation modules.
                Way,      // Its x along where it moves.
                Axis,     // Its x along `axis`.
                // The rest turn with the eye, the mesh's own `top` to it where x is given to something else.
                Eye,        // Its x to the eye.
                EyeUpright, // Its x to the eye and its `top` up.
                AxisToEye,  // Its x along `axis`.
                WayToEye    // Its x along where it moves.
            } by = By::Rotation;
            Vec3 axis{1, 0, 0};
            Vec3 top{0, 0, 1};
            bool rolls = false; // Its rotation turns it about its x, not about the way to the eye.
        } meshTurn;
        // Where a material that lays one picture over all of the effect's particles, such as the clouds of Grohk's storm, has
        // its middle, in the effect's axes, and how far from there it reaches (MacroUVPosition and MacroUVRadius).
        Vec3 macroAt;
        float macroRadius = 200;
        // Its colour curves go well below zero: the material reads them as numbers of its own, not as a colour, so it draws in white.
        bool colorIsData = false;
        // Distances from the eye a sprite emitter's particles show between (ParticleModuleRequired's near and far culling): none
        // nearer than nearCull, fading in until nearFade; fading out after farFade, none beyond farCull.
        bool nearCulled = false, farCulled = false;
        float nearCull = 0, nearFade = 0, farFade = 0, farCull = 0;
        bool trimmed = true; // Its sprites are cut to what their material keeps of the image.
    };

    struct Material {
        std::string name;
        int look = -1;          // In System::look's materials, -1 without the game's shaders.
        bool described = false; // The tool described it, so the plain drawing has its blend and image.
        std::string blendName;  // As the tool read it, such as "blend_additive".
        int image = -1;         // In System::images, -1 for a soft round shape.
        Blend blend = Blend::Translucent;
        // The image is a quarter of a round shape that the material mirrors into the whole, as the game's sphere packs.
        bool mirrored = false;
        std::array<float, 3> tint{1, 1, 1}; // The material's own colour, which the particle's multiplies.
    };

    // A mesh an emitter draws, in engine units about its own origin.
    struct Mesh {
        std::vector<MapScene::Vertex> vertices;
        std::vector<std::uint32_t> indices;
        int image = -1; // Its own colour, in System::images, when the emitter's material doesn't replace it.
        float radius = 0;
        struct Section {
            std::uint32_t first = 0, count = 0; // In indices.
            std::string material;               // Its own, lowercase.
        };

        std::vector<Section> sections;
    };

    // The game's images are 256 pixels square or less; every one is made that size for the GPU.
    constexpr unsigned ImageSize = 256;
    struct System {
        std::vector<Emitter> emitters;
        std::vector<Material> materials;
        std::vector<Image> images; // ImageSize square with mips, or none where the game's shaders draw what would show it.
        std::vector<Mesh> meshes;
        std::vector<float> farther;      // How far from the eye each level of detail after the one up close takes over.
        bool keepsStartingLevel = false; // It stays at the level of detail it starts at.
        float longest = 0;               // Seconds a one-off of this system can last, capped.
        // Seconds the game runs it ahead as it starts, so it shows as already going (ParticleSystem.WarmupTime): Barik's
        // shot starts its smoke trail a second in, and a stun its flash, which the second of warm-up brings to the start.
        float warmup = 0;
        // Seconds each of its emitters waits more before a loop, somewhere between the two (DelayLow and Delay).
        float delayLow = 0;
        float delay = 0;
        // A place by a socket of an actor the game names to the effect, along that socket's axes
        // (ParticleModuleLocationBoneSocket): where what Terminus's field takes in lights up on his hand.
        struct OnActor {
            std::string socket; // Lowercase.
            Vec3 beside;
        };

        std::optional<OnActor> onActor;
        bool collides = false; // An emitter's particles meet the map (Emitter::collision).

        // On the effect's axes, what the game takes it to fill wherever its particles are (FixedRelativeBoundingBox).
        struct Box {
            Vec3 low, high;
        };

        std::optional<Box> box;                       // None where the game goes by the particles.
        std::shared_ptr<const EffectLook::Look> look; // The game's shaders for its materials, null when none could be read.
        // A decal, which has no emitters and in `look` one material for each Relation.
        std::optional<Decal> decal;
    };

    // The shading of the system's look that a material is drawn with, -1 for the plain drawing.
    int ShadingOf(const System& system, int material, EffectLook::Factory factory);

    // Reads each system not yet asked for, by default ahead of the other effects waiting, as for a picture that shows it
    // now. Asking sooner for one still waiting brings it forward. Any thread.
    void Request(const ShotEffects& effects, GameFiles::Priority priority = GameFiles::Priority::ShownEffects);
    void Request(std::span<const Placed> systems, GameFiles::Priority priority = GameFiles::Priority::ShownEffects);
    enum class Status {
        Loading,
        Missing, // Not in the game's files, or nothing in it can be drawn.
        Ready
    };

    struct Loaded {
        Status status = Status::Loading;
        std::shared_ptr<const System> system;
        // From the system's name and the same in every run, unlike its SystemId: for seeds that tell systems apart.
        std::uint32_t seed = 0;
    };

    Loaded Read(SystemId id);

    // What the player's graphics settings decide of the systems read from now on.
    struct Limits {
        Quality::TextureSizing textures{512};
        // As the engine's ParticleLODBias: how many levels of detail after the one a system shows up close it is read at.
        int particleLodBias = 0;
        bool decals = true;      // Those of play or drop shadows.
        int materialQuality = 0; // PackageObjects::ReadMaterial's.

        bool operator==(const Limits&) const = default;
    };

    // Whether these are others than before: what those had read stays until Release.
    bool SetLimits(const Limits& limits);
    // Forgets every system, and drops anything still being read when it arrives.
    void Release();

    // Who sees an effect, which picks among emitters made for the shooter, their team and their opponents.
    enum class Relation : std::uint8_t {
        Owner,
        Friendly,
        Enemy
    };

    // Where something stands, where its x points and where its z leans, square to that.
    struct Stand {
        Vec3 at;
        Vec3 forward{1, 0, 0};
        Vec3 up{0, 0, 1};
    };

    // The way that what carries an effect went until now, for what the effect leaves in the world, as Evie's flight trail:
    // where it stood at even steps of the match's clock, so that every picture finds the same places, and stands now.
    struct Way {
        float step = 1;            // Seconds from one stand to the next.
        int countedEvery = 1;      // Steps of the clock after which its length is counted anew: its beginning may be long ago.
        long long first = 0;       // The step of the clock that the first stand is at.
        std::vector<Stand> stands; // At least one, the oldest first.
        float since = 0;           // Seconds from the last stand until now.
        Stand now;
    };

    // How many seconds back a system needs the way of what carries it: as long as what it leaves in the world lives. 0 where
    // it needs none.
    float WayNeeded(const System& system);

    // A Placement's activeFor when nothing stops it: it plays to its own end, as an impact does.
    inline constexpr float PlaysOut = 1e9f;

    // One effect at a moment: where its emitters are and how old it is.
    struct Placement {
        SystemId system = 0;
        // Follows a projectile from its launch when set, else stays at `at` facing along `forward`.
        std::shared_ptr<const ShotFlight::Flight> flight;
        float flightFrom = 0; // Seconds into the flight it started.
        // What carries it, null while that stands still: at an earlier moment the effect stood and faced as `at` and
        // `forward` do now, moved and turned back as far as its carrier has gone since.
        std::shared_ptr<const Way> carriedBy;
        Vec3 at, forward{1, 0, 0};
        Vec3 up{0, 0, 1}; // Where its z leans, square to forward: a camera system turned about the view.
        // Where the beams end that the game gives an end (ReachesTarget), or where System::onActor is. Zero for nowhere yet.
        Vec3 target;
        // What the target is on, for the sparks those beams leave at their end. Null while it stands still.
        std::shared_ptr<const Way> targetBy;
        // Those beams set off along `forward` and bend to the target (TgBeamHelper.EnableTangents).
        bool beamsTurn = false;
        float age = 0;              // Seconds since it started.
        float activeFor = PlaysOut; // Seconds it spawns for: a projectile's until it stops.
        float scale = 1;
        Vec3 stretch{1, 1, 1}; // Each of its axes' share of the scale while it stays at `at`, as an actor's DrawScale3D gives.
        float fade = 1;        // Scales every particle's colour and opacity.
        // What the game sets the parameter of its particles' opacity to while it plays (Fade, Alpha, Intensity): what a shield
        // has left, which its material turns into cracks. 1 for all of it, or where the game sets none.
        float told = 1;
        std::uint32_t seed = 0;
        Relation relation = Relation::Enemy;
        // Drawn over the world, as the engine's foreground group draws a camera lens effect (TgEmitter_CameraEffect).
        bool foreground = false;
        // What plays on the first-person weapon the game draws through that mesh's own lens (TgSpecialFx.AdjustEffectFOV),
        // narrower than the view's: `at` is where the hands show it, and its axes reach this many times as far across the
        // view, square to lensAhead (a unit vector). 1 for anything else.
        float lens = 1;
        Vec3 lensAhead{1, 0, 0};
        bool onHands = false; // On that weapon, which hides only what of it is farther from the eye.
        // How far from the eye it started, for System::keepsStartingLevel. Below zero for unknown, which takes it as it is now.
        float startedAway = -1;
        bool operator==(const Placement&) const = default;
    };

    // What a moment of effects draws, in engine units, for the GPU to face toward the eye. Colours are the particle's
    // own, as the game's shaders take them; FallbackColor gives what the plain drawing paints.
    struct Sprite {
        Vec3 at;
        Vec3 step;                   // How far it went in the game's last frame.
        Vec3 lockUp, lockRight;      // Its emitter's, in the world.
        float width = 0, height = 0; // Below zero for a mirrored one.
        float rotation = 0;          // Clockwise as the eye sees it, in radians.
        std::array<float, 4> color{}, dynamic{1, 1, 1, 1};
        std::uint16_t frame = 0, nextFrame = 0; // Of the image's framesX by framesY.
        float frameBlend = 0;                   // How far toward nextFrame.
        Facing facing = Facing::Camera;
    };

    struct StripPoint {
        Vec3 at;
        float halfWidth = 0, u = 0; // The engine takes a particle's size for what its strip reaches to each side.
        std::array<float, 4> color{}, dynamic{1, 1, 1, 1};
        Vec3 up; // To its sides (Emitter::Spreads), zero where that is across its way as the eye sees it.
    };

    struct MeshParticle {
        float transform[3][4]{}; // Engine units, rows.
        std::array<float, 4> color{}, dynamic{1, 1, 1, 1};
    };

    std::array<float, 4> FallbackColor(const System& system, const Emitter& emitter, std::array<float, 4> color);

    // Where a particle is and how fast it goes, in its emitter's own space: the effect's axes for a local one, else the world.
    struct Motion {
        Vec3 at;
        Vec3 velocity;
    };

    // How a particle sets off: where its emitter's modules put it, what pulls it, and its random numbers from there on.
    struct Start {
        Motion motion;
        Vec3 pull;
        std::uint32_t random = 0;
    };

    // A particle an emitter has made.
    struct Birth {
        std::uint32_t index = 0; // Tells it from the emitter's others, the same at every moment.
        float born = 0;          // Seconds into the effect.
        float loopTime = 0;      // Seconds into the emitter's loop.
        float life = 0;          // Seconds it lives.
        // How the event that made it says it starts, without one at the emitter and at rest.
        std::optional<Motion> from;
        int leader = -1; // Which one of the emitter's that its own follows it goes along with, -1 for none.
        // Its meetings with the map, in Frame::Made::meetings, and the seconds into its life at which one of them ends it.
        std::uint32_t firstMeeting = 0, meetings = 0;
        std::optional<float> ends;
        std::optional<Start> start; // Of one that KeptParticles holds.

        float DiesAt() const {
            return born + ends.value_or(life);
        }
    };

    // What meeting the map does to a particle: from there on it goes its own way, `off` it, and `push` faster than on it since
    // that had carried a speed of one as far as `since`; or it lies at `off` for good. In its emitter's space.
    struct Meeting {
        float at = 0; // Seconds into its life.
        Vec3 point;   // What it met, in the world.
        bool lies = false;
        Vec3 off, push, since;
    };

    // Everything one emitter of one effect draws, which the GPU draws together.
    struct Batch {
        const System* system = nullptr;
        int emitter = 0;
        Vec3 origin;                        // For ordering batches by distance.
        std::uint32_t first = 0, count = 0; // In sprites, strip points or meshes, by the emitter's kind.
        std::array<float, 3> ambient{};     // The map's light where the effect is, which lit materials take; zero leaves them dark.
        // Its emitter's macroAt, in the world, and macroRadius.
        Vec3 macroAt;
        float macroRadius = 0;
    };

    struct Frame {
        std::vector<Batch> batches;
        std::vector<Sprite> sprites;
        std::vector<StripPoint> points;
        std::vector<MeshParticle> meshes;

        // The particles of each emitter of the effect being worked out, for those that have been asked for.
        struct Made {
            bool known = false;
            bool full = false; // There may have been more of them, of which the newest are here.
            std::vector<Birth> births;
            std::vector<Meeting> meetings;
        };

        std::vector<Made> made;

        // The sprites of an emitter that is being put in its order: what each goes by, and room to lay them out anew.
        struct Placing {
            float key = 0;
            std::uint32_t sprite = 0;
        };

        std::vector<Placing> placing;
        std::vector<Sprite> placed;

        void Clear() {
            batches.clear();
            sprites.clear();
            points.clear();
            meshes.clear();
        }
    };

    struct Eye {
        Vec3 at;
        Vec3 ahead{1, 0, 0};
    };

    // The particles of effects that stay where they are, made a moment ahead for the pictures to come, and the meetings with
    // the map of those that moving effects leave in the world. Several threads may use it at once.
    class KeptParticles {
    public:
        // A particle that a moving effect left behind, with all its meetings.
        struct Left {
            std::uint32_t emitter = 0;
            Birth birth;
            std::vector<Meeting> meetings;
        };

        struct Kept {
            std::atomic<bool> taken = false;
            const System* system = nullptr;
            int level = 0; // Of detail.
            Placement placement;
            const ShotFlight::Collision* world = nullptr;
            std::uint64_t meeting = 0; // The emitters whose particles met it, a bit each.
            float from = 0, until = 0; // The ages that `made` holds for.
            bool cantKeep = false;     // An effect whose particles have to be made anew each time.
            std::vector<Frame::Made> made;
            std::vector<Left> left, leftBefore; // Of this picture and of the one before.
        };

        struct GiveBack {
            void operator()(Kept* kept) const {
                kept->taken.store(false, std::memory_order_release);
            }
        };

        // An effect's place in here for as long as it is held; none while another has it, or for one that moves and meets no map.
        std::unique_ptr<Kept, GiveBack> Take(const System& system, const Placement& placement);
        void Clear();

    private:
        std::vector<Kept> kept_ = std::vector<Kept>(2048);
    };

    // Adds what the effect shows at its age to an eye there, or without one all it has, turned to nothing and meeting no map.
    // The system must stay alive while the frame is used.
    void Simulate(const System& system, const Placement& placement, const Eye* eye, Frame& frame, KeptParticles* kept = nullptr);

    // A box along the world's axes.
    struct Bounds {
        Vec3 center, half;
    };

    // Round the system's box: while that is out of the picture the game draws none of the effect, not even a trail in full view.
    std::optional<Bounds> BoundsOf(const System& system, const Placement& placement);
    // Whether it has anything that only its owner sees, who is shown one side or the other of it without.
    bool HasOwnersSide(const System& system);
    // Whether an effect of this system is over at this age, having stopped spawning after activeFor.
    bool Over(const System& system, float age, float activeFor);
    // Whether every effect of it comes to an end with nothing to stop it.
    bool RunsOut(const System& system);
    // Whether it has a beam that shows only between the effect and Placement::target.
    bool ReachesTarget(const System& system);
} // namespace MatchLedger::Effects
