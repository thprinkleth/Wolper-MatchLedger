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
    using ChampionModel::PoseLayer;
    using ChampionMoves::Moves;
    using ChampionMoves::Stance;

    // How much of the pose is running rather than standing.
    inline constexpr float StillSpeed = 40.0f;
    inline constexpr float FadeSeconds = 0.1f;
    // A layer this faint moves nothing by a pixel, and the pose holds only so many.
    inline constexpr float FaintestLayer = 0.005f;
    // The movement ability slot: its index in AbilityChains.
    inline constexpr int MovementAbility = 2;
    // The weapon's equip slot, as its events are numbered.
    inline constexpr std::uint8_t WeaponSlot = 1;

    // Whether the recording has the ring's events at all, whether or not this player made any.
    inline bool HasEvents(const Doings& doings) {
        return (!doings.flash.empty() || doings.ringEnd > -FLT_MAX) && doings.slot != NoStreamPlayer;
    }

    inline bool Is(const FlashRecord& record, EventCode code) {
        return record.code == static_cast<std::uint8_t>(code);
    }

    inline bool IsFire(const FlashRecord& record) {
        return Is(record, EventCode::Fire) || Is(record, EventCode::FireNoSim) || Is(record, EventCode::FireMulti);
    }

    inline bool IsStop(const FlashRecord& record) {
        return Is(record, EventCode::Stop) || Is(record, EventCode::Interrupt) || Is(record, EventCode::InterruptAlternate);
    }

    inline float Looped(float seconds, float time) {
        return seconds > 0 ? time - seconds * std::floor(time / seconds) : 0;
    }

    inline float Eased(float from, float to, float value) {
        return Math::Smoothstep(std::clamp((value - from) / (to - from), 0.0f, 1.0f));
    }

    // How much of a blend over some seconds has happened after `into` of them, in a straight line as the engine's blend nodes
    // go by default (AnimNodeBlendBase.BlendType). A blend of no length is at once.
    inline float Blended(float seconds, float into) {
        return seconds > 0 ? std::clamp(into / seconds, 0.0f, 1.0f) : into >= 0 ? 1.0f : 0.0f;
    }

    // The weights of a blend node's children on their way to the child in use, as an AnimNodeBlendList moves them.
    template<std::size_t Children>
    class BlendList {
    public:
        explicit BlendList(std::size_t child) : target_(child) {
            weights_[child] = 1;
        }

        // The seconds are for the whole way, so a child that still shows is back sooner.
        void Switch(std::size_t child, float at, float seconds) {
            AdvanceTo(at);
            target_ = child;
            left_ = seconds * (1 - weights_[child]);
            AdvanceTo(at);
        }

        void AdvanceTo(float time) {
            const float passed = time - at_;
            at_ = time;
            if (passed >= left_) {
                weights_ = {};
                weights_[target_] = 1;
                left_ = 0;
                return;
            }

            for (std::size_t child = 0; child < Children; ++child)
                weights_[child] += ((child == target_ ? 1.0f : 0.0f) - weights_[child]) * passed / left_;
            left_ -= passed;
        }

        float Weight(std::size_t child) const {
            return weights_[child];
        }

    private:
        std::array<float, Children> weights_{};
        std::size_t target_ = 0;
        float at_ = -FLT_MAX;
        float left_ = 0;
    };

    inline bool Falling(const TrackRecord& point) {
        return (point.flags & TrackFalling) != 0;
    }

    // EPhysics::PHYS_Custom, as Koga's wall climb.
    inline bool Climbing(const TrackRecord& point) {
        constexpr std::uint32_t Custom = 14;
        return ((point.flags >> TrackPhysicsShift) & TrackPhysicsMask) == Custom;
    }

    // EPhysics::PHYS_Charging, as Vatu's dash.
    inline bool Charging(const TrackRecord& point) {
        constexpr std::uint32_t Charge = 16;
        return ((point.flags >> TrackPhysicsShift) & TrackPhysicsMask) == Charge;
    }

    inline bool Polymorphed(const TrackRecord& point) {
        return ((point.flags >> TrackPolymorphShift) & TrackPolymorphMask) != 0;
    }

    // When a posture that a point is the first of began.
    inline float BeganAt(const Doings& doings, const TrackRecord& point) {
        const auto change = std::ranges::find(doings.helplessChanges, point.at, &PostureChange::shown);
        return change != doings.helplessChanges.end() ? change->at : point.at;
    }

    inline float SecondsOf(const Clips& clips, int clip) {
        return clips.all[clip].seconds;
    }

    // Records of one moment in different streams, whose times can differ by a rounding.
    inline constexpr float SameMoment = 0.005f;

    // Of a mesh that wasn't drawn for this long the nodes blend no more but switch at once (bRecentlyRendered).
    inline constexpr float RecentlyDrawn = 1;

    // Whether that raises the weapon at once.
    inline bool RaisedAtOnce(const Doings& doings) {
        return doings.drawn > doings.hidden + RecentlyDrawn;
    }

    // Whether another device's start let go of a shot already held: Imani's change of stance throws the fireball in her hand
    // before it begins itself (TgDevice_ImaniSwap.StartFiringLogic), though the server's word of the shot comes last.
    bool LetGoByStart(const FlashRecord& shot, std::span<const FlashRecord> ring);

    // How fast the clips of a slot's play go: each in this many seconds, or 0 for at their own rates (TreePlays::rates).
    struct Pace {
        float seconds = 0;
        std::span<const std::pair<int, float>> rates;
        float LengthOf(const Clips& clips, int clip) const {
            return seconds > 0 ? seconds : SecondsOf(clips, clip) / RateOf(clips, clip);
        }

        float RateOf(const Clips& clips, int clip) const {
            if (seconds > 0) return SecondsOf(clips, clip) / seconds;
            const auto own = std::ranges::find(rates, clip, &std::pair<int, float>::first);
            return own != rates.end() ? own->second : 1;
        }
    };

    // Those of a slot's way in, what it holds and its way out.
    struct Paces {
        Pace start, hold, end;
    };

    // Where a clip that doesn't loop stays once it is over.
    inline float LastFrame(float seconds) {
        return (std::max)(0.0f, seconds - 0.001f);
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

    // How a stance's legs go at a moment: how far it is from standing to running, and each direction's part in the run,
    // which add up to 1.
    struct Running {
        float share = 0;
        std::array<float, ChampionMoves::RunDirections> toward{};
    };

    // What a stance shows standing: the time of its loop, counted from the end of what it plays before that where it has such
    // clips, and the clip that breaks it (ChampionMoves::IdleBreaks), as far as that has taken over.
    struct Standing {
        float idle = 0;
        int breakClip = -1;
        float breakTime = 0;
        float broken = 0;
    };

    struct Motion {
        float speed = 0;     // Units a second along the floor.
        float direction = 0; // Degrees clockwise from where the player faces.
        float climb = 0;     // Units a second upward.
        float turn = 0;      // Degrees a second clockwise.
    };

    // A stretch in the air, from leaving the ground to the landing.
    struct FallSpan {
        // From a jump, or a push up in the air, until they sink.
        struct Rise {
            float from = 0, until = FLT_MAX;
            // When the player came down before it, and how fast, for a jump off ground that no point saw them on.
            float landed = FLT_MAX, landing = 0;
            // A jump of their own, which the tree's nodes tell from a push or a device's leap (r_bIsJumping).
            bool jumped = false;
        };

        static constexpr std::size_t MostRises = 4;
        float start = 0, end = FLT_MAX;
        float landing = 0; // Units a second downward as they touch the ground.
        std::array<Rise, MostRises> rises{};
        std::size_t riseCount = 0;
        bool movesOn = false; // They go on moving where they land.
    };

    // The newest falls that had begun by a moment, oldest first: as many as can still show in a pose.
    struct Falls {
        static constexpr std::size_t Most = 3;
        std::array<FallSpan, Most> spans{};
        std::size_t count = 0;

        std::span<const FallSpan> All() const {
            return {spans.data(), count};
        }
    };

    // What tells of a player's falls besides the points: their events, which have the jumps of their own, and the equip slots
    // of the devices whose dashes take all of their speed away as they end (TreePlays::haltingDashes).
    struct FallEvents {
        std::span<const FlashRecord> flash;
        std::uint8_t player = NoStreamPlayer;
        std::uint32_t haltingDashes = 0;
    };

    // How far a tree has blended to its glide clip, and since when that plays.
    struct Glide {
        float share = 0;
        float began = 0;
    };

    // A tree's fall node (TgAnimBlendByFall): the clips of its children, -1 for none, and since when it has been in the tree,
    // as one inside a slot is only while the slot plays.
    struct FallNode {
        int takeOff = -1, rise = -1, apex = -1, fall = -1, land = -1;
        const ChampionMoves::FallBlends& blends;
        float shownSince = -FLT_MAX;
        bool jumpsOnly = false;    // As JumpSwapNames::jumpsOnly.
        bool risesOnEntry = false; // As SlotNames::risesOnEntry.
        bool staysLanded = false;  // With nothing for the ground it holds the end of its landing.

        FallNode(const Stance& stance, const ChampionMoves::FallBlends& times, float since = -FLT_MAX) : takeOff(stance.takeOff), rise(stance.jumpUp), fall(stance.jumpDown), land(stance.land), blends(times), shownSince(since) {}
        FallNode(const ChampionMoves::AbilityClips& chain, float since) : takeOff(chain.takeOff), rise(chain.jumpUp), apex(chain.apex.clip), fall(chain.jumpDown), land(chain.land), blends(chain.fallBlends), shownSince(since), risesOnEntry(chain.risesOnEntry), staysLanded(chain.airOnly) {}
        FallNode(const ChampionMoves::JumpSwap& swap, float since) : takeOff(swap.up), rise(swap.upLoop), fall(swap.down), land(swap.land), blends(swap.blends), shownSince(since), jumpsOnly(swap.jumpsOnly) {}
    };

    struct Burst {
        float first = 0, last = 0;
        float start = 0;         // Where the clip started over.
        float stopped = FLT_MAX; // When the weapon stopped after its last shot, where the recording says.
        float refire = 0;        // The refire time the weapon's Start carried as the clip started over, 0 where none did.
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
        // Since when the slot plays shots without a break, which is as long as it has blended in for, and when this one is over.
        float took = 0, ends = -FLT_MAX;
        float rate = 1, blendIn = 0, blendOut = 0;
        bool loops = false;
        bool toggled = false; // A shot made with the tree's toggles on, which plays their clip.
        // The play the toggles switched on in, which this one blends in over for that long from its start. -1 for none.
        struct Before {
            int clip = -1;
            float start = 0, rate = 1;
            bool loops = false;
            float blend = 0;
        } before;
        // The clip it goes over into as the weapon keeps firing (ShotsOf::Held), and how far it has. -1 for none.
        int held = -1;
        float heldShare = 0;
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

    // The reload's clip and its rate: in the time the game gave the reload, where the tree fits it to that
    // (TgAnimNodeFitToDuration, or the slot's own fit), and at its own rate otherwise. None for a reload with no clip.

    // The clip one of the tree's device slots has come to.
    struct ChainClip {
        int clip = -1;
        float time = 0, weight = 0, began = 0;
        int ability = -1; // Its place in the chains: alternate fire, Q, F, ultimate.
        // The start its play is of, since when the slot has been on the node without a break, and when it leaves by itself.
        float started = 0, took = 0, left = FLT_MAX;
        float blendIn = 0, blendOut = 0;
        // What shows over it, each over the one before by a share of the weight: the chain's shot clip from the device's
        // newest shot (AbilityClips::fire), or the rest of what a gun that spins up plays.
        struct Over {
            int clip = -1;
            float time = 0, share = 0;
        };
        std::array<Over, 3> over{};
        Use use; // What the clip is of.
        // How much of it shows over standing at a moment, as far as no other slot takes the node.
        float WeightAt(float moment) const {
            return Blended(blendIn, moment - took) * (moment < left ? 1 : 1 - Blended(blendOut, moment - left));
        }

        void AddTo(Pose& pose) const {
            if (clip < 0 || weight <= 0) return;
            pose.Add({clip, time, weight});
            for (const Over& each : over)
                if (each.clip >= 0 && each.share > 0) pose.Add({each.clip, each.time, weight * each.share});
        }
    };

    // The newest shot in a use of an ability's device, as a ShotRecord's slot is its equip slot, or of the weapon: the tree
    // plays the ability's branch over the weapon too while the ability is in use, as Sha Lin's bow shoots from where she
    // stands planted in Rain of Fire.

    struct AbilityPlay {
        Use use;
        ChampionMoves::AbilityClips chain;
        // The device's own start and stop, which a use moved on by later events (AbilityClips::states) is still of.
        float started = 0, stopped = 0;
    };

    // The newest use by a moment of an ability the player aims first (AbilityClips::aims): when they took aim and stopped
    // aiming, and when its device started and stopped. FLT_MAX for what hasn't happened yet.
    struct AimedUse {
        float aimed = FLT_MAX;
        float letGo = FLT_MAX;
        float started = FLT_MAX;
        float stopped = FLT_MAX;
    };

    constexpr unsigned EveryNode = ~0u; // Of the tree's slot nodes (SlotPlay::nodes).

    // The tree's device-slot node in one view: what each of its slots holds and which event of a device starts it. A start
    // takes the node from the slot that plays, whose clip is over for good, unless its own slot leaves that one alone and is
    // ignored.
    class SlotNode {
    public:
        static constexpr int Children = static_cast<int>(ChampionMoves::SlotPlay::Children);
        // What each slot plays, by its child of the node.
        using Plays = std::array<ChainClip, Children>;

        struct Takeover {
            float at = FLT_MAX;
            int child = 0; // The slot that takes the node.
        };

        SlotNode(const ChampionMoves::TreePlays& tree, const ChampionMoves::AbilityChains& chains, const ChampionMoves::AbilityClips& support, std::span<const ChampionMoves::DeviceSlot> deviceSlots, bool shoots, bool reloads, const Doings& doings);
        bool Has(int child) const {
            return slots_[child].play != nullptr;
        }
        // As some of the tree's nodes that all hold the same slots by the same rules have it (SlotPlay::nodes), where this one
        // goes by the fullest node each slot is on.
        SlotNode On(unsigned nodes) const;

        // The first start of another slot by a moment that takes the node from a slot's play, which leaves by itself at `left`.
        Takeover TakenFrom(int child, float started, float left, float until) const;
        // When a play's clip stops: as its slot leaves by itself, or as the one that took the node from it has blended in.
        float GoesUntil(int child, float started, float left, float until) const;
        // Gives each play the weight it shows with at a moment, 0 for one that is over: what a slot shows as another takes
        // the node from it stays under that one's until it has blended in. An ignored one is emptied, its `left` the moment
        // from when the node would have taken it. Returns the slots, the lowest first.
        std::array<int, Children> Settle(Plays& plays, float clock) const;

    private:
        struct Slot {
            const ChampionMoves::SlotPlay* play = nullptr; // Null for one with nothing to show.
            std::uint8_t equip = 0;
            std::uint8_t pawnEvent = 0; // As ChampionMoves::DeviceSlot's, and the next.
            float afterFire = 0;
        };

        // `played`: the record's EquipPlayed.
        bool Starts(const FlashRecord& record, std::uint8_t played, int child) const;
        unsigned NodesOf(int child) const;
        bool SameNode(int child, int other) const;
        bool LeavesAlone(int child, int other) const;
        // How long the slot that takes the node blends in over what another plays.
        float BlendOver(int taker, int child) const;

        const ChampionMoves::TreePlays& tree_;
        const Doings& doings_;
        std::array<Slot, Children> slots_{};
        unsigned nodes_ = EveryNode;
    };

    struct DroneLife {
        std::int32_t id = 0;
        float spawned = 0, gone = FLT_MAX;
    };

    // The drones the latest ultimate fired by a moment put out: the deployables of the player's that the lists name new
    // soon after, the first the left one (TgDeploy_ChurchillTurret.StartDeploy).

    // Defined in MatchLedgerFightPose.cpp
    const ChampionMoves::PostureStance* TreePosture(std::span<const ChampionMoves::PostureStance> postures, const TrackRecord& point);
    // When what such a posture's stance plays comes out from under the tree's clip into it. Lowest where nothing covers it.
    float PostureShownFrom(const Clips& clips, std::span<const ChampionMoves::PostureStance> postures, std::span<const TrackRecord> points, int index);
    void AddPostureChange(Pose& pose, const Clips& clips, std::span<const ChampionMoves::PostureStance> postures, std::span<const TrackRecord> points, int index, float clock, const Doings& doings, const Stance* stance = nullptr);
    Motion MotionAt(std::span<const TrackRecord> points, int index, float clock, float yaw);
    float TravelledAt(const Track& track, int index, float clock);
    float RunShare(float speed);
    // How far through its cycle a run is. The node keeps one time for all its clips and plays them at one rate, however
    // fast the player goes.
    float StrideAt(const Clips& clips, const std::array<int, ChampionMoves::RunDirections>& run, const ChampionMoves::Gait& gait, float time);
    // Units a second that only going somewhere makes, read over a stretch and the ones beside it: the game puts other
    // players back where the server has them again and again, which cancels out.
    inline constexpr float SurelyGoing = 60;
    Running RunningAt(std::span<const TrackRecord> points, int index, float clock, const ChampionMoves::Gait& gait, bool inAir = false);
    // The run's time counts from the end of its lead-in, where it has one. Share is how far the stance has taken over from
    // what the pose holds. `faster` holds how far the player is up to each of the stance's faster runs.
    void AddLocomotion(Pose& pose, const Clips& clips, const Stance& stance, const Running& running, const Standing& standing, float runTime, float share = 1, std::span<const Running> faster = {});
    // How far back is looked for when a stand or a run began, in seconds.
    inline constexpr float LongestLook = 120;
    // When the newest of what the player did from one moment to another left their body, by Moves, or their hands, by
    // HandMoves, as near as the clips' lengths tell. -FLT_MAX for nothing.
    template<typename AnyMoves>
    float DoneBy(const Clips& clips, const AnyMoves& moves, const Stance& stance, const Doings& doings, float from, float clock);
    // What a stance that came into either viewpoint's tree at `since` shows standing: with the breaks the recording has, or
    // some drawn as the stance's node draws them.
    Standing StandingSince(const Clips& clips, const Stance& stance, const Doings& doings, bool firstPerson, float since, float clock);
    // The fall a point is in. Its points only tell between which two of them it began and ended: when follows from how they
    // fly there.
    FallSpan FallAround(std::span<const TrackRecord> points, int index, float sinksBelow, const FallEvents& events);
    // A rise is over as the climb slows below `sinksBelow`: 0, or a fall node's pre-down velocity. A dash that moves as in
    // flight leaves the player falling, on the ground as well (TgPawn.EndPhysCharge). There a halting one is a fall for a
    // moment; one that goes on at a part of its speed comes down before the tree looks again.
    Falls FallsUntil(std::span<const TrackRecord> points, int index, float clock, float sinksBelow = 0, const FallEvents& events = {});
    // Androxus glides while he sinks with the jump key held. The key isn't recorded, but how fast he falls tells. A node that
    // comes back into the tree, as this one did at shownSince, has its child in use whole at once
    // (bForceChildFullWeightWhenBecomingRelevant).
    Glide GlideAt(std::span<const TrackRecord> points, const Falls& falls, float clock, float blend, float shownSince);
    // When the climb a climbing point is part of began.
    float ClimbStart(std::span<const TrackRecord> points, int index);
    // Since when a fall node in the tree from its shownSince on has had its child for the ground: that, or the newest landing.
    float OnGroundSince(const Clips& clips, const FallNode& node, std::span<const TrackRecord> points, int index, float clock);
    // How far into its clip an ability's hold is, which a fall node of its own may have started over with a landing.
    float HoldTime(const Clips& clips, const ChampionMoves::AbilityClips& chain, const ChainClip& hold, float shownSince, std::span<const TrackRecord> points, int index, float clock);
    // What a fall node shows, blending between its children. Differences from `standing` add up; whole poses (-1) blend with
    // what the pose holds, which stands for the node's own standing child. Returns how much of the node the others have.
    float AddAir(Pose& pose, const Clips& clips, const FallNode& node, const Falls& falls, float clock, float weight = 1, int standing = -1);
    void AddFallPlays(std::vector<ClipPlay>& plays, const Clips& clips, const FallNode& node, const Falls& falls, float clock);
    // A play of an ability's chain. A clip its slot picks by which way the player goes is blended as they go and turn, from
    // when the slot came in, `from` on the points' clock.
    void AddAbility(Pose& pose, const ChainClip& play, const ChampionMoves::AbilityClips* chain, std::span<const TrackRecord> points, int index, float from, float clock);
    // The ability whose posture the body is in, -1 for none, and for how long.
    struct InPosture {
        int ability = -1;
        float since = 0;
    };

    void ResizeJoints(Pose& pose, const std::vector<ChampionMoves::ScaleKeys>& scales, const InPosture& posture = {});
    // The engine's rotator of an angle about a control's axis (roll about its x, pitch about its y, yaw about its z) as a
    // turn with the engine's y and z swapped, `strength` of the way from none.
    std::array<float, 4> ControlTurn(const std::array<float, 3>& axis, float degrees, float strength);
    void AddMovingParts(Pose& pose, const Clips& clips, const ChampionMoves::MovingParts& parts, const Doings& doings, float clock);

    // Defined in MatchLedgerFightPoseActions.cpp
    ToggleState ToggledAt(const Clips& clips, const ChampionMoves::Toggled& toggled, const Doings& doings, const TrackRecord& point, float clock);
    bool InToggledStance(const Clips& clips, const ChampionMoves::Toggled& toggled, const ToggleState& toggle);
    // With the slot node of the view, a play that another slot took the node from starts over with the next shot, and the
    // newest is given past its end too.
    Action LatestFire(const Clips& clips, const Stance& stance, const ChampionMoves::TreePlays& tree, const ToggleState& toggle, const Doings& doings, std::span<const TrackRecord> points, int index, float clock, const SlotNode* node = nullptr, std::vector<FirePlay>* plays = nullptr);
    ChainClip ClipOf(const Clips& clips, const Action& action, float clock);
    std::optional<ReloadEvent> LatestReload(const Doings& doings, std::span<const TrackRecord> points, int index, float clock);
    std::optional<std::pair<int, float>> ReloadClipAndRate(const Clips& clips, const ChampionMoves::TreePlays& tree, int named, const ReloadEvent& event, const ReloadState& state);
    // A shot of the ability's device, or of the weapon or the gun the ability puts in the hand (TreePlays::abilityGunEquip)
    // while it is in use.
    const ShotRecord* LatestAbilityShot(const Doings& doings, int ability, const Use& use, float clock, std::uint8_t gunEquip);
    std::size_t ModeAt(const Doings& doings, float clock);
    // A device's shots or starts one after another up to a moment, each within `reset` seconds of the next (any time apart
    // for 0): how many, the newest's time and the time of the one before it. A synchronized stance transitioner changes
    // stance on each.
    struct ShotRun {
        int count = 0;
        float last = -FLT_MAX, previous = -FLT_MAX;
    };

    // Whether the support slot plays on the device's shots and not on its starts.
    inline bool SupportOnShots(const ChampionMoves::TreePlays& tree) {
        return !tree.read || tree.support.startsOnFire;
    }

    ShotRun SupportPlaysInRow(const ChampionMoves::TreePlays& tree, const Doings& doings, float clock, float reset);
    // Whether an event stops the weapon after it fired for some seconds without a break.
    bool WindsDown(const Doings& doings, const FlashRecord& record, float afterFire);
    std::optional<ChainClip> FireByMode(const Clips& clips, const std::vector<ChampionMoves::AbilityClips>& modes, const ChampionMoves::TreePlays& tree, const Doings& doings, const Burst& burst, float clock);
    std::optional<Use> RecordedUse(const Doings& doings, std::span<const TrackRecord> points, int index, float clock, int ability);
    // The equip slot whose play of the tree an event is of: its device's own, but for a press that sets off a bomb
    // (TreePlays::setsOffBomb), after which the device fires nothing.
    std::uint8_t EquipPlayed(const ChampionMoves::TreePlays& tree, const Doings& doings, const FlashRecord& event);
    std::optional<Use> AbilityUse(const ChampionMoves::TreePlays& tree, const Doings& doings, std::span<const TrackRecord> points, int index, float clock, int ability);
    AimedUse AimedUseAt(const Doings& doings, std::uint8_t equip, float clock);
    std::optional<AbilityPlay> AbilityPlayAt(const ChampionMoves::AbilityClips& chain, const ChampionMoves::TreePlays& tree, const Doings& doings, std::span<const TrackRecord> points, int index, float clock, int ability);
    // The pace of a device slot's play from a moment until another. A slot that fits its clips to a duration
    // (bAutoScaleByDuration) gives each of them the seconds that the Start, or the shot it waits for, carries: Koga's body has
    // 0.44 s to change to his guns. A build-up carries none. One that fits its ways in and out alone gives each the seconds of
    // the Start it comes with.
    Paces PacesOf(const Doings& doings, std::uint8_t equip, const ChampionMoves::SlotPlay& play, float started, float ended, std::span<const std::pair<int, float>> rates = {});
    // Whether an ability's device is in use at a moment, and the bits of those that are, by their place among the abilities.
    bool InUseAt(const Doings& doings, int ability, float moment);
    unsigned AbilitiesInUse(const Doings& doings, float moment);
    // The newest play by a moment of a slot of the node: the support device's and one of the champion's own.
    struct SlotUse {
        ChampionMoves::AbilityClips chain;
        ChampionMoves::SlotPlay play;
        Use use;
        Paces paces;
    };

    std::optional<SlotUse> SupportUsed(const Clips& clips, const ChampionMoves::AbilityClips& support, const ChampionMoves::TreePlays& tree, const Doings& doings, float clock);
    std::optional<SlotUse> DeviceSlotUsed(const Clips& clips, const ChampionMoves::DeviceSlot& slot, const Doings& doings, std::span<const TrackRecord> points, int index, float clock);
    // What such a play has come to at the clock, and an ability's newest use, which plays from its first start from a moment on.
    ChainClip ShownOf(const Clips& clips, const std::optional<SlotUse>& used, float clock);
    ChainClip AbilityClipAt(const Clips& clips, const ChampionMoves::AbilityClips& own, const ChampionMoves::TreePlays& tree, const Doings& doings, std::span<const TrackRecord> points, int index, float clock, int ability, float from = -FLT_MAX);
    // Adds the plays of the abilities and the champion's own slots. Skipped holds a bit for each ability, by its place in the
    // chains, that shows some other way.
    void AddAbilityPlays(SlotNode::Plays& plays, const Clips& clips, const ChampionMoves::AbilityChains& chains, std::span<const ChampionMoves::DeviceSlot> deviceSlots, const ChampionMoves::TreePlays& tree, const Doings& doings, std::span<const TrackRecord> points, int index, float clock, unsigned skipped = 0);
    // SlotNode::Settle where of an ability's use whose start was ignored a later one may still get the node: Dredge's second
    // broadside, where the first came while his harpoon's clip played.
    std::array<int, SlotNode::Children> SettleAbilities(const SlotNode& node, SlotNode::Plays& plays, const Clips& clips, const ChampionMoves::AbilityChains& chains, const ChampionMoves::TreePlays& tree, const Doings& doings, std::span<const TrackRecord> points, int index, float clock, unsigned skipped = 0);
    ReloadState ReloadStateAt(const ChampionMoves::Reload& reload, const ToggleState& toggle, const Motion& motion, const Doings& doings, const ReloadEvent& event, float clock);
    ChainClip ReloadShownAt(const Clips& clips, const ChampionMoves::TreePlays& tree, int named, const ReloadEvent& event, const ReloadState& state, float clock);
    // What raises the weapon as the camera comes back into the player's eyes (Doings::drawn): the retrieve slot's branch, or
    // after some abilities one of their own (TreePlays::ownDraws).
    struct DrawBranch {
        const ChampionMoves::SlotPlay& play;
        const ChampionMoves::Reload& draws;
    };

    DrawBranch DrawFor(const ChampionMoves::TreePlays& tree, const Doings& doings);
    ChainClip DrawShown(const Clips& clips, const ChampionMoves::TreePlays& tree, const ToggleState& toggle, const Motion& motion, const Doings& doings, float clock);
    std::array<std::optional<DroneLife>, 2> DroneLives(const Doings& doings, float clock);
    void AddDrones(Pose& pose, const Clips& clips, const std::vector<ChampionMoves::Drone>& drones, const Doings& doings, float clock);

    // Defined in MatchLedgerFightPoseRide.cpp
    // Where the tree's control for it has turned a body that goes somewhere (ChampionMoves::MovementTurn), in degrees of the
    // world. It follows also while none of its clips show. As they come in, at `since`, it sets out for where the player
    // looks until they go on.
    float HeadingAt(const Track& track, double time, float rate, float since);

} // namespace MatchLedger::FightPose::Detail
