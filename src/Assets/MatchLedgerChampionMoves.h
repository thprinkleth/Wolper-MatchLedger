#pragma once

#include <algorithm>
#include <array>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>
#include "Assets/MatchLedgerChampionModel.h"

// Which of a champion's clips does what, worked out from their names so that no champion needs
// an entry of its own. -1 stands for a clip the champion doesn't have.
namespace MatchLedger::ChampionMoves {
    constexpr int RunDirections = 8;
    constexpr int MostFireClips = 4;

    // Units a second. Others' places come in whole units, which alone moves someone who stands by up to 23 a second.
    inline constexpr float SlowestRun = 24;

    // How a tree goes between standing and running and from one way of running to another: its speed node
    // (TgAnimBlendBySpeed) and the direction node under it (TgAnimNodeBlendAnimsByDirection). The defaults are most trees'.
    struct Gait {
        float above = SlowestRun;           // Units a second along the floor. A player no faster than this stands, or keeps to a slower run.
        float toRun = 0.2f, toStand = 0.4f; // The seconds each blend takes.
        float turnRate = 8;                 // How fast each direction's share follows where the player goes (m_BlendSpeed).
        float rate = 1;                     // What the runs play at, however fast the player goes.
    };

    struct FasterRun {
        std::array<int, RunDirections> run{-1, -1, -1, -1, -1, -1, -1, -1};
        Gait gait;
    };

    // What a chain (TgAnimSequenceChain) plays once before a stance's run each time that comes into the tree, held at its
    // end while the run takes over: Seris's, Furia's and Imani's "run_..._intro". Its run[0] is -1 for none.
    struct RunLeadIn {
        std::array<int, RunDirections> run{-1, -1, -1, -1, -1, -1, -1, -1};
        float blend = 0;
        float rested = 0; // Only for a player who stood at least this many seconds before.
    };

    // The clips such a chain plays one after another before a stance's loop each time the player comes to stand in it. Empty
    // for none.
    struct Settling {
        std::vector<int> clips;
        float blend = 0; // Seconds, from each to what follows it.
    };

    // What breaks a stance's idle now and then (TgAnimNodeFidget). As the idle comes round after a time drawn for this stand,
    // one of the choices plays in its place and the idle begins anew. No choices where nothing breaks it.
    template<typename Clip>
    struct IdleBreaksOf {
        struct Choice {
            Clip clip{};
            Clip loop{}; // Goes on after it for as long as they stand. Empty, or -1, for the idle again.
            float chance = 1;
            int child = 0; // Of the node that picks, as IdleMoveRecord counts them.
        };
        std::vector<Choice> choices; // Never the same twice in a row where there are several.
        float soonest = 0;           // All times in seconds.
        float latest = 0;
        bool endsRound = true; // Not before the idle comes round, though the time is over.
        float eachRound = 0;   // The chance of a break every time the idle comes round, instead of after a time. 0 for by time.
        float blendIn = 0;
        float blendOut = 0;
    };

    using IdleBreakNames = IdleBreaksOf<std::string>;
    using IdleBreaks = IdleBreaksOf<int>;

    // What a champion does while holding one weapon or form.
    struct Stance {
        // Clockwise from straight ahead. A direction without a clip uses the nearest that has one.
        std::array<int, RunDirections> run{-1, -1, -1, -1, -1, -1, -1, -1};
        int idle = -1;
        float idleRate = 1;
        // The take-off plays once as they jump, then the rise until they sink, the fall until the ground and the landing once.
        int takeOff = -1, jumpUp = -1, jumpDown = -1, land = -1;
        std::array<int, MostFireClips> fire{-1, -1, -1, -1};
        int fires = 0;
        int reload = -1, death = -1;
        int aimCentre = -1, aimUp = -1, aimDown = -1;
        int aimLeft = -1, aimRight = -1; // First person only, where these are how the weapon leads a turn.
        int stunned = -1, feared = -1, lifted = -1, pulled = -1;
        // First person: the stun clip is no loop, so it plays once as the stun begins and holds its end. The trees loop
        // "stun_loop"; Atlas's, Caspian's and Nyx's sets keep only a "stunned" that drops the hands and ends there.
        bool stunnedOnce = false;
        int climb = -1; // What the tree plays in PHYS_Custom: Koga's wall climb.
        Gait gait;
        Settling settling;
        IdleBreaks breaks;
        RunLeadIn leadIn;
        // In a tree with a run for each speed `run` is the slowest, and these take over one after another: Ruckus's.
        std::vector<FasterRun> fasterRuns;
        bool shotsByTree = false; // Its shots are TreePlays::shots, and `fire` only stands in for a mode without any.
    };

    // Evie's flight, whose clips the tree plays by how she moves and turns.
    struct Soar {
        int intro = -1, idle = -1, run = -1, outro = -1;
        int bankCentre = -1, bankLeft = -1, bankRight = -1, bankUp = -1, bankDown = -1;
    };

    // The slots of the node that picks a clip by which device fires, in the order of its children, in
    // either viewpoint's tree. The four abilities are equip slots 16, 3, 4 and 2, and the support device equip slot 18.
    enum class TreeSlot {
        Idle,
        Fire,
        Alt,
        Q,
        F,
        Ultimate,
        Reload,
        Retrieve,
        Emote,
        Support, // "Fire supporting device": Strix's pistol, Koga's claws, Imani's fire stance.
        Count
    };

    constexpr std::uint8_t SupportEquipSlot = 18;
    // A clip the tree stretches or squeezes to a time the game gives it (TgAnimNodeFitToDuration): a reload's length, or the
    // weapon's refire time for a shot. The clip takes that time times lengthScale, where the rate that needs is one the node allows.
    struct DurationFit {
        bool fits = false, mayQuicken = true, maySlow = false;
        float lengthScale = 1;
        // The rate a clip of this length plays at to fit the time, 1 for no fit and for a time of 0, which is one not known.
        float RateFor(float clipSeconds, float seconds) const {
            if (!fits || clipSeconds <= 0 || seconds * lengthScale <= 0) return 1;
            const float rate = clipSeconds / (seconds * lengthScale);
            return (rate > 1 ? mayQuicken : maySlow) ? rate : 1;
        }
    };

    // A stance as the tree's own nodes name it: what it loops standing, its runs clockwise from straight ahead, and its
    // jump's take-off, rise, fall and landing. Empty where the tree has none.
    struct StanceNames {
        std::string idle, takeOff, jumpUp, jumpDown, land;
        std::array<std::string, RunDirections> run;
        std::vector<std::string> settling; // As Settling.
        float settlingBlend = 0;
        std::array<std::string, RunDirections> leadIn; // As RunLeadIn.
        float leadInBlend = 0;
        bool leadInRested = false; // Only for a player who stood for longer than the first of the settling clips.
        std::vector<std::array<std::string, RunDirections>> fasterRuns;
    };

    // What a tree's fall node (TgAnimBlendByFall) can be at, each a child of its own. Apex is its pre-down, which only a
    // TgAnimBlendByFallTransition has.
    enum class FallState {
        TakeOff,
        Rise,
        Apex,
        Fall,
        Land,
        Standing,
        Count
    };

    // The seconds a fall node blends from one of its children to another, and how fast the clip of each plays. The values
    // nearly every first-person tree keeps, for a tree whose node could not be found.
    struct FallBlends {
        static constexpr std::size_t States = static_cast<std::size_t>(FallState::Count);
        using Table = std::array<std::array<float, States>, States>;
        Table seconds = Usual();
        std::array<float, States> rates{1, 1, 1, 1, 1, 1};
        // How many times faster than that the landing plays for a player who moves (m_fLandingMovementPlayRate).
        float landsMoving = 1;
        bool groundAnew = false; // The clip for the ground starts over as the node returns to it (bPlayActiveChild).

        constexpr float Between(FallState from, FallState to) const {
            return seconds[static_cast<std::size_t>(from)][static_cast<std::size_t>(to)];
        }

        constexpr float RateOf(FallState state, bool moving) const {
            return rates[static_cast<std::size_t>(state)] * (moving && state == FallState::Land ? landsMoving : 1);
        }

        static constexpr void Set(Table& table, FallState from, FallState to, float value) {
            table[static_cast<std::size_t>(from)][static_cast<std::size_t>(to)] = value;
        }

        static constexpr Table Usual() {
            constexpr float Other = 0.33f;
            Table table{};
            for (auto& from : table)
                from.fill(Other);
            Set(table, FallState::Standing, FallState::TakeOff, 0.1f);
            Set(table, FallState::TakeOff, FallState::Rise, 0.1f);
            Set(table, FallState::Rise, FallState::Fall, 0.25f);
            Set(table, FallState::Fall, FallState::Land, 0.1f);
            Set(table, FallState::Land, FallState::TakeOff, 0.1f);
            Set(table, FallState::Land, FallState::Standing, 0.25f);
            return table;
        }
    };

    // A child of a node that goes by how far the weapon has spun up (TgAnimBlendByPercent under Raum's gun): whole at `at`,
    // and going over into the next one's as evenly as the spin comes nearer to that.
    template<typename Clip>
    struct SpinPartOf {
        float at = 0;
        float from = 0; // The spin past which it shows and its clip starts.
        Clip clip{};
        bool loops = false;
        Clip after{}; // What a chain plays after the clip, none for no chain.
        // What it goes over into within heldAfter seconds of fire (TgAnimBlendByRecoilTime), none for nothing.
        Clip held{};
        float heldAfter = 0;
    };

    // What a slot plays, by clip name: a lead-in, what follows it while the device stays in use, and a way
    // out, as the game's channel and grenade nodes chain them. A plain slot has only a start. Empty names
    // where there is none or nothing could be read.
    struct SlotNames {
        std::string start, hold, end;
        // A slot that is a device-slot node of its own (m_SubNodeEquipSlot) plays its fire child on each of the device's shots,
        // as Androxus's Accursed Arm.
        std::string fire;
        // The start in the pawn's secondary stance, where a stance node picks it (TgAnimNodeBlendBySimpleStance): Imani's
        // swap into fire, where start is the swap into frost. An alternate fire's is that of its second fire mode, with a
        // hold of its own: Tiberius's recall, where start and hold are the throw.
        std::string secondStance, secondStanceHold;
        // What a stance transitioner's other child plays (TgAnimNodeStanceTransitionerSynchronized), which takes every other
        // use in a row: Androxus's dashes swing one arm, then the other. Empty where the slot has none. See AbilityClips.
        std::string startAlternate, holdAlternate, endAlternate;
        float alternateReset = 0;
        // What a node that picks by whether an ability's device is in use (TgAnimNodeBlendByAbilitySimple) plays while it is,
        // usedAbility the ability's place among them, -1 for none: Strix's flashbang from his pistol while his Q has it out.
        std::string startWhileUsed, holdWhileUsed, endWhileUsed;
        int usedAbility = -1;
        // The start's clips by which way the player goes, clockwise from where they face, and the one for standing still, where
        // a direction node blends them (TgAnimNodeBlendAnimsByDirection), as Vatu's dashes, and how fast their shares follow
        // (as Gait::turnRate). Start is the one ahead. Empty where it plays one for all.
        std::array<std::string, RunDirections> startToward;
        std::string startStanding;
        float startTurnRate = 0;
        // What the slot's own fall node plays in its place while the player is in the air and as they land, as Viktor's
        // Hustle under him. airOnly where it holds nothing on the ground (Ash's leap). A leap's take-off is its start too,
        // but for one that begins with a clip of its own (Tiberius's crouch).
        std::string takeOff, jumpUp, jumpDown, land;
        bool airOnly = false;
        // Where the slot begins in the middle of a rise the node plays the rise (m_bForceDownOnRelevantWhileFalling off), and
        // doesn't fall at once as others do unless the player jumped.
        bool risesOnEntry = false;
        // A fall node's pre-down (TgAnimBlendByFallTransition): as Terminus's Shatterfall raises the hammer at the top of
        // its leap. See FallApex.
        std::string jumpApex;
        float apexVelocity = 0;
        FallBlends fallBlends;
        // Where the device's Generic1 moves the slot on, as Khan's grab (TgAnimNodeBlendByAbilityVanguardGrab) dashes as its
        // hold: the lift and the hold once it caught someone, until it throws them as its end, or its stumble on a miss.
        std::string caught, caughtHold, missed;
        // A hook's other stages (TgAnimNodeBlendByAbilityDrag, Makoa's Dredge Anchor), where caught is its catch and
        // caughtHold the wait before the pull, missed its miss, hold the pull loop and end letting go of the pull.
        std::string pull, missedEnd, invalid, invalidEnd;
        bool drags = false;
        // The end plays from the device's first Generic1 of the use and not as the use ends: Viktor's grenade
        // (TgAnimNodeBlendByAbilityFragGrenade) is thrown as the cook ends (TgDevice_FragGrenade.StartThrow), its shot a
        // pre-hit delay later and the device's stop after that.
        bool endsOnGeneric1 = false;
        // A slot a player aims in first (TgAnimNodeTargeting), as Inara's Impasse and Io's Sacrifice: start and hold play from
        // when they take aim, end from the device's start, and letGo if they stop aiming without one.
        std::string letGo;
        bool aims = false;
        // A node that plays the states its device's Generic1 sets, in the order of the device's state enum (the form's
        // SetAnimState with the ring's extra byte): Azaan's ultimate flies up, hovers, fires, travels and lands. Each state's
        // lead-in and the loop after it; nothing plays as the use ends. Where the device's own events set a state and no
        // flash does: stateOnFire its first shot (only one a hit of the device follows, with fireStateNeedsHit),
        // stateOnHit its first hit (Khan's pull, Drogoz's punch), stateInAir the start in place of the first state where
        // the player is in the air as the use starts.
        struct StateNames {
            std::string start, hold;
        };
        std::vector<StateNames> states;
        int stateOnFire = -1, stateOnHit = -1, stateInAir = -1;
        bool fireStateNeedsHit = false;
        std::uint8_t stateFlash = 0x50; // The ring code that carries the state: Generic1, Talus's Generic3, 0 for none.
        // The joint the slot's clips play from down, where a blend over part of the body keeps the body's own standing,
        // running and jumps on everything else (TgAnimBlendPerBone's BranchStartBoneName): Seven fires his ultimate from
        // the spine up over whatever his legs do. Empty for the whole body, or where no such blend says.
        std::string overJoint;
        // The stance of the legs under such a blend where it gives the hold legs of its own and not the body's: Atlas's
        // ultimate runs on ult_run_com and jumps on ult_ads_jump. Empty for none.
        StanceNames legs;
        std::vector<SpinPartOf<std::string>> spun; // What it plays by how far the weapon has spun up, empty for most.
        bool startLoops = false, holdLoops = false;
        bool channel = false; // From a TgAnimNodeChannelFire, which holds its loop while the device fires.
        DurationFit fit;      // Of the start, from a fit node above it.
    };

    // Which of a weapon's shots take a clip, as the nodes over it in the fire slot pick it.
    struct ShotWhen {
        int turn = 0, every = 1;           // Of `every` shots in a row, the one this many after the first.
        int mode = -1;                     // The weapon's fire mode, -1 for any.
        int leastAmmo = -1, mostAmmo = -1; // Rounds left as the shot starts, -1 for any.
    };

    // The clips of a weapon's single shots, of which each shot plays the first that takes it.
    template<typename Clip>
    struct ShotsOf {
        // What a shot's clip goes over into the longer the weapon fires without a stop (TgAnimBlendByRecoilTime), as Koga's guns
        // push away from him: whole after `seconds`, followed over `blend`, by a curve where eased.
        struct Held {
            Clip clip{};
            float seconds = 0, blend = 0;
            bool eased = false;
        };

        struct Shot {
            Clip clip{};
            ShotWhen when;
            float rate = 1; // The clip's own, where nothing fits it to the refire time.
            std::optional<Held> held;
        };

        std::vector<Shot> clips;
        // The turns start over this many seconds after a shot (StanceResetTime), 0 for never, once the slot has blended
        // out (m_bResetOnRelevant), or as the weapon reloads.
        float resetAfter = 0;
        bool resetsOnceOut = false;
        bool resetsOnReload = false;
        bool chained = false; // The turns are a TgAnimSequenceChain's.
        // What the shot at a turn plays, started in a mode with that many rounds left, -1 for not known. Null where none takes it.
        const Shot* At(int turn, int mode, int ammo) const {
            for (const Shot& shot : clips) {
                const ShotWhen& when = shot.when;
                if (turn % when.every != when.turn || (when.mode >= 0 && when.mode != mode)) continue;
                if (when.leastAmmo >= 0 && (ammo < when.leastAmmo || ammo > when.mostAmmo)) continue;
                return &shot;
            }
            return nullptr;
        }

        bool TakesTurns() const {
            for (const Shot& shot : clips)
                if (shot.when.every > 1) return true;
            return false;
        }
    };

    using ShotNames = ShotsOf<std::string>;
    using Shots = ShotsOf<int>;

    // How the tree's device-slot node plays what a slot holds, from its ChildAnimParameters and blend times: the seconds
    // to blend in from standing and back out to it, whether a new start of the device plays the clip again from its
    // beginning, and whether the slot stays until its device stops and not only until its clip has ended. FitsDuration
    // plays the clip in the time the game gives it, a reload's length or the refire time, at rateScale times that rate.
    // FitsWays does so with the clips into and out of the slot alone, each in the time of the Start it comes with, as Koga's
    // hands change to the claws in 0.22 s and back in 0.44 s. StartsOnFire waits for the shot itself, as a bow's clip is its
    // release and not its draw. The defaults are the node class's own.
    struct SlotPlay {
        // Standing's child of the node and those of its seventeen slots.
        static constexpr std::size_t Children = 18;
        float blendIn = 0.15f, blendOut = 0.15f;
        bool replays = true, fitsDuration = false, fitsWays = false;
        bool untilStopped = false, untilClipEnds = true;
        bool startsOnFire = false;
        bool startsOnBuildUp = false;
        bool startsOnAim = false; // As the player takes aim (SlotNames::aims).
        bool needsAim = false;    // And only then: Azaan slams his hammer without aiming, so his body goes on as it was.
        float rateScale = 1;
        // Over another slot's clip, by that slot's child: the seconds to blend in, and a bit for each whose play a start of
        // this one is ignored over.
        std::array<float, Children> blendOver{};
        unsigned yieldsTo = 0;
        // The same by the other slot's child, with a bit for each of the tree's nodes (as `nodes`): Omen's left arm makes the
        // gesture of an ability that his right arm ignores over a shot.
        std::array<unsigned, Children> yieldsOn{};
        // Its play goes on under another's that takes the node from it, where any other's is over for good (Viktor's Hustle).
        bool goesOnUnder = false;
        // A bit for each of the tree's device-slot nodes that holds the slot. Those of different nodes play side by side.
        unsigned nodes = 0;
        // A bit for each slot that such a node inside this one's own branch holds, which plays over it there where this one's
        // node ignores it, as Zhin's riposte from his counter. The weapon's is the chain's own (AbilityClips::fire).
        unsigned holds = 0;
        // Only joints with a node of their own have it (TreeSlots::splits).
        bool splitOnly = false;
        // It holds what the idle slot does, so its start ends another's play, as Makoa's ultimate his shot's.
        bool stands = false;
        // First person: only the stance a posture has of its own holds it, as the swings of Makoa's ultimate.
        bool postured = false;
    };

    // What must hold for one of a reload's clips, as the nodes above it pick their children, -1 where none of them asks.
    struct ReloadWhen {
        int part = -1;                     // Of a reload that goes shell by shell, as a Reload event's mode: the first, each further one, the end.
        int toggled = -1;                  // 1 while the tree's toggle is on, as with a scope up.
        int moving = -1, direction = -1;   // Standing or running, and which way, clockwise from straight ahead.
        int mode = -1;                     // The weapon's fire mode.
        int used = -1, usedAbility = -1;   // 1 while that ability's device is in use, as Strix's pistol reload. See SlotNames.
        int leastAmmo = -1, mostAmmo = -1; // Rounds left as it starts.
        float rate = 1;                    // The clip's own, where nothing fits it to the reload's length.
    };

    struct ReloadClipName {
        std::string name;
        ReloadWhen when;
    };

    // The reload slot's branch, or the one that draws the weapon: every clip it can come to in the tree's order.
    struct ReloadNames {
        std::vector<ReloadClipName> clips;
        DurationFit fit;
    };

    // Which of an ability's uses a draw of its own follows.
    enum class DrawnAfter : std::uint8_t {
        Use,
        Hit,
        Kill, // By the last hit.
    };

    // What draws the weapon in place of the retrieve slot as the view comes back from an ability, by the rule of the
    // champion's device-slot node: a child for nothing else, or the ability's own clip over again.
    template<typename Branch>
    struct OwnDrawOf {
        int ability = -1; // As AbilityChains.
        DrawnAfter after = DrawnAfter::Use;
        SlotPlay play;
        Branch clips;
    };

    using OwnDrawNames = OwnDrawOf<ReloadNames>;

    // First person: a node above an additive that turns away from it while one of the slots it names plays, as bits of
    // HandGates. A blend by bones turns as far as they show; one by node name (TgAnimBlendByNodeName) turns as the first of
    // them takes the device-slot node and back as the last leaves it, each over a time of its own.
    struct SlotGate {
        unsigned slots = 0;
        bool byName = false;
        float in = 0, back = 0;
        bool anew = false;        // What it turns back to starts over (bPlayActiveChild).
        bool overPhysics = false; // Over the run's physics node too, which it takes out of the tree with the run.
    };

    // First person: what the tree's nodes above its additives switch on, as bits of TreeSlot, or of a champion's own child of
    // the device-slot node (DeviceSlot::child) taken as one. The gates over the run additive (add_run_*) make it give way to a
    // still one, as those over the jump's do (JumpSwapNames); a fall or a dash stills the run where the physics node above it
    // says so. The weapon leads a turn only in the slots the tree wraps in its aim offset.
    struct HandGates {
        bool read = false;
        std::vector<SlotGate> overRun;
        unsigned leads = 0;
        bool fallStillsRun = false;
        bool dashStillsRun = false;
        bool groundAnew = false; // The run starts over as that physics node returns to it (bPlayActiveChild).
        bool toggleAnew = false; // The same for a toggle over it, as it switches.
        float fallBlend = 0.35f; // The seconds that physics node blends over: most trees' 0.35, 0.1 on Ying's, 0.5 on Grover's.
        // The device-slot node's children each half of the bits holds.
        static constexpr int Children = 16;
        // A slot as it plays with the tree's toggles off.
        static constexpr unsigned Bit(TreeSlot slot) {
            return 1u << static_cast<unsigned>(slot);
        }

        // The same slot with the toggles on. A toggle's two branches name their nodes apart: Viktor's shot is "fire" from
        // the hip, which his jump gate names, and "ads" down the sights, which nothing names.
        static constexpr unsigned Toggled(TreeSlot slot) {
            return ToggledIdle << static_cast<unsigned>(slot);
        }

        // A node of the idle slot's toggled branch: Imani's charged flame stills her jump.
        static constexpr unsigned ToggledIdle = 1u << 16;
        // One of the stance a posture has of its own, as Makoa's ultimate.
        static constexpr unsigned Postured = 1u;
    };

    // One of the gates over the first-person jump additive, innermost first, and the jump its other branch plays instead while
    // it is turned away, as Viktor's shot swaps in add_fire_jump, add_fire_jump_apex and add_fire_land. Empty names where that
    // branch holds still. These additives are the set's bare differences, which layer against the branch's still one
    // (add_idle, its standing child) exactly as their whole-pose siblings do against the idle.
    struct JumpSwapNames {
        SlotGate gate;
        std::string up, upLoop, down, land, still;
        FallBlends blends;
        bool jumpsOnly = false; // m_bJumpOnly: no fall that didn't begin with a jump moves it.
    };

    struct JumpSwap {
        SlotGate gate;
        int up = -1, upLoop = -1, down = -1, land = -1, still = -1;
        FallBlends blends;
        bool jumpsOnly = false; // As JumpSwapNames's.
    };

    // The seconds a tree's posture node (TgAnimBlendByPosture) blends from its default child to that of another posture and
    // back: its SpecificChildBlendTimes for the pair, else its DefaultBlendTime, the class's 0.2 where it keeps none.
    struct PostureBlend {
        float in = 0.2f;
        float out = 0.2f;
    };

    // What the tree's toggles (TgAnimNodeToggleWithTransition) switch to while on, as Kinessa's scope: the stance, the clips
    // into it and back, and what a shot plays. Empty names where the tree has none or it is as with the toggle off.
    struct ToggleNames {
        // The alternate fire switches the toggles: the tree has them and holds no clip of its own for that device.
        bool withAltFire = false;
        StanceNames stance;
        std::string intro, outro;
        float blend = 0;     // The seconds the toggle with those two blends over.
        float turnBlend = 0; // And from the clip out to the clip in, when it is switched on again before that is over.
        SlotNames fire;
        ShotNames shots; // As TreeSlots::shots.
        // First person: the toggles over the run and jump additives blend over this long (TgAnimNodeBlendList's
        // DefaultBlendTime where the node keeps none), and one whose switched-on branch holds only a still additive
        // leaves no run or no jump while on, as Lex's slide has no jump.
        float additiveBlend = 0.25f;
        bool stillsRun = false;
        bool stillsJump = false;
        // The toggle over the jump additive holds a clip on the way in, which plays before its switched-on side does:
        // Sha Lin's add_draw, a still one, so neither jump shows while he draws.
        bool jumpAfterIntro = false;
    };

    // A branch of the tree's posture node (TgAnimBlendByPosture) of its own, by ETG_POSTURE number, as Grohk's ultimate is the
    // enraged posture: what it plays standing and running, clockwise from straight ahead, and the node's transition clips into
    // it from the default posture and back. Empty names where there is none.
    struct PostureNames {
        int posture = 0;
        std::string idle, intro, outro, moving;
        std::array<std::string, RunDirections> run;
        // The idle of a stance transitioner's other stance, which the posture rests in after every other support shot until
        // alternateReset seconds without one: Makoa's anchor on his other shoulder. Empty for none.
        std::string idleAlternate;
        float alternateReset = 0;
        // The seconds the node blends to this posture's child over (its ChildBlendTimes), and back to the default one's.
        float blend = 0;
        float blendToDefault = 0;
    };

    // One of the champion's own children of the device-slot node after the usual ones (TgAnimBlendByPaladinsCharacter's
    // CharacterSpecific slots), which plays as the device at an equip slot its node class names fires: Imani's flame cannon,
    // Koga's claw dash, Strix's flare, Nyx's aura reactivation, Tiberius's ult slam. Equip is 0 until that is read, and for
    // one the pawn's script plays at an event of the pawn's own (TgWeaponMeshActor.PlayCharSpecificAnim), whose ring code
    // pawnEvent is: Dredge as his portal takes him in and lets him out. One the weapon's form plays as it stops after
    // afterFire seconds of fire is 0 in both (TgDeviceForm_RaumInhand.CustomPostFire).
    struct DeviceSlotNames {
        int child = 0;
        std::uint8_t equip = 0;
        SlotNames names;
        SlotPlay play;
        std::uint8_t pawnEvent = 0;
        float afterFire = 0;
    };

    // A bone of an aim node's profile by name, as ChampionModel::AimBone.
    struct AimBoneName {
        std::string bone;
        ChampionModel::AimBone offsets;
        bool operator==(const AimBoneName&) const = default;
    };

    using AimNames = std::vector<AimBoneName>;

    // A joint one of the tree's controls keeps on a place of another, as ChampionModel::Reach: by as much as the clips under
    // some nodes show, or by what they leave when inverted.
    struct ReachNames {
        std::string joint;
        std::string target;
        ChampionModel::Reach how;
        bool inverted = false;
        std::vector<std::string> nodes;
    };

    struct HandReach {
        std::shared_ptr<const ChampionModel::Reach> how;
        bool inverted = false;
    };

    // What of the tree stands over a clip.
    struct ClipAim {
        int aim = -1;              // Which of the aim profiles, -1 for none.
        std::uint32_t reaches = 0; // The reaches whose nodes do, as bits.
    };

    // A first-person run additive the tree swaps in while an ability fires (TgAnimNodeBlendByAbilitySimple, or a device-slot
    // node over the run): Maeve's Prowl sprints on "add_sprint_*", Viktor's Hustle on "add_hustle_*".
    struct AbilityRunNames {
        std::uint8_t equip = 0;
        std::array<std::string, RunDirections> run;
        bool anew = false; // The node starts it over with the ability, and the usual runs after it (bPlayActiveChild).
    };

    // A drone the first-person tree poses on joints of its own (TgAnimBlendByChurchillDrone, Vivian's ultimate): the joint its
    // branch starts at and what its node plays inactive, as the ultimate spawns it, while it lives and as it dies.
    struct DroneNames {
        bool left = false;
        std::string joint, inactive, spawned, idle, destroyed;
    };

    struct Drone {
        bool left = false;
        int joint = -1, inactive = -1, spawned = -1, idle = -1, destroyed = -1;
        // The joints that carry this drone and no other, which the game's native node hides while it is inactive.
        std::vector<int> own;
    };

    constexpr std::size_t AbilitySlots = 4;

    // Joints, each with its branch, that a first-person tree gives a device-slot node of their own over the hands'
    // (TgAnimBlendPerBone). It plays the same clips by its own rules, as Kinessa's left arm goes on throwing her mine while
    // the right one shoots, or clips of its own, as Rei's spirit.
    struct SplitNames {
        std::vector<std::string> joints;
        bool inPlace = false; // As PartBlend's.
        unsigned slots = 0;   // A bit for each child the node has.
        std::array<SlotPlay, SlotPlay::Children> plays{};
        // The clips of an ability only it has where they aren't those of TreeSlots::slots, as Ruckus's shield stays up.
        std::array<SlotNames, AbilitySlots> abilities;
        // Its own shots, reload and draw, and what it stands in by the rounds left. Empty where they are the hands'.
        ShotNames shots;
        ReloadNames reload, draw, stands;
        // It shows only as it plays one of its slots (m_bSetStrengthFromAnimNode), as the balls of Buck's net.
        bool overHands = false;
    };

    // A joint one of the tree's skeletal controls rolls as the pawn travels (TgSkelCon_YagorathSpinner, the wheel of
    // Yagorath's travel form): by the engine's rotator about the control's axis in the joint's own frame, while one of the
    // clips plays, at degreesPerSecond times the pawn's speed's share of its fastest. An empty joint for none.
    struct RollNames {
        std::string joint;
        std::array<float, 3> axis{};
        float degreesPerSecond = 0;
        std::vector<std::string> clips;
    };

    // As RollNames. The model's loader fills in the degrees for each unit along the floor, from the pawn's fastest speed.
    struct Roll {
        int joint = -1;
        std::array<float, 3> axis{};
        float degreesPerSecond = 0;
        float degreesPerUnit = 0;
        std::vector<int> clips;
    };

    // The tree's control that turns the whole body to where it goes, by as much as some clips show, and how fast it follows
    // (TgSkelCon_RotateToVelocity): Moji's scamper, Imani's glide and many of the dances that can be walked in. The clips
    // name the control in their metadata, or play under the nodes it takes its strength from. None for a tree without one.
    struct MovementTurnNames {
        float rate = 0;
        std::vector<std::string> clips;
    };

    struct MovementTurn {
        float rate = 0;
        std::vector<int> clips;
        bool TurnsWith(int clip) const {
            return std::find(clips.begin(), clips.end(), clip) != clips.end();
        }
    };

    MovementTurn FindMovementTurn(const ChampionModel::Clips& clips, const MovementTurnNames& names);

    // How much of what a control of the tree does shows: `most` of it, by as much as some clips show, or by what they leave
    // when inverted (StrengthAnimNodeNameList).
    template<typename Clip>
    struct ControlStrengthOf {
        float most = 1;
        bool byClips = false;
        bool inverted = false;
        std::vector<Clip> clips;
    };

    using ControlStrengthNames = ControlStrengthOf<std::string>;
    using ControlStrength = ControlStrengthOf<int>;

    // A joint one of the tree's spinner controls (TgSkelCon_Spinner) turns in its own frame about an axis, by the engine's
    // rotator as RollNames: one set spinning in the package turns at its rate all along (Grohk's crystal, Inara's rocks);
    // Raum's and Ruckus's barrels, and those a device's form spins by name as it fires (Vivian's crystal, the stones in
    // Torvald's palm), speed up over spinUp seconds while that device fires and slow down over spinDown after. Any other
    // stands still. A clockwork one (TgSkelCon_ClockworkSpinner) turns for `turning` seconds and rests for `resting`.
    struct SpinnerNames {
        std::string joint;
        std::string name; // ControlName, lowercase, by which a device form finds it.
        std::array<float, 3> axis{};
        float degreesPerSecond = 0;
        bool spinning = false;
        std::uint32_t firingEquips = 0; // The equip slots, as bits, of the devices it spins with.
        float spinUp = 0;
        float spinDown = 0;
        float turning = 0;
        float resting = 0;
        ControlStrengthNames strength;
    };

    struct Spinner {
        int joint = -1;
        std::array<float, 3> axis{};
        float degreesPerSecond = 0;
        std::uint32_t firingEquips = 0;
        float spinUp = 0;
        float spinDown = 0;
        float turning = 0;
        float resting = 0;
        ControlStrength strength;
    };

    // A joint one of the tree's controls moves to and fro in a frame (TgSkelCon_OscillateTranslation), or turns so about an
    // axis of the model's (TgSkelCon_OscillateRotation), as far as `reach` along the engine's axes: in units or radians.
    struct SwayNames {
        std::string joint;
        std::string frame; // The joint it moves in the frame of, its own without one.
        bool turns = false;
        std::array<float, 3> reach{};
        float perSecond = 1;
        ControlStrengthNames strength;
    };

    struct Sway {
        int joint = -1;
        int frame = -1; // Its own joint where the names give none.
        bool turns = false;
        std::array<float, 3> reach{};
        float perSecond = 1;
        ControlStrength strength;
    };

    // A joint one of the tree's controls keeps as another stands (SkelControlSingleBone in that one's space), as
    // ChampionModel::Pose::JointLock: Ying's mirror and Kinessa's rifle always, Lex's guns while he slides or reloads.
    struct LockNames {
        std::string joint;
        std::string target;
        bool turnsOnly = false;
        float snapsAt = 0; // Whole from this strength on and nothing below it, 0 for one that blends.
        ControlStrengthNames strength;
    };

    struct Lock {
        int joint = -1;
        int target = -1;
        bool turnsOnly = false;
        float snapsAt = 0;
        ControlStrength strength;
    };

    // A clip the tree loops on a joint and all that hangs from it whatever the rest of the body does: the blades of an axe
    // of Terminus's, the eyes on a weapon of Jenos's and of Atlas's.
    struct PartLoopNames {
        std::string clip;
        std::string joint;
        float rate = 1;
    };

    struct PartLoop {
        int clip = -1;
        int joint = -1;
        float rate = 1;
    };

    // The joints each of four shots of Ruckus's throws back, in the order they do (TgDeviceForm_RuckusInhand.Fire).
    template<typename Joint>
    using Barrels = std::array<std::vector<Joint>, 4>;

    // The parts of a model that the tree moves by itself.
    struct MovingParts {
        std::vector<Spinner> spinners;
        std::vector<Sway> sways;
        std::vector<Lock> locks;
        std::vector<PartLoop> loops;
        Barrels<int> barrels;
    };

    // Which way a hit throws a player's own arms, as TgPlayerCamera.TakeHit numbers where it came from.
    enum class HitFrom {
        Front,
        Back,
        Left,
        Right,
        Count
    };

    // How a hit throws a joint about: waves in the model's space that die out.
    struct HitWaves {
        float seconds = 0;
        std::array<float, 3> turns{};     // Degrees of roll, pitch and yaw.
        std::array<float, 3> turnRates{}; // Radians a second.
        std::array<float, 3> moves{};     // Units along the engine's axes.
        std::array<float, 3> moveRates{};
    };

    // Each hit draws every value anew between the two.
    struct HitWavesRange {
        HitWaves least;
        HitWaves most;
    };

    // A control of a first-person tree that throws a joint about with all that hangs from it (TgSkelCon_HitReaction).
    template<typename Joint>
    struct HitReactionOf {
        Joint joint{};
        std::array<HitWavesRange, static_cast<std::size_t>(HitFrom::Count)> from{}; // By the side a hit comes from.
    };

    using HitReactionNames = HitReactionOf<std::string>;
    using HitReaction = HitReactionOf<int>;

    // The tree's turn in place (TgAnimTurnInPlace). Standing, the legs keep their facing as the player turns and the upper
    // body turns back to where they look; once the turn passes a transition's angle less the threshold, that transition's
    // clip steps the legs round while the turn left winds down by the angle over the clip. Angles in degrees, right
    // positive; times in seconds. No transitions where the tree has no such node or turns nothing.
    template<typename Clip>
    struct TurnInPlaceOf {
        struct Transition {
            float degrees = 0;
            Clip clip{};
        };
        std::vector<Transition> transitions;
        float threshold = 22.5f; // TransitionThresholdAngle.
        float blend = 0.1f;      // TransitionBlendTime, in and out of a transition's clip.
        // m_fChooseNewTransitionPercent: the share of a transition's clip before which the turn can switch to another.
        float switchShare = 0.5f;
        bool Any() const {
            return !transitions.empty();
        }
    };

    using TurnNames = TurnInPlaceOf<std::string>;
    using TurnInPlace = TurnInPlaceOf<int>;

    // What a champion stands, runs and jumps in while out of combat, where the tree keeps that apart
    // (TgAnimNodeBlendByCombatWithTransition): Azaan comes down to the ground and Vora lets her scythe hang. The stance's
    // idle is empty, or -1, for none.
    template<typename StanceKind, typename Turn>
    struct CalmOf {
        StanceKind stance;
        Turn turn;
        float blend = 0; // Seconds, into it and out of it.
        // Its settling and its lead-in are the way out of combat: they play once as that ends, not each time the player
        // stands or sets off.
        bool settlesOnce = false;
    };

    using CalmNames = CalmOf<StanceNames, TurnNames>;
    using Calm = CalmOf<Stance, TurnInPlace>;

    // A blend of the tree over parts of the body (TgAnimBlendPerBone): its target goes over its source from these joints down.
    struct PartBlend {
        std::vector<std::string> joints;
        float weight = 1;
        bool inPlace = false; // Blends a joint's turn against its parent's and not in the model's space (bForceLocalSpaceBlend).
        bool operator==(const PartBlend&) const = default;
    };

    // Where in the tree a clip plays: the part blends above it, by their place in TreeSlots::partBlends, each with whether it
    // is on the target's side.
    using BlendSides = std::vector<std::pair<int, bool>>;

    // One of the clips the tree plays with a slot, on the parts of the body that don't go on moving as they would without it.
    struct BodyClipNames {
        std::string clip;
        // The clips of one direction node, which keep one time, share a number. -1 for a clip of its own.
        int set = -1;
        bool withRun = false; // A run of the slot's own under it, in step with the usual one.
        unsigned nodes = 0;   // Of the slot nodes that play it (SlotPlay::nodes), with all that hold the same slots by the same rules.
        // For each way the body goes, all the places it plays at (into TreeSlots::places), -1 for none.
        std::array<int, ChampionModel::BodyWay::Count> at{};
        bool operator==(const BodyClipNames&) const = default;
    };

    // What the tree plays together while one of its device slot nodes' children does, one for each part of a chain, fire
    // mode or stance it holds.
    struct BodyPlayNames {
        int child = 0; // As TreeSlot, and as DeviceSlotNames::child past those.
        std::vector<BodyClipNames> clips;
        bool operator==(const BodyPlayNames&) const = default;
    };

    struct TreeSlots {
        std::array<SlotNames, static_cast<std::size_t>(TreeSlot::Count)> slots;
        std::vector<SpinnerNames> spinners;
        std::vector<SwayNames> sways;
        std::vector<LockNames> locks;
        std::vector<PartLoopNames> loops;
        Barrels<std::string> barrels;
        // The rate each clip plays at that a node plays at one of its own, where nothing fits it to a time.
        std::map<std::string, float> rates;
        RollNames roll; // Third person only.
        TurnNames turn; // Third person only.
        // Third person only: what a node over the whole stance plays by the state its device's Generic2 sets, the first the
        // stance itself (TgAnimNodeBlendBySevenLatch): VII hangs from the wall he latched onto, and pulls an enemy in.
        std::vector<SlotNames> stanceStates;
        // First person only.
        std::vector<AbilityRunNames> abilityRuns;
        std::string nodeClass; // The device-slot node's class, lowercase.
        std::vector<DeviceSlotNames> deviceSlots;
        // What firing plays in each of the weapon's fire modes, when the tree picks by mode: Seven's burst, mag dump and
        // automatic fire, Vora's stages, Viktor's Burst talent. Empty when it doesn't.
        std::vector<SlotNames> fireModes;
        ShotNames shots; // Empty for a weapon fired by holding or charging, whose clips the fire slot and fireByCharge name.
        std::vector<PostureNames> postures;
        // First person only: the run additive's (add_run_*) clips by direction as its direction node names them, which aren't
        // always the ones named for the direction (Vora's runs forward right on add_run_r). Empty where it names none.
        std::array<std::string, RunDirections> runAdditives;
        HandGates gates;                      // First person only.
        std::vector<JumpSwapNames> jumpSwaps; // First person only.
        // First person: the jump additive's fall node. Third person: the fall node of the idle slot's stance.
        FallBlends fallBlends;
        PostureBlend helplessBlend;                 // First person only, to the stunned child.
        std::vector<HitReactionNames> hitReactions; // First person only.
        // First person only: the clip the tree's slow-fall node (TgAnimNodeBlendBySlowFall) puts in the idle's place, as
        // Androxus glides, and the seconds it blends over. Empty without such a node.
        std::string glide;
        float glideBlend = 0;
        std::vector<DroneNames> drones; // First person only, the left first.
        std::vector<SplitNames> splits; // First person only.
        // Whether the tree could be read. Without it the plays keep the class's defaults and the rest stays empty.
        bool read = false;
        std::array<SlotPlay, static_cast<std::size_t>(TreeSlot::Count)> plays;
        StanceNames stance; // What the idle slot plays.
        CalmNames calm;     // Third person only.
        // By the clip a stance runs straight ahead on, in first person its additive.
        std::map<std::string, Gait> gaits;
        // Third person only: by the idle they break.
        std::map<std::string, IdleBreakNames> idleBreaks;
        // Third person only: what the idle slot's speed node plays where its children are plain loops (AnimNodeBlendBySpeed),
        // each with the speed along the floor it plays whole at, as Imani's dragon flies slower and faster. And the clip
        // of the tree's introduction node (TgAnimNodeBlendByIntroduction, or TgAnimBlendByBuffMonsterIntro as Io's Luna has
        // one), which a pawn plays once as it arrives.
        std::vector<std::pair<float, std::string>> stanceBySpeed;
        std::string introduction;
        // What the movement ability's switch plays once it is on: Luna's end of a rush that hit someone
        // (TgDevice_GuardianStunRush.ForwardedPawnTouch). Empty for a slot that is no such switch.
        std::string movementSwitched;
        // What the tree's root plays once its pawn is destroyed (AnimNodeBlendByProperty on m_bInDestroyedState), as
        // Barik's turret folds up. Empty without such a node.
        std::string destroyed;
        // What a pawn's fire node (TgAnimBlendByFire) plays in place of its idle as its in-hand device fires, and the
        // clip's own rate there: Barik's turret. Empty without such a node.
        std::string pawnFire;
        float pawnFireRate = 1;
        // What the tree's physics node plays in PHYS_Custom (Koga's wall climb), and in the swapped stance where an ability
        // node under it picks one (his claws). Empty without such a node.
        std::string climb, swappedClimb;
        // What the tree's booster nodes (TgAnimNodeBlendByDrogozFlying) play in their flying child in place of the idle
        // slot's standing and running clips, the seconds of booster use the node looks back over
        // (m_fBoosterRelevancyWindow) and the seconds it blends between the two over. Empty without such a node.
        StanceNames flying;
        float flyingWindow = 0;
        float flyingBlend = 0;
        ReloadNames reload;
        ReloadNames draw; // First person only.
        // What a weapon just made blends out of as it is drawn, and over how long, as its tree was saved in the middle of
        // that: Makoa's cannon comes up out of a swing of his ultimate's anchor. First person only.
        std::pair<std::string, float> drawnFrom;
        std::vector<OwnDrawNames> ownDraws; // First person only.
        ToggleNames toggled;
        // What the shot of a weapon charged by holding plays by how far the charge got (TgAnimBlendByPercent): each clip
        // with its share of a full charge, in the node's order. The same for the support device, as Imani's fire stance.
        std::vector<std::pair<float, std::string>> fireByCharge, supportByCharge;
        // What the support device's plays in a row show where its slot steps through stances (Koga's claws strike 02, 01,
        // 03, then 02 again), each within supportStanceReset seconds of the one before. Empty for a slot that doesn't.
        std::vector<std::string> supportStances;
        float supportStanceReset = 0;
        // Third person only: the profiles of the tree's aim nodes (TgAnimNodeAimOffset), each once, and the one each clip plays
        // through, -1 for none: most reloads and breaks of an idle don't follow the aim, and Imani's flame cannon leans her
        // whole body by a profile of its own.
        std::vector<AimNames> aims;
        std::vector<ReachNames> reaches; // Third person only.
        std::map<std::string, ClipAim> clipAims;
        // Third person only: what of the body each slot's clips show on.
        std::vector<PartBlend> partBlends;
        std::vector<std::vector<BlendSides>> places;
        std::vector<BodyPlayNames> bodyPlays;
        const SlotNames& operator[](TreeSlot slot) const {
            return slots[static_cast<std::size_t>(slot)];
        }

        const SlotPlay& PlayOf(TreeSlot slot) const {
            return plays[static_cast<std::size_t>(slot)];
        }
    };

    // What a fall node plays once as the rise slows below velocity (its m_fPreDownVelocity) before its fall loops from the
    // clip's end. -1 for none.
    struct FallApex {
        int clip = -1;
        float velocity = 0;
    };

    constexpr std::size_t MostAnimStates = 5;
    // The same as clips, -1 where there is none: start plays once, hold after it, over and over while the
    // device is in use when it loops and once when it doesn't, and end once the use is over.
    struct AbilityClips {
        int start = -1, hold = -1, end = -1;
        int fire = -1;                                           // Over the hold on each of the device's shots.
        int secondStance = -1, secondStanceHold = -1;            // As SlotNames's.
        int takeOff = -1, jumpUp = -1, jumpDown = -1, land = -1; // As SlotNames's, in place of the hold.
        FallApex apex;
        FallBlends fallBlends;
        bool airOnly = false, risesOnEntry = false;    // As SlotNames's.
        int caught = -1, caughtHold = -1, missed = -1; // As SlotNames's.
        int pull = -1, missedEnd = -1, invalid = -1, invalidEnd = -1;
        bool drags = false;
        bool endsOnGeneric1 = false; // As SlotNames's.
        int letGo = -1;              // As SlotNames's.
        bool aims = false;
        // As SlotNames::states.
        struct StateClips {
            int start = -1, hold = -1;
            bool Any() const {
                return start >= 0 || hold >= 0;
            }
        };
        std::array<StateClips, MostAnimStates> states{};
        int stateOnFire = -1, stateOnHit = -1, stateInAir = -1;
        bool fireStateNeedsHit = false;
        std::uint8_t stateFlash = 0x50;
        bool holdLoops = false;
        std::vector<SpinPartOf<int>> spun; // As SlotNames's, a clip of -1 for none.
        int overJoint = -1;                // As SlotNames::overJoint, -1 for none.
        // A stance transitioner's other child, -1 where there is none. The node moves on to its next stance as it plays and
        // is back at its first after alternateReset seconds without a play, so a row's first use plays these.
        int startAlternate = -1, holdAlternate = -1, endAlternate = -1;
        float alternateReset = 0;
        int startWhileUsed = -1, holdWhileUsed = -1, endWhileUsed = -1; // As SlotNames's.
        int usedAbility = -1;
        std::array<int, RunDirections> startToward{-1, -1, -1, -1, -1, -1, -1, -1}; // As SlotNames's.
        int startStanding = -1;
        float startTurnRate = 0;
        bool Any() const {
            return start >= 0 || hold >= 0;
        }

        bool Alternates() const {
            return startAlternate >= 0 || holdAlternate >= 0 || endAlternate >= 0;
        }

        // Whether a clip of the chain is the one a direction node blends.
        bool GoesByDirection(int clip) const {
            return startTurnRate > 0 && clip >= 0 && clip == (start >= 0 ? start : hold);
        }

        bool ByState() const {
            for (const StateClips& state : states)
                if (state.Any()) return true;
            return false;
        }

        // The chain as the transitioner's other child plays it.
        AbilityClips Alternated() const {
            AbilityClips other = *this;
            if (startAlternate >= 0) other.start = startAlternate;
            if (holdAlternate >= 0) other.hold = holdAlternate;
            if (endAlternate >= 0) other.end = endAlternate;
            return other;
        }

        // The chain while the ability at usedAbility is in use.
        AbilityClips WhileUsed() const {
            AbilityClips other = *this;
            other.start = startWhileUsed;
            other.hold = holdWhileUsed;
            other.end = endWhileUsed;
            return other;
        }
    };

    // As DeviceSlotNames.
    struct DeviceSlot {
        std::uint8_t equip = 0;
        AbilityClips chain;
        SlotPlay play;
        // As DeviceSlotNames's.
        int child = -1;
        std::uint8_t pawnEvent = 0; // The same.
        float afterFire = 0;
    };

    // Alternate fire, Q, F and ultimate, in the tree's order.
    using AbilityChains = std::array<AbilityClips, AbilitySlots>;
    constexpr std::array<unsigned, AbilitySlots> AbilityEquipSlotOf = {16, 3, 4, 2};

    // How a clip scales a joint through the tree's skeletal controls, as Maeve's throws hide each blade while it flies:
    // keys of seconds into the clip and a scale, read from the clip's bone-scale metadata.
    struct ScaleNames {
        std::string clip, joint;
        std::vector<std::pair<float, float>> keys;
        // How far the joint goes in the model's space for each time its own size it grows, in engine units: Kinessa's rifle
        // comes to her eye three times as large.
        std::array<float, 3> move{};
    };

    // The value of keys, seconds and a value each in order of their time, at a moment: held before the first and after the last,
    // and evenly between two. Not for none.
    float KeyedAt(std::span<const std::pair<float, float>> keys, float seconds);

    // A clip of -1 is the scale the tree holds the joint at while no clip keys it, kept only when that isn't its own size.
    struct ScaleKeys {
        int clip = -1, joint = -1;
        std::vector<std::pair<float, float>> keys; // In order of their time.
        std::array<float, 3> move{};               // As ScaleNames.
        // With a clip of -1, the ability in whose posture alone it holds, its keys counted from the posture's start.
        int posture = -1;
        float At(float seconds) const;
    };

    // A recorded posture the tree plays a stance of its own in, with the clips into it and back to the default posture.
    struct PostureStance {
        int posture = 0;
        Stance stance;
        int intro = -1, outro = -1;
        int moving = -1;        // First person: what moving plays instead of the idle.
        int idleAlternate = -1; // As PostureNames.
        float alternateReset = 0;
        float blend = 0;
        float blendToDefault = 0;
    };

    // What the tree moves by itself on the joints this body has.
    MovingParts FindMovingParts(const ChampionModel::Clips& clips, const TreeSlots& slots);
    // A joint the tree holds hidden is never brought out in the usual stance's clips, which every other move falls back to.
    std::vector<ScaleKeys> FindScales(const ChampionModel::Clips& clips, const std::vector<ScaleNames>& names, const AbilityChains& abilities = {}, std::span<const Stance> postures = {}, std::span<const PostureStance> treePostures = {}, const Stance& usual = {});
    struct ReloadClip {
        int clip = -1;
        ReloadWhen when;
    };

    // The tree's reload. No clips where the tree has none or couldn't be read: the stance's own clip then plays, as names found it.
    struct Reload {
        std::vector<ReloadClip> clips;
        DurationFit fit;
    };

    using OwnDraw = OwnDrawOf<Reload>;

    // The tree's toggles while on. The stance's idle is -1 when the tree has no such stance, and its other clips are the
    // usual stance's where it has none of its own.
    struct Toggled {
        bool withAltFire = false;
        Stance stance;
        int intro = -1, outro = -1;
        float blend = 0, turnBlend = 0; // As ToggleNames's.
        // First person: the slot of a shot holds the clip out too, which goes at its own pace there, as Kinessa's rifle
        // comes down from her eye after a shot.
        bool outByShot = false;
        int fire = -1;
        Shots shots; // As TreeSlots::shots.
        DurationFit fireFit;
        // The fire is a channel's loop with no start (Viktor's and Vivian's "ads_fire"), which runs through the refires
        // while the weapon fires and stops with it.
        bool fireLoops = false;
        // As ToggleNames's.
        float additiveBlend = 0.25f;
        bool stillsRun = false;
        bool stillsJump = false;
        bool jumpAfterIntro = false;
    };

    // What both viewpoints' moves take from the tree's device-slot node and its fire and reload branches.
    struct TreePlays {
        bool read = false; // False leaves the plays at the class's defaults and shots timed as before trees were read.
        SlotPlay fire, reload;
        std::array<SlotPlay, AbilitySlots> abilities; // As AbilityChains.
        DurationFit fireFit;
        bool fireLoops = false; // The fire slot's own clip is a loop, which goes on while the weapon fires.
        Shots shots;            // As TreeSlots::shots. Third person, only where the tree picks among several.
        Reload reloads;
        // First person: what raises the weapon as the hands come back into view.
        SlotPlay draw;
        Reload draws;
        std::pair<int, float> drawnFrom{-1, 0.0f}; // As TreeSlots's.
        std::vector<OwnDraw> ownDraws;
        Toggled toggled;
        SlotPlay support;
        std::vector<std::pair<float, int>> fireByCharge, supportByCharge; // As TreeSlots's.
        std::vector<int> supportStances;                                  // As TreeSlots's.
        float supportStanceReset = 0;
        // The seconds a full charge of the held weapon and of the support device take (property 1757 over the rate, 1758),
        // 0 for one that isn't charged. The model's loader fills them in.
        float chargeSeconds = 0, supportChargeSeconds = 0;
        // The equip slot of a gun an ability puts in the hand, whose shots play the ability's fire clip as the weapon's do:
        // Androxus's Accursed Arm's at the support slot. 0 for none. The model's loader fills it in.
        std::uint8_t abilityGunEquip = 0;
        // Only the first shot of the weapon's bursts plays the clip: the Starts of the others carry no refire time. The model's
        // loader fills it in.
        bool playsBurstsOnce = false;

        bool PlaysShot(float refire) const {
            return !playsBurstsOnce || refire > 0;
        }

        // The equip slots, as bits, of the devices whose dash moves as in flight and ends with all of its speed gone, which
        // leaves the player falling for a moment on the ground as well. The model's loader fills them in.
        std::uint32_t haltingDashes = 0;
        // The ability whose button throws Bomb King's Poppy Bomb and sets off one that lies there, -1 in any other's trees, and
        // the one whose slot a press that sets it off plays. Only his own game knows such a press and shows the detonator's in
        // his hands, others see him throw.
        int throwsBomb = -1;
        int setsOffBomb = -1;
        // What the tree's idle slot plays standing, running and in a jump, -1 where it names no clip of the set.
        Stance stance;
        std::vector<std::pair<int, float>> rates;         // As TreeSlots's.
        std::vector<std::pair<float, int>> stanceBySpeed; // As TreeSlots's.
        int introduction = -1;                            // As TreeSlots's.
        int movementSwitched = -1;                        // As TreeSlots's.
        int destroyed = -1;                               // As TreeSlots's.
        int pawnFire = -1;                                // As TreeSlots's.
        float pawnFireRate = 1;
        // As TreeSlots's: what stands in for the stance's idle and runs on the booster. Its idle is -1 for a tree without.
        Stance flying;
        float flyingWindow = 0;
        float flyingBlend = 0;
        // The equip slot of the device whose form tells the booster nodes when it starts and stops (TgDeviceForm_Booster),
        // 0 until the champion's devices are read and for a champion without one.
        std::uint8_t flyingEquip = 0;
    };

    // As BodyPlayNames.
    struct BodyPlay {
        struct Shown {
            int clip = -1;
            int set = -1;
            bool withRun = false;
            int part = -1; // Into Moves::bodyParts.
        };
        // What some of its slot nodes (BodyClipNames::nodes) show of it.
        struct On {
            unsigned nodes = 0;
            std::vector<Shown> clips;
            int whole = -1; // The part its clips take together.
        };
        int child = 0;
        // All of its nodes first, then each run of them in the order of Moves::slotNodes, for while others play something else.
        std::vector<On> on;
    };

    struct Moves {
        Stance stance;
        // What a weapon swap changes to, as Koga's claws and Strix's pistol. Its run[0] is -1 when there is no swap.
        Stance swapped;
        Calm calm; // Goes over `stance` out of combat.
        Soar soar;
        AbilityChains abilities;
        AbilityClips support; // What the support device's shots play (TreeSlot::Support).
        std::vector<DeviceSlot> deviceSlots;
        // A stance an ability holds the whole body in while in use, as Makoa crawls behind his shell: its idle is the
        // ability's held clip and it runs on clips named alike ("ability_03_idle", "ability_03_run_f"). Or the legs under
        // an ability that plays over part of the body (SlotNames::legs), under which its clips go on showing. Run[0] is -1
        // for none.
        std::array<Stance, AbilitySlots> postures;
        std::vector<PostureStance> treePostures;
        std::vector<AbilityClips> stanceStates; // As TreeSlots::stanceStates.
        // By the mode a shot records, from 0. One entry holds the tree's channel for a weapon fired by holding, as Raum's.
        std::vector<AbilityClips> fireModes;
        std::vector<ScaleKeys> scales;
        Roll roll;
        MovementTurn movementTurn;
        MovingParts parts;
        TurnInPlace turn;
        FallBlends fallBlends; // As TreeSlots::fallBlends.
        TreePlays tree;
        // A dance's clips are its emote item's own set (ChampionAssets::Emote). One champion keeps one in this set, which plays when those aren't there.
        int emote = -1;
        // As TreeSlots::aims, and for each clip which of them it plays through. Clips the tree doesn't have go by the stance's.
        // Empty where the tree's aim nodes couldn't be read, and the stance's aim clips then stand in.
        std::vector<std::shared_ptr<const ChampionModel::AimProfile>> aims;
        std::vector<HandReach> reaches; // As TreeSlots::reaches, those without their joints with none.
        std::vector<ClipAim> clipAims;
        // Where a clip for the upper body starts. -1 when the body has no spine, as Yagorath's.
        int upperBody = -1;
        // Where a slot's clip for the upper body shows, or one for an arm alone.
        int chest = -1;
        std::array<int, 2> arms{-1, -1};
        // Which parts of the body the slots' clips show on, and the part of a clip the tree doesn't have: all of a body that
        // stands, the upper one of any other.
        std::shared_ptr<const ChampionModel::BodyParts> bodyParts;
        std::vector<BodyPlay> bodyPlays;
        // The slot nodes that settle apart (BodyClipNames::nodes), the fullest last. Empty for a tree that couldn't be read.
        std::vector<unsigned> slotNodes;
        int usualPart = -1;
        // A single run clip has no way of showing sideways, so the model turns to where it goes.
        bool facesMovement = false;
    };

    Moves Find(const ChampionModel::Clips& clips, const TreeSlots& slots);
    // Fills in the body's parts and plays, once the rest is there. Defined in MatchLedgerChampionBodyPlays.cpp.
    void FindBodyPlays(Moves& moves, const ChampionModel::Clips& clips, const TreeSlots& slots);

    // A mount's clips, or its rider's, which name theirs the same with "mount_" in front, and how its tree plays them. The
    // trees of one kind of mount agree on that, and so do those of all champions.
    struct Ride {
        // Run is forward only, at 0, for a mount that turns to where it goes.
        Stance stance;
        FallBlends fallBlends;
        // Leaning into a turn of the look, as differences from the centre clip: all the way at fullLean degrees a second,
        // which the lean follows at leanRate (TgAnimNodeAimOffset_Charge).
        int leanCentre = -1, leanLeft = -1, leanRight = -1;
        float fullLean = 270;
        float leanRate = 4;
        // How fast the mount turns to where it goes, or to where its rider looks.
        float headingRate = 20;
        // Ridden on a seat of its own and not at the pawn's own place.
        bool seated = false;
        bool TurnsToMovement() const {
            return stance.run[4] < 0;
        }
    };

    Ride FindMountRide(const ChampionModel::Clips& clips, bool seated);
    Ride FindRiderRide(const ChampionModel::Clips& clips, const Ride& mount);

    // What a first-person clip does. Names decide what they can and the tree's slots the rest.
    struct HandMoves {
        Stance stance;
        Stance swapped; // Its idle is -1 when there is no swap.
        AbilityChains abilities;
        AbilityClips support; // As Moves::support.
        std::vector<DeviceSlot> deviceSlots;
        std::vector<AbilityClips> fireModes;
        std::vector<ScaleKeys> scales;
        TreePlays tree;
        std::vector<PostureStance> treePostures; // As Moves::treePostures: Makoa's ultimate holds the anchor.
        struct AbilityRun {
            std::uint8_t equip = 0;
            std::array<int, RunDirections> run{};
            bool anew = false;
        };

        // As TreeSlots::abilityRuns.
        std::vector<AbilityRun> abilityRuns;
        HandGates gates;
        std::vector<JumpSwap> jumpSwaps; // As TreeSlots::jumpSwaps.
        FallBlends fallBlends;           // As TreeSlots::fallBlends.
        PostureBlend helplessBlend;      // As TreeSlots::helplessBlend.
        std::vector<HitReaction> hitReactions;
        int glide = -1; // As TreeSlots::glide.
        float glideBlend = 0;
        std::vector<Drone> drones; // As TreeSlots::drones.
        MovingParts parts;
        // As TreeSlots::splits, with what the node plays as this struct has it for the hands'.
        struct Split {
            int part = 0; // Its joints, into splitParts.
            AbilityChains abilities;
            AbilityClips support;
            std::vector<DeviceSlot> deviceSlots;
            TreePlays tree;
            bool shoots = false;
            bool reloads = false;
            bool overHands = false;
            bool ownWeapon = false; // Its shots, reload or draw aren't the hands'.
            Reload stands;
        };

        std::vector<Split> splits;
        std::shared_ptr<const ChampionModel::BodyParts> splitParts;
    };

    HandMoves FindHands(const ChampionModel::Clips& clips, const TreeSlots& slots);
    // Fills in the splits and their parts, once the rest is there.
    void FindSplits(HandMoves& moves, const ChampionModel::Clips& clips, const TreeSlots& slots);
} // namespace MatchLedger::ChampionMoves
