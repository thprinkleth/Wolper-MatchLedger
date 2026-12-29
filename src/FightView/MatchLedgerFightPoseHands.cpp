#include "FightView/MatchLedgerFightPoseInternal.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <numbers>
#include <optional>
#include <ranges>
#include <tuple>
#include <type_traits>
#include <vector>
#include "FightView/MatchLedgerFightAim.h"

namespace MatchLedger::FightPose {
    namespace {
        using namespace Detail;

        // The one of two stances they stand in, by whether the Q's device is in use on the doings' clock.
        const Stance& HandStanceAt(const ChampionMoves::HandMoves& moves, const Doings& doings, const TrackRecord& point, float doingsClock) {
            constexpr int Q = 1;
            const bool swapped = doings.abilities[Q].empty() ? (point.flags & TrackActiveQ) != 0 : InUseAt(doings, Q, doingsClock);
            return swapped && moves.swapped.idle >= 0 ? moves.swapped : moves.stance;
        }

        // The point whose posture they are in after one: the next can show already what changed before it.
        int PostureIndexAt(std::span<const TrackRecord> points, int index, float clock, const Doings& doings) {
            return index + 1 < static_cast<int>(points.size()) && BeganAt(doings, points[index + 1]) <= clock ? index + 1 : index;
        }

        // Every helpless posture has the one clip in the first-person tree.
        float HelplessStart(std::span<const TrackRecord> points, int index, const Doings& doings) {
            int first = index;
            while (first > 0 && Helpless(points[first - 1]) && points[first].at - points[first - 1].at <= LongestTrackGap)
                --first;
            return BeganAt(doings, points[first]);
        }

        // When the posture a point is in began. One helpless posture can follow another, as a pull follows a lift.
        float PostureStart(std::span<const TrackRecord> points, int index, const Doings& doings) {
            const auto postureOf = [](const TrackRecord& point) { return (point.flags >> TrackPostureShift) & TrackPostureMask; };
            int first = index;
            while (first > 0 && postureOf(points[first - 1]) == postureOf(points[index]) && points[first].at - points[first - 1].at <= LongestTrackGap)
                --first;
            return BeganAt(doings, points[first]);
        }

        struct Helplessness {
            float share = 0; // How far the posture node has blended to its stun child.
            float began = 0;
        };

        // The posture node blends to the stun as it begins and back as it ends, from as far as it had come.
        Helplessness HelplessAt(std::span<const TrackRecord> points, int index, float clock, const ChampionMoves::PostureBlend& blend, const Doings& doings) {
            if (Helpless(points[index])) {
                const float began = HelplessStart(points, index, doings);
                return {Blended(blend.in, clock - began), began};
            }
            for (int back = index; back > 0 && clock - points[back].at < blend.out; --back) {
                if (!Helpless(points[back - 1]) || points[back].at - points[back - 1].at > LongestTrackGap) continue;
                const float began = HelplessStart(points, back - 1, doings), over = BeganAt(doings, points[back]);
                if (const float at = over + doings.lead; at < doings.drawn && at > doings.hidden + RecentlyDrawn) return {};
                return {Blended(blend.in, over - began) * (1 - Blended(blend.out, clock - over)), began};
            }
            return {};
        }

        // The game's camera pulls back on a mount and while polymorphed.
        bool SeenFromOutside(const TrackRecord& point) {
            return Polymorphed(point) || ((point.flags >> TrackPostureShift) & TrackPostureMask) == TrackPostureMounted;
        }

        // Since when the idle of the hands' stance has been in the tree, not before `since`: what they did last, a posture and
        // the view from outside all took it out. -FLT_MAX for longer ago than is looked.
        float IdleSince(const ChampionAssets::Hands& hands, const Stance& stance, const Doings& doings, std::span<const TrackRecord> points, int index, float clock, float lead, float since) {
            const float from = clock - LongestLook;
            since = (std::max)(since, DoneBy(*hands.clips, hands.moves, stance, doings, from + lead, clock + lead) - lead);
            const auto postureOf = [](const TrackRecord& point) { return (point.flags >> TrackPostureShift) & TrackPostureMask; };
            int first = index;
            while (first > 0 && points[first].at > (std::max)(since, from) && points[first].at - points[first - 1].at <= LongestTrackGap && !SeenFromOutside(points[first - 1]) && postureOf(points[first - 1]) == postureOf(points[index]))
                --first;
            since = (std::max)(since, points[first].at);
            return since > from ? since : -FLT_MAX;
        }

        // The tree adds these over whatever the hands are doing, as a difference from `standing`, the idle of the stance the
        // runs are of (the set's add_run_f is run_f less that idle's first frame).
        void AddHandRun(Pose& pose, const Clips& clips, const Stance& stance, int standing, const Running& running, float played, float weight) {
            if (stance.run[0] < 0) return;
            const float stride = StrideAt(clips, stance.run, stance.gait, played);
            for (auto run = stance.run.begin(); run != stance.run.end(); ++run) {
                // Directions without a clip of their own go by another's.
                if (std::find(stance.run.begin(), run, *run) != run) continue;
                float share = 0;
                for (std::size_t direction = 0; direction < stance.run.size(); ++direction)
                    if (stance.run[direction] == *run) share += running.toward[direction];
                share *= running.share * weight;
                if (share >= FaintestLayer) pose.Add({*run, stride * SecondsOf(clips, *run), share, -1, standing});
            }
        }

        // Tells `each` the stretches (from, to) from a moment on that the physics node above the run additive
        // (TgAnimNodeBlendByPhysics) shows its still child for, in the air or on a dash, oldest first.
        template<typename Each>
        void EachStill(std::span<const TrackRecord> points, int index, float since, const ChampionMoves::HandGates& gates, const FallEvents& events, const Each& each) {
            // The recording names every physics but walking and falling.
            const auto stills = [&gates](const TrackRecord& point) {
                if (Falling(point)) return gates.fallStillsRun;
                const bool walks = ((point.flags >> TrackPhysicsShift) & TrackPhysicsMask) == 0;
                return gates.dashStillsRun && !walks;
            };
            const auto joined = [points](int at) { return at > 0 && at < static_cast<int>(points.size()) && points[at].at - points[at - 1].at <= LongestTrackGap; };
            // Between a point and the one before it: a dash's points tell no more than that.
            const auto changes = [&](int at) { return stills(points[at - 1]) && stills(points[at]) ? points[at].at : (points[at - 1].at + points[at].at) / 2; };
            float from = -FLT_MAX, to = -FLT_MAX;
            const auto add = [&](float began, float ended) {
                if (began > to) {
                    if (to > from) each(from, to);
                    from = began;
                }
                to = (std::max)(to, ended);
            };

            // The point ahead tells of a change since the one the player is at.
            const int last = joined(index + 1) ? index + 1 : index;
            const auto after = std::ranges::upper_bound(points.first(static_cast<std::size_t>(last) + 1), since, {}, &TrackRecord::at);
            for (int at = (std::max)(static_cast<int>(after - points.begin()) - 1, 0); at <= last; ++at) {
                if (!stills(points[at])) continue;
                if (!Falling(points[at])) {
                    add(joined(at) ? changes(at) : points[at].at, joined(at + 1) ? changes(at + 1) : points[at].at);
                    continue;
                }
                const FallSpan fall = FallAround(points, at, 0, events);
                float began = fall.start;
                for (const FallSpan::Rise& rise : std::span(fall.rises).first(fall.riseCount)) {
                    if (rise.landed == FLT_MAX) continue;
                    add(began, rise.landed);
                    began = rise.from;
                }
                add(began, fall.end);
                while (at < last && points[at + 1].at < fall.end)
                    ++at;
            }
            if (to > from) each(from, to);
        }

        // How far the physics node above the run additive has blended the run out. Coming back into the tree, at inTree, it has
        // its child in use whole at once (bForceChildFullWeightWhenBecomingRelevant).
        float StilledByPhysics(std::span<const TrackRecord> points, int index, float clock, const ChampionMoves::HandGates& gates, const FallEvents& events, float inTree) {
            constexpr std::size_t Running = 0, Stilled = 1;
            // The node blends for less.
            constexpr float Shows = 2;
            BlendList<2> node(Running);
            const auto turnTo = [&](std::size_t child, float at) {
                if (at <= clock) node.Switch(child, at, at <= inTree ? 0 : gates.fallBlend);
            };
            EachStill(points, index, clock - Shows, gates, events, [&](float from, float to) {
                turnTo(Stilled, from);
                turnTo(Running, to);
            });
            node.AdvanceTo(clock);
            return node.Weight(Stilled);
        }

        // How long the run additive has played since it began anew. Its time stands still while the nodes above it show none of
        // it: the speed's, and over that the physics', which each blend it out over a time of their own. A player who comes
        // back has a tree made anew.
        float RanFor(std::span<const TrackRecord> points, int index, float clock, const ChampionMoves::Gait& gait, const ChampionMoves::HandGates& gates, const FallEvents& events, float since, float inTree) {
            // Both nodes have blended by `since` from wherever they were.
            const float start = (std::max)(inTree, since - gates.fallBlend - gait.toStand);
            const auto after = std::ranges::upper_bound(points.first(static_cast<std::size_t>(index) + 1), start, {}, &TrackRecord::at);
            int at = (std::max)(static_cast<int>(after - points.begin()) - 1, 0);
            float now = start, played = 0, grounded = 1, running = 0;
            const auto runTo = [&](float until, bool still) {
                until = (std::min)(until, clock);
                while (now < until) {
                    while (at < index && points[at + 1].at <= now)
                        ++at;
                    const bool more = at + 1 < static_cast<int>(points.size());
                    const float whole = more ? points[at + 1].at - points[at].at : 0;
                    const bool going = more && std::hypot(points[at + 1].x - points[at].x, points[at + 1].y - points[at].y) > gait.above * whole;
                    const float next = at < index ? (std::min)(until, points[at + 1].at) : until, seconds = next - now;
                    if (!still && (now == start || grounded == 0)) running = going ? 1.0f : 0.0f;
                    float shown = still ? (std::min)(seconds, grounded * gates.fallBlend) : seconds;
                    if (!going) shown = (std::min)(shown, running * gait.toStand);
                    played += (std::max)(0.0f, now + shown - (std::max)(now, since));
                    running = std::clamp(running + (going ? seconds / gait.toRun : -seconds / gait.toStand), 0.0f, 1.0f);
                    grounded = std::clamp(grounded + (still ? -seconds : seconds) / gates.fallBlend, 0.0f, 1.0f);
                    if (whole > LongestTrackGap) played = 0;
                    now = next;
                }
            };
            EachStill(points, index, start, gates, events, [&](float from, float to) {
                if (from <= start) grounded = 0;
                runTo(from, false);
                runTo(to, true);
            });
            runTo(clock, false);
            return played;
        }

        // How far a gate has turned away from its additive, since when, since when what it turned to has played, and when it
        // last turned back.
        struct Turned {
            float share = 0, from = -FLT_MAX, played = -FLT_MAX, back = -FLT_MAX;
        };

        // By when what a gate by node name names came and left, sorted here.
        Turned TurnedOver(const ChampionMoves::SlotGate& gate, std::span<std::pair<float, float>> stays, float clock) {
            constexpr std::size_t Onto = 0, Away = 1;
            Turned turned;
            BlendList<2> node(Onto);
            float until = -FLT_MAX, before = -FLT_MAX;
            std::ranges::sort(stays);
            for (const auto& [from, to] : stays) {
                if (from > clock) break;
                if (from > until) {
                    node.Switch(Onto, until, gate.back);
                    node.Switch(Away, from, gate.in);
                    turned.from = turned.played = from;
                    turned.back = until;
                } else if (gate.anew && from > before && to > until && until <= clock) {
                    // Another it names takes over from the one that leaves, and what it turned to starts over.
                    turned.played = until;
                }
                until = (std::max)(until, to);
                before = from;
            }
            if (until <= clock) {
                node.Switch(Onto, until, gate.back);
                turned.back = until;
            }
            node.AdvanceTo(clock);
            turned.share = node.Weight(Away);
            return turned;
        }

        // The step response of first-order lags one after another, each closing on its target at its rate a second, as
        // FInterpTo does: 1 - sum of c_i e^(-k_i t), with c_i the product of k_j / (k_j - k_i) over the others. Rates differ.
        template<std::size_t Count>
        float LagStep(const std::array<float, Count>& rates, float time) {
            if (time <= 0) return 0;
            float left = 0;
            for (std::size_t i = 0; i < Count; ++i) {
                float share = 1;
                for (std::size_t j = 0; j < Count; ++j)
                    if (j != i) share *= rates[j] / (rates[j] - rates[i]);
                left += share * std::exp(-rates[i] * time);
            }
            return 1 - left;
        }

        // The game's weapon leads a turn by how far its view turned in a tick against m_nMaxWeaponLag (483 and 262 of 65536,
        // 2.65 and 1.44 degrees), clamped to 1, then smoothed by FInterpTo at m_fSmoothAimFactor 5 and m_v2WeaponLagInterpSpeed
        // (6 across, 4 up) and the aim node's InterpSpeed 12. A quick turn-around so leads only a little,
        // where a plain average had swung the arms out of view. The turn is the camera's own aim, as the game's is its view's.
        // Each sampled step adds its clamped rate times the response's share of it, so the moment is the same however it was reached.
        void AddHandLead(Pose& pose, const Stance& stance, const Track& track, int index, double time, FightAim::Aim aim, float weight) {
            // Frames a second the lead is measured in, about what players run the game at.
            constexpr float TicksPerSecond = 160, FullTurn = 2.653f * TicksPerSecond, FullTilt = 1.439f * TicksPerSecond;
            // On real matches this step and length stay within 0.01 of following the aim every 1/480 s.
            constexpr float Step = 1.0f / 30, Remembered = 1.5f, Slightest = 0.01f;
            constexpr std::array<float, 3> TurnRates{5, 6, 12}, TiltRates{5, 4, 12};
            if (stance.aimCentre < 0) return;
            const auto& points = track.points;
            const auto clock = static_cast<float>(time);
            // Only since the player's points last joined up, as a respawn turns the view without a turn.
            int first = index;
            while (first > 0 && clock - points[first].at < Remembered && points[first].at - points[first - 1].at <= LongestTrackGap)
                --first;
            const float longest = (std::min)(Remembered, clock - points[first].at);
            float turn = 0, tilt = 0;
            for (float age = Step; age <= longest; age += Step) {
                const auto earlier = FightAim::At(track, time - age);
                if (!earlier) break;
                const float turnRate = std::clamp(std::remainder(aim.yaw - earlier->yaw, 360.0f) / Step / FullTurn, -1.0f, 1.0f);
                const float tiltRate = std::clamp((aim.pitch - earlier->pitch) / Step / FullTilt, -1.0f, 1.0f);
                turn += turnRate * (LagStep(TurnRates, age) - LagStep(TurnRates, age - Step));
                tilt += tiltRate * (LagStep(TiltRates, age) - LagStep(TiltRates, age - Step));
                aim = *earlier;
            }
            const int side = turn >= 0 ? stance.aimRight : stance.aimLeft, upDown = tilt >= 0 ? stance.aimUp : stance.aimDown;
            if (side >= 0 && std::abs(turn) > Slightest) pose.Add({side, 0, (std::min)(std::abs(turn), 1.0f) * weight, -1, stance.aimCentre});
            if (upDown >= 0 && std::abs(tilt) > Slightest) pose.Add({upDown, 0, (std::min)(std::abs(tilt), 1.0f) * weight, -1, stance.aimCentre});
        }

        // A posture whose stance transitioner swaps sides with the support device's plays rests on the other side from every
        // other one in a row, whose clip begins with it, and goes back over the transitioner's blend once none came for its
        // reset time.
        void AddSecondStance(Pose& pose, const Clips& clips, const ChampionMoves::PostureStance& posture, const ChampionMoves::TreePlays& tree, const Doings& doings, float clock) {
            constexpr float BlendBack = 0.3f;
            const ShotRun run = SupportPlaysInRow(tree, doings, clock, posture.alternateReset);
            if (run.count % 2 == 0) return;
            const float weight = posture.alternateReset > 0 ? 1 - Eased(0, BlendBack, clock - run.last - posture.alternateReset) : 1;
            if (weight > 0) AddLooped(pose, clips, posture.idleAlternate, clock - run.last, weight);
        }

        // What joints that show the rounds left stand in: a full magazine's where nothing says, as after a reload.
        int StandsAt(const ChampionMoves::Reload& stands, const Doings& doings, float clock) {
            const auto ammo = AmmoAt(doings, clock, 0);
            if (!ammo) return std::ranges::max_element(stands.clips, {}, [](const auto& each) { return each.when.mostAmmo; })->clip;
            const auto found = std::ranges::find_if(stands.clips, [&ammo](const auto& each) { return each.when.leastAmmo < 0 || (*ammo >= each.when.leastAmmo && *ammo <= each.when.mostAmmo); });
            return found == stands.clips.end() ? stands.clips.front().clip : found->clip;
        }

        // The hands' device-slot node, or the one some joints have of their own.
        SlotNode SlotNodeOf(const ChampionMoves::HandMoves& moves, const Stance& stance, const Doings& doings, const ChampionMoves::HandMoves::Split* split = nullptr) {
            const bool shoots = stance.fires > 0 || stance.shotsByTree || moves.tree.toggled.fire >= 0;
            const bool reloads = stance.reload >= 0 || !moves.tree.reloads.clips.empty();
            if (split) return {split->tree, split->abilities, split->support, split->deviceSlots, shoots && split->shoots, reloads && split->reloads, doings};
            return {moves.tree, moves.abilities, moves.support, moves.deviceSlots, shoots, reloads, doings};
        }
    } // namespace

    bool Helpless(const TrackRecord& point) {
        const std::uint32_t posture = (point.flags >> TrackPostureShift) & TrackPostureMask;
        return posture == TrackPostureStunned || posture == TrackPostureScared || posture == TrackPosturePulled || posture == TrackPostureFearLift || posture == TrackPostureStasis;
    }

    Pose ChooseHands(const ChampionAssets::Hands& hands, const Track& track, const Doings& doings, double time, double lead) {
        const auto points = track.Steps();
        if (points.empty()) return {};
        const auto indexAt = [&](double moment) {
            const TrackRecord* point = PointAt(track, moment);
            return point ? static_cast<int>(point - track.points.data()) : 0;
        };
        const auto clock = static_cast<float>(time);
        const int index = indexAt(time);
        const TrackRecord* now = &points[static_cast<std::size_t>(index)];
        if (SeenFromOutside(*now)) return {};
        // The clock their doings are read at: the toggles, shots, reloads and abilities.
        const auto doingsClock = static_cast<float>(time + lead);
        const int doingsIndex = lead > 0 ? indexAt(time + lead) : index;
        const Clips& clips = *hands.clips;
        const auto& moves = hands.moves;
        const auto& toggled = moves.tree.toggled;
        // Toggles held on show the stance they switch to, as Sha Lin's bow held drawn; behind a scope the view shows no hands.
        const ToggleState toggle = ToggledAt(clips, toggled, doings, points[doingsIndex], doingsClock);
        const Stance& usual = HandStanceAt(moves, doings, points[doingsIndex], doingsClock);
        const Stance& stance = InToggledStance(clips, toggled, toggle) ? toggled.stance : usual;
        if (stance.idle < 0) return {};
        Pose pose;
        pose.swappedWeapon = &stance == &moves.swapped;
        const int postureIndex = PostureIndexAt(points, index, clock, doings);
        const bool isHelpless = Helpless(points[postureIndex]);
        const Helplessness helpless = stance.stunned >= 0 ? HelplessAt(points, postureIndex, clock, moves.helplessBlend, doings) : Helplessness{};
        // The stun child, and over it the tree's clip into the stun (stun_start), which only the default posture leads to, or
        // its clip back.
        const auto addStun = [&] {
            if (stance.stunnedOnce)
                pose.Add({stance.stunned, clock - helpless.began, helpless.share});
            else
                AddLooped(pose, clips, stance.stunned, clock, helpless.share);
            if (!isHelpless || PostureStart(points, postureIndex, doings) <= helpless.began) AddPostureChange(pose, clips, moves.treePostures, points, postureIndex, clock, doings);
        };

        if (helpless.share >= 1) {
            addStun();
            return pose;
        }

        // Runs and leads are measured against where the camera looks, not the points' coarser and, for others, later yaw.
        const auto aim = FightAim::At(track, time);
        const Motion motion = MotionAt(points, index, clock, aim ? aim->yaw : static_cast<float>(now->yaw));
        // A posture the tree plays a stance of its own in holds its own clips, as Makoa's ultimate holds the anchor. A stun's
        // comes in over what the hands were doing, below.
        const auto* posture = isHelpless ? nullptr : TreePosture(moves.treePostures, points[postureIndex]);
        const bool postured = posture && posture->stance.idle >= 0;
        // The climb takes the idle's place, under the shots and abilities, with no run or jump over it.
        const bool climbing = Climbing(*now) && stance.climb >= 0;
        const Stance& stands = postured ? posture->stance : stance;
        if (climbing) {
            AddLooped(pose, clips, stance.climb, clock - ClimbStart(points, index));
        } else if (postured && posture->moving >= 0 && motion.speed >= StillSpeed) {
            AddLooped(pose, clips, posture->moving, clock);
        } else {
            const float since = stands.breaks.choices.empty() || !HasEvents(doings) ? -FLT_MAX : IdleSince(hands, stands, doings, points, index, clock, static_cast<float>(lead), clock - toggle.since);
            AddLocomotion(pose, clips, stands, {}, since > -FLT_MAX ? StandingSince(clips, stands, doings, true, since, clock) : Standing{clock}, 0);
        }
        if (!climbing && postured && posture->idleAlternate >= 0) AddSecondStance(pose, clips, *posture, moves.tree, doings, doingsClock);
        // The posture node is the tree's outermost: a stun blending in or out goes over everything else, at the end.
        const bool stunShows = helpless.share >= FaintestLayer || (isHelpless && stance.stunned >= 0);
        const SlotNode node = SlotNodeOf(moves, stance, doings);
        SlotNode::Plays plays;
        using ChampionMoves::TreeSlot;
        const auto playOf = [](SlotNode::Plays& each, TreeSlot slot) -> ChainClip& { return each[static_cast<std::size_t>(slot)]; };
        Action fire = LatestFire(clips, stance, moves.tree, toggle, doings, points, doingsIndex, doingsClock, &node);
        // Nor a scope's shots, where the tree has no stance of its own to shoot in. A tree with no toggle at all is not switched
        // by one: Torvald's gauntlet flashes a ToggleOn at every pull, and his hands still punch. Judged by the clip, as
        // Kinessa's scope goes off and on after each shot: her scoped shot's clip hides her arms after she leaves the scope.
        const bool treeToggles = toggled.intro >= 0 || toggled.outro >= 0 || toggled.fire >= 0;
        const bool scopedShot = fire.burst && (toggled.fire >= 0 ? fire.toggled : toggle.OnAt(fire.burst->last));
        if (scopedShot && treeToggles && toggled.stance.idle < 0) fire = {};
        const auto byMode = fire.burst && !fire.toggled ? FireByMode(clips, moves.fireModes, moves.tree, doings, *fire.burst, doingsClock) : std::nullopt;
        const auto reload = LatestReload(doings, points, doingsIndex, doingsClock);
        const auto reloadBy = [&](const ChampionMoves::TreePlays& tree) { return reload ? ReloadShownAt(clips, tree, stance.reload, *reload, ReloadStateAt(tree.reloads, toggle, motion, doings, *reload, doingsClock), doingsClock) : ChainClip{}; };
        playOf(plays, TreeSlot::Fire) = byMode ? *byMode : ClipOf(clips, fire, doingsClock);
        playOf(plays, TreeSlot::Reload) = reloadBy(moves.tree);
        playOf(plays, TreeSlot::Support) = ShownOf(clips, SupportUsed(clips, moves.support, moves.tree, doings, doingsClock), doingsClock);
        playOf(plays, TreeSlot::Retrieve) = DrawShown(clips, moves.tree, toggle, motion, doings, doingsClock);
        const SlotNode::Plays weaponPlays = moves.splits.empty() ? SlotNode::Plays{} : plays;
        const auto addAbilities = [&](const auto& part, SlotNode::Plays& each) { AddAbilityPlays(each, clips, part.abilities, part.deviceSlots, part.tree, doings, points, doingsIndex, doingsClock); };
        const auto settle = [&](const SlotNode& on, const auto& part, SlotNode::Plays& each) { return SettleAbilities(on, each, clips, part.abilities, part.tree, doings, points, doingsIndex, doingsClock); };
        addAbilities(moves, plays);
        SlotNode::Plays newest = plays;
        const auto order = settle(node, moves, plays);
        // What a posture's own stance plays shows only in it, and under the clip into it: the first swing of Makoa's anchor
        // is over before he has raised it.
        if (moves.tree.support.postured) {
            ChainClip& play = playOf(plays, TreeSlot::Support);
            if (postured) play.AddTo(pose);
            play.weight = 0;
        }
        if (!stunShows) AddPostureChange(pose, clips, moves.treePostures, points, postureIndex, clock, doings);
        if (const int change = toggle.on ? toggled.intro : toggle.snapped ? -1 : toggled.outro; change >= 0 && toggle.since < SecondsOf(clips, change)) {
            pose.Add({change, toggle.since});
            // Switched on again before the clip out was over, the node blends over from it.
            if (const float into = doingsClock - toggle.from; toggle.on && toggled.outro >= 0 && into < toggled.turnBlend) {
                const ToggleState before = ToggledAt(clips, toggled, doings, points[doingsIndex], std::nextafter(toggle.from, -FLT_MAX));
                const float at = before.since + into, out = SecondsOf(clips, toggled.outro);
                if (!before.on && !before.snapped && before.since < out) pose.Add({toggled.outro, (std::min)(at, out), 1 - into / toggled.turnBlend});
            }
        }
        const FallEvents fallEvents{doings.flash, doings.slot, moves.tree.haltingDashes};
        const Falls falls = FallsUntil(points, index, clock, 0, fallEvents);
        // A moment on the doings' clock as the falls have it.
        const auto shownFrom = [&](float moment) { return moment - static_cast<float>(lead); };
        if (!climbing && moves.glide >= 0) {
            // The end of the last play that covered the idle slot whole.
            float shownSince = -FLT_MAX;
            for (const ChainClip& play : plays)
                if (play.clip >= 0 && play.took + play.blendIn <= play.left && play.left <= doingsClock) shownSince = (std::max)(shownSince, shownFrom(play.left));
            const Glide glide = GlideAt(points, falls, clock, moves.glideBlend, shownSince);
            if (glide.share >= FaintestLayer) AddLooped(pose, clips, moves.glide, clock - glide.began, glide.share);
        }

        const int standingLayers = pose.count;
        // How much of each slot shows through those that came over it, and the newest that does.
        std::array<float, SlotNode::Children> shares{};
        TreeSlot acting = TreeSlot::Idle;
        for (const int slot : order) {
            ChainClip play = plays[slot];
            if (play.weight <= 0) continue;
            const auto* chain = play.ability >= 0 ? &moves.abilities[play.ability] : nullptr;
            // A hold with a fall node of its own plays that node's jump in the air, as Viktor's Hustle.
            const bool jumps = chain && play.clip == chain->hold && chain->jumpUp >= 0;
            if (jumps) play.time = HoldTime(clips, *chain, play, shownFrom(play.use.start), points, index, clock);
            AddAbility(pose, play, chain, points, index, shownFrom(play.use.start), clock);
            for (float& share : shares)
                share *= 1 - play.weight;
            shares[slot] = play.weight;
            acting = static_cast<TreeSlot>(slot);
            if (jumps) AddAir(pose, clips, FallNode(*chain, shownFrom(play.use.start)), falls, clock, play.weight);
        }

        // Joints with a node of their own stand and play apart from the rest where the two nodes show different things.
        pose.bodyParts = moves.splitParts;
        pose.going[ChampionModel::BodyWay::Standing] = 1;
        for (const auto& split : moves.splits) {
            SlotNode::Plays own = weaponPlays;
            const SlotNode ownNode = SlotNodeOf(moves, stance, doings, &split);
            if (split.ownWeapon) {
                playOf(own, TreeSlot::Fire) = ClipOf(clips, LatestFire(clips, stance, split.tree, toggle, doings, points, doingsIndex, doingsClock, &ownNode), doingsClock);
                playOf(own, TreeSlot::Reload) = reloadBy(split.tree);
                playOf(own, TreeSlot::Retrieve) = DrawShown(clips, split.tree, toggle, motion, doings, doingsClock);
            }
            addAbilities(split, own);
            const auto ownOrder = settle(ownNode, split, own);
            const auto shown = [](const ChainClip& play) { return play.weight > 0 ? std::tuple(play.clip, play.time, play.weight, play.over[0].share) : std::tuple(-1, 0.0f, 0.0f, 0.0f); };
            if (split.stands.clips.empty() && std::ranges::equal(own, plays, {}, shown, shown)) continue;
            Pose apart;
            if (!split.overHands && split.stands.clips.empty()) std::for_each_n(pose.layers.begin(), standingLayers, [&apart](const ChampionModel::PoseLayer& layer) { apart.Add(layer); });
            if (!split.stands.clips.empty()) AddLooped(apart, clips, StandsAt(split.stands, doings, doingsClock), clock);
            for (const int slot : ownOrder)
                if (const ChainClip& play = own[slot]; play.weight > 0) AddAbility(apart, play, play.ability >= 0 ? &split.abilities[play.ability] : nullptr, points, index, shownFrom(play.use.start), clock);
            for (ChampionModel::PoseLayer& layer : std::span(apart.layers).first(static_cast<std::size_t>(apart.count))) {
                layer.part = split.part;
                pose.Add(layer);
            }
        }

        // The trees switch the run and jump additives to still ones (add_idle, or add_fire_jump's few centimetres) while the
        // slots their gates name play, so the weapon stays where that clip puts it. A tree that couldn't be read stills both
        // for a shot, as most do the jump.
        const auto& gates = moves.gates;
        using ChampionMoves::HandGates;
        using ChampionMoves::SlotGate;
        // A gate names the nodes of the toggle's branch the clip shown is of: Viktor's shot down the sights is none of his
        // jump gate's. A shot keeps the branch it was fired on, and an ability's clip is always the switched-off branch's.
        const auto bitOf = [&](TreeSlot slot) {
            if (static_cast<int>(slot) >= HandGates::Children) return 0u;
            const bool firedToggled = toggled.fire >= 0 ? fire.toggled : toggle.on;
            const bool ofToggledBranch = slot == TreeSlot::Fire ? firedToggled : toggle.on && (slot == TreeSlot::Idle || slot == TreeSlot::Reload);
            return ofToggledBranch ? HandGates::Toggled(slot) : HandGates::Bit(slot);
        };
        // Nodes of the idle slot's toggled branch hold them still while the toggle is on, as Imani's charged flame stills the
        // jump, and those of a posture's own stance while it lasts.
        const auto stilledBy = [&](unsigned slots) {
            if ((toggle.on && slots & HandGates::ToggledIdle) || (postured && slots & HandGates::Postured)) return 1.0f;
            float still = 0;
            for (int slot = 1; slot < SlotNode::Children; ++slot)
                if (slots & bitOf(static_cast<TreeSlot>(slot))) still += shares[slot];
            return (std::min)(still, 1.0f);
        };
        // What each slot played last by a moment, the weapon's shots and reloads however long ago.
        const auto playedBy = [&](float moment) {
            const auto before = Window(doings.flash, moment - LongestLook, moment);
            const auto lastOf = [&](auto tells) {
                const auto found = std::find_if(before.rbegin(), before.rend(), [&](const FlashRecord& record) { return record.player == doings.slot && tells(record); });
                return found == before.rend() ? std::nullopt : std::optional(found->at);
            };
            SlotNode::Plays played;
            if (const auto shot = lastOf([&](const FlashRecord& record) { return record.slot == WeaponSlot && (IsFire(record) || Is(record, EventCode::Start)); })) playOf(played, TreeSlot::Fire) = ClipOf(clips, LatestFire(clips, stance, moves.tree, toggle, doings, points, indexAt(*shot), *shot, &node), *shot);
            if (const auto began = lastOf([](const FlashRecord& record) { return Is(record, EventCode::Reload); }))
                if (const auto event = LatestReload(doings, points, indexAt(*began), *began)) playOf(played, TreeSlot::Reload) = ReloadShownAt(clips, moves.tree, stance.reload, *event, ReloadStateAt(moves.tree.reloads, toggle, motion, doings, *event, *began), *began);
            AddAbilityPlays(played, clips, moves.abilities, moves.deviceSlots, moves.tree, doings, points, indexAt(moment), moment);
            return played;
        };
        for (int slot = 1; slot < SlotNode::Children; ++slot) {
            const bool ignored = plays[slot].clip < 0 && doingsClock < newest[slot].left + newest[slot].blendOut;
            if (plays[slot].clip >= 0 || ignored) newest[slot] = plays[slot];
        }
        // Shots and reloads are only looked for as long as their clips could show, but a run that starts over goes on from
        // them for longer.
        const auto runsOnFrom = [&](TreeSlot slot) { return playOf(newest, slot).clip < 0 && std::ranges::any_of(gates.overRun, [&](const SlotGate& gate) { return gate.anew && gate.slots & bitOf(slot); }); };
        if (const bool fires = runsOnFrom(TreeSlot::Fire), reloads = runsOnFrom(TreeSlot::Reload); fires || reloads) {
            SlotNode::Plays earlier = playedBy(doingsClock);
            if (fires) playOf(newest, TreeSlot::Fire) = playOf(earlier, TreeSlot::Fire);
            if (reloads) playOf(newest, TreeSlot::Reload) = playOf(earlier, TreeSlot::Reload);
        }

        const auto turnedBy = [&](const SlotGate& gate) {
            if (!gate.byName || !HasEvents(doings) || (postured && gate.slots & HandGates::Postured)) {
                const float took = playOf(plays, acting).took;
                return Turned{stilledBy(gate.slots), took, took};
            }
            // When what it names had the slot node, which its blend out is no part of (UAnimNode::IsSetActiveTarget).
            std::array<std::pair<float, float>, 2 * HandGates::Children> stays{};
            std::size_t count = 0;
            const auto add = [&](const SlotNode::Plays& each) {
                for (int slot = 1; slot < SlotNode::Children; ++slot)
                    if (const ChainClip& play = each[slot]; play.clip >= 0 && gate.slots & bitOf(static_cast<TreeSlot>(slot))) stays[count++] = {play.took, (std::min)(play.left, node.TakenFrom(slot, play.started, play.left, doingsClock).at)};
            };
            if (gate.slots & HandGates::ToggledIdle) stays[count++] = {toggle.from, toggle.on ? FLT_MAX : toggle.until};
            add(newest);
            const Turned turned = TurnedOver(gate, std::span(stays).first(count), doingsClock);
            if (turned.back >= turned.from || turned.share >= 1) return turned;
            // What it turns from still shows a while and is as the play before left it.
            add(playedBy(turned.from - SameMoment));
            return TurnedOver(gate, std::span(stays).first(count), doingsClock);
        };
        const float unread = gates.read ? 0 : stilledBy(HandGates::Bit(TreeSlot::Fire) | HandGates::Toggled(TreeSlot::Fire));
        // Since when the run and the physics node above it have been in the tree.
        float running = climbing ? 0 : 1 - unread, ranSince = -FLT_MAX, physicsSince = -FLT_MAX;
        for (const SlotGate& gate : gates.overRun) {
            const Turned turned = turnedBy(gate);
            running *= 1 - turned.share;
            if (gate.anew) ranSince = (std::max)(ranSince, shownFrom(turned.back));
            if (gate.overPhysics) physicsSince = (std::max)(physicsSince, shownFrom(turned.back));
        }
        if (gates.fallStillsRun || gates.dashStillsRun) running *= 1 - StilledByPhysics(points, index, clock, gates, fallEvents, physicsSince);
        // The toggles over the run and jump additives mostly hold no clip in or out: the additives of the stance switched to
        // come in as the toggle switches, while the clip into that stance still plays. Each is the difference from its own
        // stance's idle, and a toggled stance with none of its own keeps the usual ones over it, as Seris's stream does.
        const bool hasToggled = toggled.stance.idle >= 0;
        // Switched off again, they blend back from as far as they had come in. `wait` is how long after the switch they start.
        const auto toggledShareAfter = [&](float wait) {
            if (doingsClock < toggle.from) return 0.0f;
            const float share = Blended(toggled.additiveBlend, (std::min)(doingsClock, toggle.until) - toggle.from - wait);
            return toggle.on ? share : share * (1 - Blended(toggled.additiveBlend, doingsClock - toggle.until));
        };
        const float toggledShare = toggledShareAfter(0);
        if (running >= FaintestLayer) {
            Stance runs = usual;
            const float longAgo = clock - LongestLook;
            float since = (std::max)(ranSince, gates.groundAnew ? OnGroundSince(clips, FallNode(Stance{}, moves.fallBlends, longAgo), points, index, clock) : longAgo);
            float toggledSince = since;
            if (gates.toggleAnew) {
                // Only the stance it switches to starts over. The run of the other one goes on as it fades out.
                const float usualFrom = toggle.on ? ToggledAt(clips, toggled, doings, points[doingsIndex], std::nextafter(toggle.from, -FLT_MAX)).until : toggle.until;
                since = (std::max)(since, shownFrom(usualFrom));
                toggledSince = (std::max)(toggledSince, shownFrom(toggle.from));
            }
            for (const auto& swap : moves.abilityRuns) {
                const auto ability = std::find(ChampionMoves::AbilityEquipSlotOf.begin(), ChampionMoves::AbilityEquipSlotOf.end(), swap.equip);
                if (ability == ChampionMoves::AbilityEquipSlotOf.end()) continue;
                const auto use = AbilityUse(moves.tree, doings, points, doingsIndex, doingsClock, static_cast<int>(ability - ChampionMoves::AbilityEquipSlotOf.begin()));
                if (!use || doingsClock < use->start) continue;
                const bool lasts = doingsClock < use->end;
                if (lasts) runs.run = swap.run;
                if (swap.anew) since = (std::max)(since, shownFrom(lasts ? use->start : use->end));
            }
            const auto addRun = [&](const Stance& stance, int standing, float from, float weight) {
                if (weight < FaintestLayer) return;
                // Where nothing says since when, its place in the swing isn't known, and it goes by the clock.
                const float played = from > longAgo ? RanFor(points, index, clock, usual.gait, gates, fallEvents, from, physicsSince) : clock;
                AddHandRun(pose, clips, stance, standing, RunningAt(points, index, clock, stance.gait, !gates.fallStillsRun), played, weight);
            };
            const bool ownRuns = hasToggled && toggled.stance.run[0] >= 0 && toggled.stance.run != moves.stance.run;
            const float usualShare = ownRuns || toggled.stillsRun ? 1 - toggledShare : 1;
            addRun(runs, usual.idle, since, running * usualShare);
            if (ownRuns) addRun(toggled.stance, toggled.stance.idle, toggledSince, running * toggledShare);
        }
        if (!climbing) {
            // What stills the jump may swap in a jump of its own, as Viktor's shot does. The outermost gate decides.
            float jumping = 1 - unread, jumpsSince = -FLT_MAX;
            for (const auto& swap : std::views::reverse(moves.jumpSwaps)) {
                const Turned turned = turnedBy(swap.gate);
                if (swap.up >= 0 && swap.still >= 0) AddAir(pose, clips, FallNode(swap, shownFrom(turned.played)), falls, clock, jumping * turned.share, swap.still);
                jumping *= 1 - turned.share;
                jumpsSince = (std::max)(jumpsSince, shownFrom(turned.back));
            }
            const bool ownAir = hasToggled && toggled.stance.jumpUp >= 0 && toggled.stance.jumpUp != moves.stance.jumpUp;
            const float usualShare = ownAir || toggled.stillsJump ? 1 - toggledShare : 1;
            AddAir(pose, clips, FallNode(usual, moves.fallBlends, jumpsSince), falls, clock, jumping * usualShare, usual.idle);
            // A jump toggle's clip on the way in plays first, for as long as the clip into the stance: the device starts
            // every toggle's transition with the one time.
            const float wayIn = !toggled.jumpAfterIntro || toggled.intro < 0 ? 0 : toggle.wayIn > 0 ? toggle.wayIn : SecondsOf(clips, toggled.intro);
            if (ownAir) AddAir(pose, clips, FallNode(toggled.stance, moves.fallBlends, shownFrom(toggle.from + wayIn)), falls, clock, jumping * toggledShareAfter(wayIn), toggled.stance.idle);
        }

        // The aim offset that leads a turn wraps only some slots' clips: Lian's reload plays without it, and Koga's climb
        // node turns leading off (m_bDisableWeaponLeading).
        float leading = climbing ? 0.0f : 1.0f;
        for (int slot = 1; gates.read && slot < HandGates::Children; ++slot)
            if (!(gates.leads & HandGates::Bit(static_cast<TreeSlot>(slot)))) leading -= shares[slot];
        if (leading > 0 && aim) AddHandLead(pose, stance, track, index, time, *aim, leading);

        if (stunShows) addStun();
        AddDrones(pose, clips, moves.drones, doings, doingsClock);
        AddMovingParts(pose, clips, moves.parts, doings, doingsClock);
        ResizeJoints(pose, moves.scales);
        return pose;
    }

    std::vector<std::int32_t> OwnDrones(const ChampionAssets::Hands& hands, const Doings& doings, float clock) {
        std::vector<std::int32_t> ids;
        if (hands.moves.drones.empty()) return ids;
        for (const auto& life : DroneLives(doings, clock))
            if (life && clock < life->gone) ids.push_back(life->id);
        return ids;
    }

    namespace {
        // The hands' plays, facing as they do. A play stops where another slot took the last of the slot nodes that shows it or
        // its device's stop ended it.
        std::vector<ClipPlay> PlaysOf(const Clips& clips, const ChampionMoves::HandMoves& moves, const Track& track, const Doings& doings, const TrackRecord& point, float clock, float facing, std::span<const SlotNode> nodes) {
            using ChampionMoves::TreeSlot;
            const auto& tree = moves.tree;
            const auto& abilities = moves.abilities;
            std::vector<ClipPlay> plays;
            const auto points = track.Steps();
            const int index = static_cast<int>(&point - track.points.data());
            const auto goesUntil = [&](TreeSlot slot, float started, float left) {
                float until = -FLT_MAX;
                for (const SlotNode& node : nodes)
                    if (node.Has(static_cast<int>(slot))) until = (std::max)(until, node.GoesUntil(static_cast<int>(slot), started, left, clock));
                return until > -FLT_MAX ? until : left;
            };

            const ToggleState toggle = ToggledAt(clips, tree.toggled, doings, point, clock);
            // A shot from before the weapon was swapped plays the clip of the one that fired it.
            for (const Stance* stance : {&moves.stance, &moves.swapped}) {
                std::vector<FirePlay> fires;
                LatestFire(clips, *stance, tree, toggle, doings, points, index, clock, &nodes.front(), &fires);
                for (const auto& fire : fires) {
                    if (&HandStanceAt(moves, doings, point, fire.start) != stance) continue;
                    const float ends = goesUntil(TreeSlot::Fire, fire.start, fire.ends);
                    plays.push_back({fire.clip, fire.start, fire.rate, ends, fire.seconds, fire.loops, ends});
                }
            }
            if (const auto event = LatestReload(doings, points, index, clock)) {
                const Motion motion = MotionAt(points, index, clock, facing);
                const ReloadState state = ReloadStateAt(tree.reloads, toggle, motion, doings, *event, clock);
                if (const auto chosen = ReloadClipAndRate(clips, tree, HandStanceAt(moves, doings, point, clock).reload, *event, state)) {
                    const float seconds = SecondsOf(clips, chosen->first) / chosen->second;
                    const float ends = goesUntil(TreeSlot::Reload, event->at, event->at + seconds);
                    plays.push_back({chosen->first, event->at, chosen->second, ends, seconds, false, ends});
                }
            }
            if (doings.drawn <= clock) {
                const ChainClip draw = DrawShown(clips, tree, toggle, MotionAt(points, index, clock, facing), doings, clock);
                if (draw.clip >= 0) {
                    const float seconds = draw.left - draw.began, ends = goesUntil(TreeSlot::Retrieve, draw.began, draw.left);
                    plays.push_back({draw.clip, draw.began, SecondsOf(clips, draw.clip) / seconds, ends, seconds, false, ends});
                    if (const float from = (std::min)(draw.began + tree.drawnFrom.second, ends); draw.over[0].clip >= 0) plays.push_back({draw.over[0].clip, draw.began, 1, from, SecondsOf(clips, draw.over[0].clip), false, from});
                }
            }
            // The clips of a slot's play, over at the latest at `stops`.
            const auto addChain = [&](int child, const ChampionMoves::AbilityClips& chain, const Use& use, const Paces& paces, float started, float stops) {
                const float lead = chain.start >= 0 ? paces.start.LengthOf(clips, chain.start) : 0;
                // The lead-in plays out after a use that was over at once, as a punch's, unless a way out takes over.
                const float leadEnds = chain.end >= 0 ? (std::min)(use.start + lead, use.end) : use.start + lead;
                const float lasts = (std::max)(use.end, leadEnds);
                const std::size_t before = plays.size();
                if (chain.start >= 0) plays.push_back({chain.start, use.start, paces.start.RateOf(clips, chain.start), leadEnds, lead, false, lasts});
                if (chain.hold >= 0 && use.end > use.start + lead) {
                    const float holdSeconds = paces.hold.LengthOf(clips, chain.hold);
                    plays.push_back({chain.hold, use.start + lead, paces.hold.RateOf(clips, chain.hold), chain.holdLoops ? use.end : (std::min)(use.end, use.start + lead + holdSeconds), holdSeconds, chain.holdLoops && holdSeconds > 0, lasts});
                }
                if (chain.end >= 0 && use.end < FLT_MAX) {
                    const float endSeconds = paces.end.LengthOf(clips, chain.end), over = use.end + endSeconds;
                    plays.push_back({chain.end, use.end, paces.end.RateOf(clips, chain.end), over, endSeconds, false, over});
                }
                const float until = goesUntil(static_cast<TreeSlot>(child), started, stops);
                for (std::size_t each = before; each < plays.size(); ++each)
                    plays[each].ends = (std::min)(plays[each].ends, until);
            };
            const auto stopsOf = [](const ChampionMoves::SlotPlay& slot, const Use& use, float stopped) { return slot.untilStopped && stopped > use.start ? stopped + slot.blendOut : FLT_MAX; };

            for (int ability = 0; ability < static_cast<int>(ChampionMoves::AbilitySlots); ++ability) {
                const auto played = abilities[static_cast<std::size_t>(ability)].Any() ? AbilityPlayAt(abilities[static_cast<std::size_t>(ability)], tree, doings, points, index, clock, ability) : std::nullopt;
                if (!played) continue;
                const auto& chain = played->chain;
                const Use& use = played->use;
                const auto& slot = tree.abilities[static_cast<std::size_t>(ability)];
                const Paces paces = PacesOf(doings, static_cast<std::uint8_t>(ChampionMoves::AbilityEquipSlotOf[static_cast<std::size_t>(ability)]), slot, played->started, use.end, tree.rates);
                addChain(static_cast<int>(TreeSlot::Alt) + ability, chain, use, paces, played->started, stopsOf(slot, use, played->stopped));
                // What the clip before the server's word of a change of stance started goes on (MoveOnByStance).
                if (chain.secondStance >= 0 && use.start > played->started)
                    if (const auto back = AbilityPlayAt(abilities[static_cast<std::size_t>(ability)], tree, doings, points, index, std::nextafter(use.start, 0.0f), ability)) addChain(static_cast<int>(TreeSlot::Alt) + ability, back->chain, {back->use.start, use.start}, paces, back->started, use.start);
                if (const ShotRecord* shot = chain.fire >= 0 ? LatestAbilityShot(doings, ability, use, clock, tree.abilityGunEquip) : nullptr) {
                    const float seconds = SecondsOf(clips, chain.fire);
                    plays.push_back({chain.fire, shot->at, 1, shot->at + seconds, seconds, false, shot->at + seconds});
                }
            }
            for (const auto& slot : moves.deviceSlots)
                if (const auto used = DeviceSlotUsed(clips, slot, doings, points, index, clock)) addChain(slot.child, used->chain, used->use, used->paces, used->use.start, stopsOf(used->play, used->use, used->use.end));

            // The support device's plays come one after another, as Koga's strikes, and what one started still shows in the
            // next. A clip the tree doesn't show yet starts nothing: Makoa's first swing goes by as he raises the anchor.
            const std::size_t firstSupport = plays.size();
            float next = FLT_MAX;
            const auto addSupport = [&](float moment) {
                auto used = SupportUsed(clips, moves.support, tree, doings, moment);
                if (!used || used->use.start >= next) return;
                used->use.end = (std::min)(used->use.end, next);
                addChain(static_cast<int>(TreeSlot::Support), used->chain, used->use, used->paces, used->use.start, (std::min)(next, stopsOf(used->play, used->use, used->use.end)));
                next = used->use.start;
            };
            if (moves.support.Any()) {
                constexpr float LookBack = 3;
                addSupport(clock);
                for (const FlashRecord& record : std::views::reverse(Window(doings.flash, clock - LookBack, clock)))
                    if (record.player == doings.slot && record.slot == ChampionMoves::SupportEquipSlot && (SupportOnShots(tree) ? IsFire(record) : Is(record, EventCode::Start))) addSupport(record.at);
            }
            if (tree.support.postured) {
                const float shown = PostureShownFrom(clips, moves.treePostures, points, index);
                for (std::size_t each = firstSupport; each < plays.size(); ++each)
                    plays[each].from = shown;
            }
            return plays;
        }
    } // namespace

    std::vector<ClipPlay> HandPlays(const ChampionAssets::Hands& hands, const Track& track, const Doings& doings, double time) {
        const auto& points = track.points;
        if (points.empty() || !hands.clips) return {};
        const TrackRecord* now = PointAt(track, time);
        if (!now) now = &points.front();
        const auto aim = FightAim::At(track, time);
        const Stance& stance = HandStanceAt(hands.moves, doings, *now, static_cast<float>(time));
        std::vector<SlotNode> nodes{SlotNodeOf(hands.moves, stance, doings)};
        for (const auto& split : hands.moves.splits)
            nodes.push_back(SlotNodeOf(hands.moves, stance, doings, &split));
        return PlaysOf(*hands.clips, hands.moves, track, doings, *now, static_cast<float>(time), aim ? aim->yaw : static_cast<float>(now->yaw), nodes);
    }

    std::optional<float> PlayReached(const ClipPlay& play, float at, float clock) {
        const float first = play.start + at / play.rate;
        if (first > clock || first >= play.ends) return std::nullopt;
        const float last = (std::min)(clock, std::nextafter(play.ends, -FLT_MAX));
        const float reached = play.loops && play.seconds > 0 ? first + play.seconds * std::floor((last - first) / play.seconds) : first;
        return reached >= play.from ? std::optional(reached) : std::nullopt;
    }

    RecoilTurn KickAt(const ChampionAssets::Hands& hands, std::span<const ClipPlay> plays, double time) {
        RecoilTurn turn;
        const auto clock = static_cast<float>(time);
        // The camera shake modifier adds up every shake it plays, so kicks from shots close together stack.
        const auto add = [&](const ChampionAssets::CameraKick& kick, float since, float rate) {
            const float played = since * kick.rate * rate, length = (kick.turns.size() - 1) / ChampionAssets::KickSamplesPerSecond;
            if (played < 0 || played >= length) return;
            const float place = played * ChampionAssets::KickSamplesPerSecond, mix = place - std::floor(place);
            const auto sample = static_cast<std::size_t>(place);
            const auto& from = kick.turns[sample];
            const auto& to = kick.turns[(std::min)(sample + 1, kick.turns.size() - 1)];
            float weight = kick.scale;
            if (kick.blendIn > 0) weight *= (std::min)(1.0f, since / kick.blendIn);
            if (kick.blendOut > 0) weight *= (std::min)(1.0f, (length - played) / (kick.rate * rate) / kick.blendOut);
            turn.pitch += (from[0] + (to[0] - from[0]) * mix) * weight;
            turn.yaw += (from[1] + (to[1] - from[1]) * mix) * weight;
        };

        for (const auto& play : plays) {
            for (const auto& kick : hands.kicks) {
                if (kick.clip != play.clip) continue;
                const float firstAt = play.start + kick.at / play.rate;
                // A looping clip starts the kick again each pass; only the passes whose kick could still be running count.
                const float reach = (kick.turns.size() - 1) / ChampionAssets::KickSamplesPerSecond / (kick.rate * play.rate);
                int pass = play.loops ? (std::max)(0, static_cast<int>(std::floor((clock - reach - firstAt) / play.seconds))) : 0;
                for (;; ++pass) {
                    const float began = firstAt + pass * play.seconds;
                    if (began > clock || began >= play.ends) break;
                    add(kick, clock - began, play.rate);
                    if (!play.loops) break;
                }
            }
        }
        return turn;
    }

    PostureView PostureViewAt(const ChampionAssets::Hands& hands, const Track& track, const Doings& doings, double time) {
        PostureView view;
        const auto& points = track.points;
        const TrackRecord* now = hands.postureCameras.empty() ? nullptr : PointAt(track, time);
        if (!now) return view;
        const auto clock = static_cast<float>(time);
        const int current = PostureIndexAt(points, static_cast<int>(now - points.data()), clock, doings);
        const auto cameraOf = [&hands](const TrackRecord& point) -> const ChampionAssets::PostureCamera* {
            const int posture = static_cast<int>((point.flags >> TrackPostureShift) & TrackPostureMask);
            const auto found = std::find_if(hands.postureCameras.begin(), hands.postureCameras.end(), [posture](const auto& each) { return each.posture == posture; });
            return found == hands.postureCameras.end() ? nullptr : &*found;
        };
        const auto lengthOf = [](const ChampionAssets::PostureCamera& camera) { return static_cast<float>((std::max)(camera.turns.size(), camera.moves.size()) - 1) / ChampionAssets::KickSamplesPerSecond; };
        const auto joined = [&points](int at) { return at > 0 && points[at].at - points[at - 1].at <= LongestTrackGap; };

        // The newest stretch of points in a posture with a camera. Once the posture is over its camera only blends out, so
        // only one that ended this recently still moves the view.
        constexpr float LongestBlendOut = 1;
        int last = current;
        const ChampionAssets::PostureCamera* camera = cameraOf(points[last]);
        while (!camera && joined(last) && clock - points[last].at < LongestBlendOut)
            camera = cameraOf(points[--last]);
        if (!camera) return view;
        int first = last;
        while (joined(first) && cameraOf(points[first - 1]) == camera)
            --first;

        const float since = clock - BeganAt(doings, points[first]), length = lengthOf(*camera);
        if (since >= length) return view;
        float weight = camera->blendIn > 0 ? (std::min)(1.0f, since / camera->blendIn) : 1;
        if (camera->blendOut > 0) weight *= (std::min)(1.0f, (length - since) / camera->blendOut);
        if (last != current) {
            const float after = clock - BeganAt(doings, points[last + 1]);
            weight *= camera->blendOut > 0 ? (std::max)(0.0f, 1 - after / camera->blendOut) : 0;
        }
        if (weight <= 0) return view;

        const auto sample = [since, weight](const auto& samples) {
            std::remove_cvref_t<decltype(samples[0])> value{};
            if (samples.empty()) return value;
            const float place = (std::min)(since * ChampionAssets::KickSamplesPerSecond, static_cast<float>(samples.size() - 1));
            const auto at = static_cast<std::size_t>(place);
            const auto& from = samples[at];
            const auto& to = samples[(std::min)(at + 1, samples.size() - 1)];
            for (std::size_t axis = 0; axis < value.size(); ++axis)
                value[axis] = (from[axis] + (to[axis] - from[axis]) * (place - static_cast<float>(at))) * weight;
            return value;
        };
        const auto turn = sample(camera->turns);
        view.pitch = turn[0];
        view.yaw = turn[1];
        view.move = sample(camera->moves);
        return view;
    }

    namespace {
        // The seed's next number from 0 up to 1.
        float Drawn(std::uint32_t& seed) {
            seed = seed * 1664525u + 1013904223u;
            return static_cast<float>(seed >> 8) / 16777216.0f;
        }

        ChampionMoves::HitWaves DrawnWaves(const ChampionMoves::HitWavesRange& range, std::uint32_t& seed) {
            const auto between = [&seed](float least, float most) { return std::lerp(least, most, Drawn(seed)); };
            const auto& [least, most] = range;
            ChampionMoves::HitWaves waves;
            waves.seconds = between(least.seconds, most.seconds);
            for (std::size_t axis = 0; axis < waves.turns.size(); ++axis) {
                waves.turns[axis] = between(least.turns[axis], most.turns[axis]);
                waves.turnRates[axis] = between(least.turnRates[axis], most.turnRates[axis]);
                waves.moves[axis] = between(least.moves[axis], most.moves[axis]);
                waves.moveRates[axis] = between(least.moveRates[axis], most.moveRates[axis]);
            }
            return waves;
        }
    } // namespace

    void AddHitReaction(ChampionModel::Pose& pose, std::span<const ChampionMoves::HitReaction> reactions, ChampionMoves::HitFrom from, float damage, float since, std::uint32_t seed) {
        // TgWeaponMeshActor.PlayHitReaction: a hit of this much throws them all the way.
        constexpr float FullDamage = 400;
        const float strength = std::clamp(damage / FullDamage, 0.0f, 1.0f);
        for (const auto& reaction : reactions) {
            const auto waves = DrawnWaves(reaction.from[static_cast<std::size_t>(from)], seed);
            if (since < 0 || since >= waves.seconds) continue;
            // The waves run slower as they die out, so how far they ran is the integral of what was left of them.
            const float left = 1 - since / waves.seconds, share = Math::Smoothstep(left);
            const float ran = waves.seconds * (0.5f - left * left * left * (1 - left / 2));
            std::array<float, 3> turn{}, move{};
            for (std::size_t axis = 0; axis < turn.size(); ++axis) {
                turn[axis] = waves.turns[axis] * std::sin(waves.turnRates[axis] * ran) * share;
                move[axis] = waves.moves[axis] * std::sin(waves.moveRates[axis] * ran) * share * strength;
            }
            const auto moved = Math::ToMap({move[0], move[1], move[2]});
            pose.TurnInModel({reaction.joint, ControlTurn(turn, 1, strength), {moved.x, moved.y, moved.z}});
        }
    }

    void AddShake(const ChampionAssets::CameraShake& shake, float since, float scale, std::uint32_t seed, ViewShake& out) {
        constexpr float Tau = 2 * std::numbers::pi_v<float>;
        if (since < 0 || since >= shake.duration || scale <= 0) return;
        float weight = scale;
        if (shake.blendIn > 0 && since < shake.blendIn) weight *= since / shake.blendIn;
        if (const float left = shake.duration - since; shake.blendOut > 0 && left < shake.blendOut) weight *= left / shake.blendOut;
        const auto wave = [&](const ChampionAssets::Oscillator& oscillator) {
            const float drawn = Drawn(seed), start = oscillator.randomStart ? drawn * Tau : 0;
            return oscillator.amplitude * std::sin(start + oscillator.frequency * since) * weight;
        };

        out.pitch += wave(shake.pitch);
        out.yaw += wave(shake.yaw);
        out.roll += wave(shake.roll);
        out.fieldOfView += wave(shake.fieldOfView);
        out.hudRight += wave(shake.hudRight);
        out.hudDown += wave(shake.hudDown);
    }

    float RadialShare(const ChampionAssets::CameraShake& shake, float distance) {
        if (!shake.radial) return 1;
        if (shake.innerRadius >= shake.outerRadius) return distance < shake.innerRadius ? 1.0f : 0.0f;
        const float left = 1 - std::clamp((distance - shake.innerRadius) / (shake.outerRadius - shake.innerRadius), 0.0f, 1.0f);
        return std::pow(left, shake.falloff);
    }

    void AddFalls(const ChampionAssets::CameraShakes& shakes, const Track& track, const Doings& doings, double time, bool ownEyes, ViewShake& out) {
        constexpr float HardLandingSpeed = 2000, Weakest = 0.1f;
        const TrackRecord* now = PointAt(track, time);
        if (!now) return;
        const auto clock = static_cast<float>(time);
        const auto jump = [&](float at) {
            if (ownEyes) AddShake(shakes.jump, clock - at, 1, 0, out);
        };

        // Only a landing on foot has the game's word of one. A fall that ends in a dash, in flight or on a wall has none.
        const auto landed = [&](float at) {
            constexpr std::uint8_t LandingEffects = 8;
            constexpr float Unsure = 0.1f;
            return std::ranges::any_of(Window(doings.flash, at - Unsure, at + doings.lead + Unsure), [&](const FlashRecord& event) { return event.player == doings.slot && Is(event, EventCode::SpecialEffect) && event.slot == LandingEffects; });
        };
        const auto land = [&](float at, float speed) {
            if (HasEvents(doings) ? landed(at) : speed > 0) AddShake(shakes.land, clock - at, std::clamp(std::abs(speed) / HardLandingSpeed, Weakest, 1.0f), static_cast<std::uint32_t>(at * 1000), out);
        };

        const Falls falls = FallsUntil(track.points, static_cast<int>(now - track.points.data()), clock, 0, {doings.flash, doings.slot});
        for (const FallSpan& fall : falls.All()) {
            jump(fall.start);
            for (const FallSpan::Rise& rise : std::span(fall.rises).first(fall.riseCount)) {
                if (rise.landed == FLT_MAX) continue;
                land(rise.landed, rise.landing);
                jump(rise.from);
            }
            land(fall.end, fall.landing);
        }
    }

    float StrafeTilt(const Track& track, double time) {
        constexpr float MostTilt = 0.5f, TiltSeconds = 1.5f, ReturnSeconds = 0.2f;
        constexpr float LookBack = 4, SlowestStrafe = 100;
        // The sine of a sixteenth of a turn: the keys lead along eighths of one.
        constexpr float LeastSideways = 0.383f;
        const auto clock = static_cast<float>(time);
        const auto tiltAfter = [](float seconds) { return MostTilt * Eased(0, TiltSeconds, seconds); };
        float tilt = 0, side = 0, since = 0;
        for (const TrackRecord& from : Window(track.points, clock - LookBack, clock)) {
            if (&from == &track.points.back()) break;
            const TrackRecord& to = (&from)[1];
            const float seconds = to.at - from.at, yaw = static_cast<float>(from.yaw) * std::numbers::pi_v<float> / 180;
            const float x = to.x - from.x, y = to.y - from.y;
            const float distance = std::hypot(x, y), right = y * std::cos(yaw) - x * std::sin(yaw);
            float now = 0;
            if (seconds > 0 && seconds <= LongestTrackGap && distance > SlowestStrafe * seconds && std::abs(right) > LeastSideways * distance) now = std::copysign(1.0f, right);
            // In the air they drift on with the key let go, so a strafe only begins on the ground.
            if (now != side && (Falling(from) || Falling(to))) now = 0;
            if (now == side) continue;
            if (const float ago = clock - from.at; ago < ReturnSeconds) tilt += side * tiltAfter(clock - since) * (1 - ago / ReturnSeconds);
            side = now;
            since = from.at;
        }
        return tilt + side * tiltAfter(clock - since);
    }
} // namespace MatchLedger::FightPose
