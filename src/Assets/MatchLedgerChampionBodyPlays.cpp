#include "Assets/MatchLedgerChampionMoves.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace MatchLedger::ChampionMoves {
    namespace {
        namespace BodyWay = ChampionModel::BodyWay;
        using ChampionModel::BodyParts;
        using Shares = std::vector<float>;

        // Puts the parts together, each and each of its shares once.
        class PartList {
        public:
            explicit PartList(const ChampionModel::Clips& clips) : clips_(clips) {}

            // The share a blend's target takes of every joint.
            Shares Below(const std::vector<std::string>& joints, float weight, bool inPlace) {
                Shares shares(clips_.parents.size(), 0.0f);
                for (const std::string& name : joints)
                    if (const int joint = clips_.FindJoint(name); joint >= 0) TakeBranch(shares, joint, weight, inPlace);
                return shares;
            }

            void TakeBranch(Shares& shares, int joint, float weight, bool inPlace) {
                std::fill(shares.begin() + joint, shares.begin() + clips_.ends[static_cast<std::size_t>(joint)], weight);
                if (!inPlace && clips_.parents[static_cast<std::size_t>(joint)] >= 0) keepTurn_.insert(joint);
            }

            // -1 for one that shows nowhere.
            int ShareNumber(Shares shares) {
                if (std::all_of(shares.begin(), shares.end(), [](float share) { return share <= 0; })) return -1;
                return NumberOf(parts_.shares, std::move(shares));
            }

            // -1 for one that shows no way the body goes.
            int PartNumber(const BodyParts::Part& part) {
                if (std::all_of(part.begin(), part.end(), [](int share) { return share < 0; })) return -1;
                return NumberOf(parts_.parts, part);
            }

            // What two shares take together.
            int Together(int one, int other) {
                if (one < 0 || other < 0) return (std::max)(one, other);
                Shares both = parts_.shares[static_cast<std::size_t>(one)];
                const Shares& more = parts_.shares[static_cast<std::size_t>(other)];
                for (std::size_t joint = 0; joint < both.size(); ++joint)
                    both[joint] = (std::min)(both[joint] + more[joint], 1.0f);
                return ShareNumber(std::move(both));
            }

            const BodyParts::Part& PartAt(int number) const {
                return parts_.parts[static_cast<std::size_t>(number)];
            }

            std::shared_ptr<const BodyParts> Take() {
                parts_.keepTurn.assign(keepTurn_.begin(), keepTurn_.end());
                return std::make_shared<const BodyParts>(std::move(parts_));
            }

        private:
            template<typename Value>
            static int NumberOf(std::vector<Value>& all, Value value) {
                const auto known = std::find(all.begin(), all.end(), value);
                const int number = static_cast<int>(known - all.begin());
                if (known == all.end()) all.push_back(std::move(value));
                return number;
            }

            const ChampionModel::Clips& clips_;
            BodyParts parts_;
            std::set<int> keepTurn_;
        };

        // Of the blends above each place a clip plays at, the shares multiply, and the places add up.
        Shares SharesAt(const std::vector<BlendSides>& places, const std::vector<Shares>& overBlend, std::size_t joints) {
            Shares shares(joints, 0.0f);
            for (const BlendSides& sides : places) {
                Shares here(joints, 1.0f);
                for (const auto& [blend, over] : sides) {
                    const Shares& target = overBlend[static_cast<std::size_t>(blend)];
                    for (std::size_t joint = 0; joint < joints; ++joint)
                        here[joint] *= over ? target[joint] : 1 - target[joint];
                }
                for (std::size_t joint = 0; joint < joints; ++joint)
                    shares[joint] = (std::min)(shares[joint] + here[joint], 1.0f);
            }
            return shares;
        }

        const AbilityClips* ChainOfChild(const Moves& moves, int child) {
            constexpr int FirstAbility = static_cast<int>(TreeSlot::Alt);
            if (child >= FirstAbility && child < FirstAbility + static_cast<int>(AbilitySlots)) return &moves.abilities[static_cast<std::size_t>(child - FirstAbility)];
            const auto own = std::find_if(moves.deviceSlots.begin(), moves.deviceSlots.end(), [child](const DeviceSlot& slot) { return slot.child == child; });
            return own == moves.deviceSlots.end() ? nullptr : &own->chain;
        }

        // The runs a slot holds under its clip are the body's own movement while it plays (Moves::postures). Its hold is not, even
        // where the legs stand in the same clip, as in Atlas's ultimate.
        bool MovesUnder(const Moves& moves, int child, int clip) {
            const auto* chain = ChainOfChild(moves, child);
            const auto ability = static_cast<std::size_t>(child - static_cast<int>(TreeSlot::Alt));
            if (!chain || chain->overJoint < 0 || ability >= AbilitySlots || clip == chain->hold) return false;
            const Stance& legs = moves.postures[ability];
            return clip == legs.idle || clip == legs.takeOff || clip == legs.jumpUp || clip == legs.jumpDown || clip == legs.land || std::find(legs.run.begin(), legs.run.end(), clip) != legs.run.end();
        }
    } // namespace

    void FindBodyPlays(Moves& moves, const ChampionModel::Clips& clips, const TreeSlots& slots) {
        const std::size_t joints = clips.parents.size();
        PartList list(clips);
        BodyParts::Part usual{};
        usual.fill(-1);
        usual[BodyWay::Standing] = list.ShareNumber(Shares(joints, 1.0f));
        if (moves.upperBody >= 0) {
            Shares upper(joints, 0.0f);
            list.TakeBranch(upper, moves.upperBody, 1, false);
            std::fill(usual.begin() + BodyWay::Turning, usual.end(), list.ShareNumber(std::move(upper)));
        }
        moves.usualPart = list.PartNumber(usual);

        std::vector<Shares> overBlend;
        for (const PartBlend& blend : slots.partBlends)
            overBlend.push_back(list.Below(blend.joints, blend.weight, blend.inPlace));
        std::vector<int> shareAt;
        for (const auto& places : slots.places)
            shareAt.push_back(list.ShareNumber(SharesAt(places, overBlend, joints)));

        for (const BodyPlayNames& names : slots.bodyPlays) {
            BodyPlay play{names.child, {}};
            const auto* chain = ChainOfChild(moves, names.child);
            BodyParts::Part whole{};
            whole.fill(-1);
            for (const BodyClipNames& each : names.clips) {
                const int clip = clips.Find(each.clip);
                if (clip < 0 || MovesUnder(moves, names.child, clip)) continue;
                BodyParts::Part part{};
                for (std::size_t way = 0; way < BodyWay::Count; ++way) {
                    part[way] = each.at[way] < 0 ? -1 : shareAt[static_cast<std::size_t>(each.at[way])];
                    whole[way] = list.Together(whole[way], part[way]);
                }
                // A slot's own jump goes over what it holds on the ground, which stays under it in the air.
                if (chain && clip == chain->jumpUp && !play.clips.empty()) {
                    BodyPlay::Shown& held = play.clips.front();
                    BodyParts::Part both = list.PartAt(held.part);
                    for (std::size_t way = 0; way < BodyWay::Count; ++way)
                        both[way] = list.Together(both[way], part[way]);
                    held.part = list.PartNumber(both);
                    continue;
                }
                if (const int number = list.PartNumber(part); number >= 0) play.clips.push_back({clip, each.set, each.withRun, number});
            }
            play.whole = list.PartNumber(whole);
            if (!play.clips.empty()) moves.bodyPlays.push_back(std::move(play));
        }
        moves.bodyParts = list.Take();
    }
} // namespace MatchLedger::ChampionMoves
