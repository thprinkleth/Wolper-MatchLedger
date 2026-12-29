#include "FightView/MatchLedgerFightPoseInternal.h"

#include <algorithm>
#include <cmath>
#include <ranges>

namespace MatchLedger::FightPose::Detail {

    using ChampionMoves::SlotPlay;
    using ChampionMoves::TreeSlot;

    namespace {
        // The slot that raises the weapon, which the view starts (Doings::drawn) and no device's event.
        constexpr int Draw = static_cast<int>(TreeSlot::Retrieve);
        constexpr std::uint8_t NoEquip = 0xff;

        bool AtOnce(float one, float other) {
            return std::abs(one - other) < SameMoment;
        }

        // Of the tree's nodes by their bits (SlotPlay::nodes).
        unsigned Fullest(unsigned nodes) {
            return nodes & (0u - nodes);
        }
    } // namespace

    bool LetGoByStart(const FlashRecord& shot, std::span<const FlashRecord> ring) {
        for (const FlashRecord& before : std::views::reverse(Window(ring, shot.at - SameMoment, shot.at + SameMoment)))
            if (&before < &shot && before.player == shot.player && Is(before, EventCode::Start)) return before.slot != shot.slot;
        return false;
    }

    SlotNode::SlotNode(const ChampionMoves::TreePlays& tree, const ChampionMoves::AbilityChains& chains, const ChampionMoves::AbilityClips& support, std::span<const ChampionMoves::DeviceSlot> deviceSlots, bool shoots, bool reloads, const Doings& doings) : tree_(tree), doings_(doings) {
        const auto hold = [this](int child, const SlotPlay& play, std::uint8_t equip, std::uint8_t pawnEvent = 0, float afterFire = 0) {
            if (child > 0 && child < Children && !play.splitOnly) slots_[child] = {&play, equip, pawnEvent, afterFire};
        };
        if (shoots) hold(static_cast<int>(TreeSlot::Fire), tree.fire, WeaponSlot);
        if (reloads) hold(static_cast<int>(TreeSlot::Reload), tree.reload, WeaponSlot);
        for (int ability = 0; ability < static_cast<int>(ChampionMoves::AbilitySlots); ++ability)
            if (chains[ability].Any() || tree.abilities[ability].stands) hold(static_cast<int>(TreeSlot::Alt) + ability, tree.abilities[ability], ChampionMoves::AbilityEquipSlotOf[ability]);
        if (support.Any()) hold(static_cast<int>(TreeSlot::Support), tree.support, ChampionMoves::SupportEquipSlot);
        if (const auto [play, draws] = DrawFor(tree, doings); !draws.clips.empty()) hold(Draw, play, NoEquip);
        for (const auto& slot : deviceSlots)
            if (slot.chain.Any()) hold(slot.child, slot.play, slot.equip, slot.pawnEvent, slot.afterFire);
    }

    SlotNode SlotNode::On(unsigned nodes) const {
        const auto isOn = [nodes](const Slot& slot) { return slot.play && (!slot.play->nodes || (slot.play->nodes & nodes)); };
        unsigned inside = 0; // The slots of nodes inside the branches of these ones' slots.
        for (const Slot& slot : slots_)
            if (isOn(slot)) inside |= slot.play->holds;

        SlotNode on = *this;
        on.nodes_ = nodes;
        for (int child = 0; child < Children; ++child)
            if (!isOn(slots_[child]) && !((inside >> child) & 1u)) on.slots_[child] = {};
        return on;
    }

    bool SlotNode::Starts(const FlashRecord& record, std::uint8_t played, int child) const {
        const auto& [play, equip, pawnEvent, afterFire] = slots_[child];
        if (!play || record.player != doings_.slot) return false;
        if (pawnEvent) return record.code == pawnEvent;
        if (afterFire > 0) return WindsDown(doings_, record, afterFire);
        if (child == static_cast<int>(TreeSlot::Reload)) return Is(record, EventCode::Reload);
        if (played != equip) return false;
        if (play->startsOnFire) return IsFire(record) && !(doings_.ownGame && LetGoByStart(record, doings_.flash));
        if (play->startsOnAim && Is(record, EventCode::Targeting)) return AimedUseAt(doings_, equip, record.at).aimed == record.at;
        if (child == static_cast<int>(TreeSlot::Fire) && Is(record, EventCode::Start) && !tree_.PlaysShot(record.value)) return false;
        return (!play->needsAim && Is(record, EventCode::Start)) || (play->startsOnBuildUp && Is(record, EventCode::BuildUp));
    }

    unsigned SlotNode::NodesOf(int child) const {
        const unsigned all = slots_[child].play->nodes;
        return all & nodes_ ? all & nodes_ : all;
    }

    bool SlotNode::SameNode(int child, int other) const {
        const unsigned own = NodesOf(child), others = NodesOf(other);
        return !own || !others || (others & Fullest(own));
    }

    bool SlotNode::LeavesAlone(int child, int other) const {
        const SlotPlay& play = *slots_[child].play;
        return nodes_ == EveryNode ? (play.yieldsTo >> other) & 1u : (play.yieldsOn[other] & Fullest(NodesOf(child))) != 0;
    }

    float SlotNode::BlendOver(int taker, int child) const {
        return taker == Draw && RaisedAtOnce(doings_) ? 0 : slots_[taker].play->blendOver[child];
    }

    SlotNode::Takeover SlotNode::TakenFrom(int child, float started, float left, float until) const {
        if (!slots_[child].play) return {};
        // The recording keeps the game's order within a tick, so of the events at the start's own moment those after it count.
        const auto events = Window(doings_.flash, started - SameMoment, until);
        auto from = std::find_if(events.begin(), events.end(), [started](const FlashRecord& record) { return record.at >= started + SameMoment; });
        for (auto each = from; each != events.begin();)
            if (--each; Starts(*each, EquipPlayed(tree_, doings_, *each), child)) {
                from = each + 1;
                break;
            }

        const auto takes = [&](float at, int other) { return other != child && SameNode(child, other) && !(at + SameMoment <= left && LeavesAlone(other, child)); };
        Takeover taker;
        if (const float drawn = doings_.drawn; slots_[Draw].play && drawn >= started + SameMoment && drawn <= until && takes(drawn, Draw)) taker = {drawn, Draw};
        for (; from != events.end() && from->at < taker.at; ++from) {
            const std::uint8_t played = EquipPlayed(tree_, doings_, *from);
            for (int other = 1; other < Children; ++other)
                if (Starts(*from, played, other) && takes(from->at, other)) return {from->at, other};
        }
        return taker;
    }

    float SlotNode::GoesUntil(int child, float started, float left, float until) const {
        const Takeover taker = TakenFrom(child, started, left, until);
        return taker.child ? (std::min)(left, taker.at + BlendOver(taker.child, child)) : left;
    }

    std::array<int, SlotNode::Children> SlotNode::Settle(Plays& plays, float clock) const {
        // Of the plays that are over, one still matters if another's start may have been ignored over it.
        const auto goesOn = [clock](const ChainClip& play) { return play.clip >= 0 && clock < play.left + play.blendOut; };
        float earliest = FLT_MAX;
        for (const ChainClip& play : plays)
            if (goesOn(play)) earliest = (std::min)(earliest, play.started);

        std::array<int, Children> order{};
        std::size_t count = 0;
        for (int child = 1; child < Children; ++child) {
            if (!slots_[child].play || (!goesOn(plays[child]) && plays[child].left <= earliest)) plays[child] = {};
            if (plays[child].clip >= 0) order[count++] = child;
        }
        const auto shown = std::span(order).first(count);

        std::array<Takeover, Children> taken{};
        for (const int child : shown) {
            const float started = plays[child].started;
            if (HasEvents(doings_)) {
                taken[child] = TakenFrom(child, started, plays[child].left, clock);
                continue;
            }
            // Older files without the events leave the node to the newest start that takes it.
            for (const int other : shown) {
                const float at = plays[other].started;
                if (at > started && at < taken[child].at && (at + SameMoment > plays[child].left || !LeavesAlone(other, child))) taken[child] = {at, other};
            }
        }
        const auto startedBefore = [&](int one, int other) {
            if (!AtOnce(plays[one].started, plays[other].started)) return plays[one].started < plays[other].started;
            return taken[one].child == other && taken[other].child != one;
        };
        for (std::size_t each = 1; each < count; ++each)
            for (std::size_t at = each; at > 0 && startedBefore(shown[at], shown[at - 1]); --at)
                std::swap(shown[at], shown[at - 1]);

        for (const int child : shown) {
            const auto ignoredOver = [&](int other) {
                const ChainClip& playing = plays[other];
                const float started = plays[child].started;
                if (other == child || playing.clip < 0 || !SameNode(other, child) || !LeavesAlone(child, other)) return false;
                if ((slots_[other].play->holds >> child) & 1u) return false;
                const bool wasOn = AtOnce(playing.took, started) ? taken[child].child != other : playing.took < started;
                return wasOn && playing.left >= started + SameMoment && taken[other].at >= started;
            };
            const auto over = std::ranges::find_if(shown, ignoredOver);
            if (over == shown.end()) continue;
            const float free = plays[*over].left;
            plays[child] = {};
            plays[child].left = free;
        }

        for (const int child : shown) {
            ChainClip& play = plays[child];
            if (play.clip < 0) continue;
            for (const int from : shown)
                if (taken[from].child == child && AtOnce(taken[from].at, play.took) && plays[from].left > play.took && slots_[child].play->nodes) play.blendIn = BlendOver(child, from);
            play.weight = play.WeightAt(clock);
        }
        for (const int child : shown) {
            const Takeover& taker = taken[child];
            if (taker.at > clock || slots_[child].play->goesOnUnder) continue;
            const ChainClip& over = plays[taker.child];
            const SlotPlay& by = *slots_[taker.child].play;
            const bool blendsIn = over.clip >= 0 && AtOnce(over.took, taker.at) && clock < over.took + over.blendIn;
            plays[child].weight = blendsIn ? plays[child].WeightAt(taker.at) : by.stands ? plays[child].WeightAt(taker.at) * (1 - Blended(BlendOver(taker.child, child), clock - taker.at)) : 0;
        }
        return order;
    }

} // namespace MatchLedger::FightPose::Detail
