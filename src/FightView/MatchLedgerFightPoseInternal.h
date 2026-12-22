#pragma once

#include <array>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "FightView/MatchLedgerFightPose.h"
#include "Support/MatchLedgerMath.h"

namespace MatchLedger::FightPose::Detail {

    using ChampionModel::Clips;
    using ChampionModel::Pose;
    using ChampionMoves::Moves;
    using ChampionMoves::Stance;

    // How much of the pose is running rather than standing.
    inline constexpr float StillSpeed = 40.0f;
    // A fall shorter than this is a step down a stair or a bump, which a jump clip would make twitch.
    inline constexpr float ShortestFall = 0.2f;
    inline constexpr float FadeSeconds = 0.1f;
    // A layer this faint moves nothing by a pixel, and the pose holds only so many.
    inline constexpr float FaintestLayer = 0.005f;
    // The movement ability slot: its index in AbilityChains.
    inline constexpr int MovementAbility = 2;

    inline float Looped(float seconds, float time) {
        return seconds > 0 ? time - seconds * std::floor(time / seconds) : 0;
    }

    inline float Eased(float from, float to, float value) {
        return Math::Smoothstep(std::clamp((value - from) / (to - from), 0.0f, 1.0f));
    }

    // How much of a blend over some seconds has happened after `into` of them. A blend of no length is at once.
    inline float Blended(float seconds, float into) {
        return seconds > 0 ? Eased(0, seconds, into) : into >= 0 ? 1.0f : 0.0f;
    }

    inline bool Falling(const TrackRecord& point) {
        return (point.flags & TrackFalling) != 0;
    }

    // EPhysics::PHYS_Custom, as Koga's wall climb.
    inline bool Climbing(const TrackRecord& point) {
        constexpr std::uint32_t Custom = 14;
        return ((point.flags >> TrackPhysicsShift) & TrackPhysicsMask) == Custom;
    }

    inline bool Polymorphed(const TrackRecord& point) {
        return ((point.flags >> TrackPolymorphShift) & TrackPolymorphMask) != 0;
    }

    inline float SecondsOf(const Clips& clips, int clip) {
        return clips.all[clip].seconds;
    }

    inline void AddLooped(Pose& pose, const Clips& clips, int clip, float time, float weight = 1, int additiveTo = -1) {
        pose.Add({clip, Looped(SecondsOf(clips, clip), time), weight, -1, additiveTo});
    }

    // The tree picks Koga's claws and Strix's pistol while the device in this slot is firing.
    inline const Stance& StanceAt(const Moves& moves, const TrackRecord& point) {
        return (point.flags & TrackActiveQ) && moves.swapped.run[0] >= 0 ? moves.swapped : moves.stance;
    }

    struct NeighbouringRuns {
        int first = 0;
        int second = 0;
        float toSecond = 0;
    };

    inline NeighbouringRuns RunsToward(float direction) {
        const float turns = Looped(ChampionMoves::RunDirections, direction / (360.0f / ChampionMoves::RunDirections));
        const int first = static_cast<int>(turns) % ChampionMoves::RunDirections;
        return {first, (first + 1) % ChampionMoves::RunDirections, turns - std::floor(turns)};
    }

    struct Motion {
        float speed = 0;     // Units a second along the floor.
        float direction = 0; // Degrees clockwise from where the player faces.
        float climb = 0;     // Units a second upward.
        float turn = 0;      // Degrees a second clockwise.
    };

    struct FallSpan {
        float start = 0, end = FLT_MAX;
        bool Long() const {
            return end - start >= ShortestFall;
        }
    };

    struct Burst {
        float first = 0, last = 0;
        float start = 0;         // Where the clip started over.
        float stopped = FLT_MAX; // When the weapon stopped after its last shot, where the recording says.
        float refire = 0;        // The refire time the weapon's Start carried as the clip started over, 0 where none did.
        float Since() const {
            return start;
        }
    };

    struct ToggleState {
        bool on = false;
        float since = FLT_MAX;
        float from = FLT_MAX, until = -FLT_MAX; // The newest stretch they were on.
        bool reached = true;                    // Off again before the clip in was over, the toggled stance never showed.
        bool snapped = false;                   // Switched off at once, with no clip back.
        // How long the recording says the way in and out took, 0 where it doesn't: the game fits the clips to them
        // (TgAnimNodeToggleWithTransition.StartTransition takes the transition's total time).
        float wayIn = 0, wayOut = 0;
        bool OnAt(float moment) const {
            return moment >= from && moment < until;
        }
    };

    struct Action {
        std::optional<Burst> burst;
        int clip = -1;
        float ends = -FLT_MAX;
        float rate = 1, blendOut = 0;
        bool loops = false;
    };

    // A play of a fire clip from its start, at a rate, until it ended or the next play took over.
    struct FirePlay {
        int clip = -1;
        float start = 0, ends = 0;
        float rate = 1, seconds = 0; // Seconds is one pass of the clip at that rate.
        bool loops = false;
    };

    // How far a device's charge had got when its shot went, as a share of a full one: from its newest ToggleOn to the
    // release that switched the toggles off by then. None for a shot of no charge.

    struct ReloadEvent {
        float at = 0, length = 0;
        int ammo = -1, part = 0;
    };

    // The newest at the clock: the weapon's Reload event, which the server flashes with the reload's length (cards
    // and items counted), or in files without events the point flagged with one, up to a tenth of a second late.

    struct ReloadState {
        bool toggled = false, moving = false;
        float direction = 0; // Degrees clockwise from where the player faces.
        int mode = 0;
        unsigned inUse = 0; // As AbilitiesInUse at the reload's start.
        float longer = 0;   // Seconds over the event's length, where it carries one.
    };

    // The tree's clip for a reload: the first whose conditions all hold, and of a direction node's the one nearest
    // the way the player runs. The stance's own, as names found it, where the tree has none.

    struct ReloadShown {
        int clip = -1;
        float time = 0, weight = 0, began = 0;
    };

    // The reload's clip and its rate: in the time the game gave the reload, where the tree fits it to that
    // (TgAnimNodeFitToDuration, or the slot's own fit), and at its own rate otherwise. None for a reload with no clip.

    struct ChainClip {
        int clip = -1;
        float time = 0, weight = 0, began = 0;
        int ability = -1;     // Its place in the chains: alternate fire, Q, F, ultimate.
        bool support = false; // The support device's shot instead, over the upper body as a weapon's.
        int deviceSlot = -1;  // One of the champion's own slots instead, its place in Moves::deviceSlots.
        // The chain's shot clip over it, from the device's newest shot (AbilityClips::fire), -1 for none.
        int shot = -1;
        float shotTime = 0, shotWeight = 0;
        // What the slot showed before this play took it over, which the slot node blends from as this one blends in: Imani's
        // swap into frost under the Frost Bomb thrown 0.25 s into it. -1 for none.
        int under = -1;
        float underTime = 0, underWeight = 0;
        Use use; // What the clip is of.
        // A weapon shot the chain's shot clip plays for instead.
        bool TakesShot(float at) const {
            return shot >= 0 && at >= use.start && at <= use.end;
        }

        void AddTo(Pose& pose, int startJoint = -1) const {
            pose.Add({clip, time, weight, startJoint});
            if (shot >= 0 && shotWeight > 0) pose.Add({shot, shotTime, shotWeight, startJoint});
        }
    };

    // The newest shot in a use of an ability's device, as a ShotRecord's slot is its equip slot, or of the weapon: the tree
    // plays the ability's branch over the weapon too while the ability is in use, as Sha Lin's bow shoots from where she
    // stands planted in Rain of Fire.

    struct AbilityPlay {
        Use use;
        ChampionMoves::AbilityClips chain;
    };

    struct DroneLife {
        std::int32_t id = 0;
        float spawned = 0, gone = FLT_MAX;
    };

    // The drones the latest ultimate fired by a moment put out: the deployables of the player's that the lists name new
    // soon after, the first the left one (TgDeploy_ChurchillTurret.StartDeploy).

    // Defined in MatchLedgerFightPose.cpp
    const ChampionMoves::PostureStance* TreePosture(std::span<const ChampionMoves::PostureStance> postures, const TrackRecord& point);
    void AddPostureChange(Pose& pose, const Clips& clips, std::span<const ChampionMoves::PostureStance> postures, std::span<const TrackRecord> points, int index, float clock, const Stance* stance = nullptr);
    Motion MotionAt(std::span<const TrackRecord> points, int index, float clock, float yaw);
    float TravelledAt(const Track& track, int index, float clock);
    float RunShare(float speed);
    float RunPhase(const Clips& clips, const Stance& stance, float travelled);
    FallSpan FallAround(std::span<const TrackRecord> points, int index);
    // When the climb a climbing point is part of began.
    float ClimbStart(std::span<const TrackRecord> points, int index);
    // The jump as the tree's fall node (TgAnimBlendByFall) plays it, blending between its children over their times: the
    // fall's clips come in as it begins and stay until the landing, whose clip takes over from them, plays through whole
    // and only then gives way to standing, or to the next jump's clips if the player is off the ground again first.
    // Differences from `standing` add up; whole poses (-1) blend. A node with a pre-down plays it between the rise and the
    // fall, by when the climb slowed below its velocity, in place of blending the two by how fast the player climbs.
    void AddAir(Pose& pose, const Clips& clips, const Stance& stance, const ChampionMoves::FallBlends& blends, std::span<const TrackRecord> points, int index, float clock, float climb, int standing = -1, float weight = 1, const ChampionMoves::FallApex& apex = {});
    void HideScaled(Pose& pose, const Clips& clips, const std::vector<ChampionMoves::ScaleKeys>& scales);

    // Defined in MatchLedgerFightPoseActions.cpp
    ToggleState ToggledAt(const Clips& clips, const ChampionMoves::Toggled& toggled, const Doings& doings, const TrackRecord& point, float clock);
    bool InToggledStance(const Clips& clips, const ChampionMoves::Toggled& toggled, const ToggleState& toggle);
    Action LatestFire(const Clips& clips, const Stance& stance, const ChampionMoves::TreePlays& tree, std::span<const ChampionMoves::AbilityClips> fireModes, const ToggleState& toggle, const Doings& doings, std::span<const TrackRecord> points, int index, float clock, std::vector<FirePlay>* plays = nullptr);
    void AddAction(Pose& pose, const Clips& clips, const Action& action, float clock, int startJoint);
    std::optional<ReloadEvent> LatestReload(const Doings& doings, std::span<const TrackRecord> points, int index, float clock);
    std::optional<std::pair<int, float>> ReloadClipAndRate(const Clips& clips, const ChampionMoves::TreePlays& tree, int named, const ReloadEvent& event, const ReloadState& state);
    // A shot of the ability's device, or of the weapon or the gun the ability puts in the hand (TreePlays::abilityGunEquip)
    // while it is in use.
    const ShotRecord* LatestAbilityShot(const Doings& doings, int ability, const Use& use, float clock, std::uint8_t gunEquip);
    std::size_t ModeAt(const Doings& doings, float clock);
    // A device's shots one after another up to a moment, each within `reset` seconds of the next (any time apart for 0): how
    // many, the newest's time and the time of the one before it. A synchronized stance transitioner changes stance on each.
    struct ShotRun {
        int count = 0;
        float last = -FLT_MAX, previous = -FLT_MAX;
    };

    ShotRun ShotsInRow(const Doings& doings, std::uint8_t equip, float clock, float reset);
    std::optional<ChainClip> FireByMode(const Clips& clips, const std::vector<ChampionMoves::AbilityClips>& modes, const ChampionMoves::TreePlays& tree, const Doings& doings, const Burst& burst, float clock);
    std::optional<Use> RecordedUse(const Doings& doings, std::span<const TrackRecord> points, int index, float clock, int ability);
    std::optional<Use> AbilityUse(const Doings& doings, std::span<const TrackRecord> points, int index, float clock, int ability);
    std::optional<AbilityPlay> AbilityPlayAt(const ChampionMoves::AbilityClips& chain, const Doings& doings, std::span<const TrackRecord> points, int index, float clock, int ability);
    // Whether an ability's device is in use at a moment, and the bits of those that are, by their place among the abilities.
    bool InUseAt(const Doings& doings, int ability, float moment);
    unsigned AbilitiesInUse(const Doings& doings, float moment);
    ChainClip AbilityShown(const Clips& clips, const ChampionMoves::AbilityChains& chains, const ChampionMoves::AbilityClips& support, std::span<const ChampionMoves::DeviceSlot> deviceSlots, const ChampionMoves::TreePlays& tree, const Doings& doings, std::span<const TrackRecord> points, int index, float clock, unsigned skipped = 0);
    float ReloadCutAt(const ChampionMoves::AbilityChains& chains, const Doings& doings, std::span<const TrackRecord> points, int index, const ReloadEvent& reload, float clock);
    ReloadState ReloadStateAt(const ChampionMoves::Reload& reload, const ToggleState& toggle, const Motion& motion, const Doings& doings, const ReloadEvent& event, float clock);
    ReloadShown ReloadShownAt(const Clips& clips, const ChampionMoves::TreePlays& tree, int named, const ChampionMoves::AbilityChains& chains, const ToggleState& toggle, const Motion& motion, const Doings& doings, std::span<const TrackRecord> points, int index, float clock);
    std::array<std::optional<DroneLife>, 2> DroneLives(const Doings& doings, float clock);
    void AddDrones(Pose& pose, const Clips& clips, const std::vector<ChampionMoves::Drone>& drones, const Doings& doings, float clock);

} // namespace MatchLedger::FightPose::Detail
