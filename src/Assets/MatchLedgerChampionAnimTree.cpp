#include "Assets/MatchLedgerChampionAssetsInternal.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace MatchLedger::ChampionAssets::Detail {

    std::vector<TreeChild> ChildrenOf(const PackageFile& file, const PackageFile::Object* node) {
        std::vector<TreeChild> children;
        if (node) file.ForEachStruct(Field(node->properties, "children"), [&](const Members& child) { children.push_back({ExportIn(Field(child, "anim")), file.NameIn(Field(child, "name"))}); });
        return children;
    }

    // The ring code with which the devices of channel nodes whose children are their states flash each change: Generic1,
    // Generic3 for Talus's Telepunch and Zhin's ultimate (their Generic1 steers other things). 0 for any other node.
    // Nyx's and Caspian's nodes are of the kind, but their recordings don't flash the states in this way.
    std::uint8_t StateFlashOf(std::string_view className) {
        constexpr std::uint8_t Generic1 = 0x50, Generic3 = 0x52;
        if (className == "tganimnodechannelfire_azaanult" || className == "tganimnodechannelfire_corvusult" || className == "tganimnodechannelfire_vatuult" || className == "tganimnodechannelfire_omenq") return Generic1;
        return className == "tganimnodechannelfire_telepunch" || className == "tganimnodechannelfire_spite" ? Generic3 : 0;
    }

    // The equip slot of a node's equip point (m_EqpPoint): the alternate fire's, and offhands 1 to 3 at slots 2 to 4. 0 for
    // any other.
    unsigned EquipOfPoint(std::string_view point) {
        constexpr std::string_view Offhand = "eqp_offhand_";
        constexpr unsigned AltFireEquip = 16;
        if (point == "eqp_alt_fire") return AltFireEquip;
        if (!point.starts_with(Offhand) || point.size() != Offhand.size() + 1 || point.back() < '1' || point.back() > '3') return 0;
        return static_cast<unsigned>(point.back() - '0') + 1;
    }

    // The place among the abilities (ChampionMoves::AbilityEquipSlotOf) of the device at an equip point, -1 for none.
    int AbilityAtPoint(std::string_view point) {
        const auto& slots = ChampionMoves::AbilityEquipSlotOf;
        const auto found = std::find(slots.begin(), slots.end(), EquipOfPoint(point));
        return found == slots.end() ? -1 : static_cast<int>(found - slots.begin());
    }

    // TgAnimNodeBlendList's DefaultBlendTime, which a node of its class or a subclass takes where it keeps none.
    constexpr float BlendListDefaultTime = 0.25f;

    template<typename Number>
    std::vector<Number> NumbersIn(const PackageObjects::Property* array) {
        std::vector<Number> numbers;
        if (!array) return numbers;
        GamePackage::Reader values(array->value);
        const std::size_t count = values.ReadSize();
        for (std::size_t each = 0; each < count && !values.Failed(); ++each)
            numbers.push_back(values.Read<Number>());
        if (values.Failed()) numbers.clear();
        return numbers;
    }

    // The seconds such a node blends over from one child to another, as its GetBlendTime finds them: the time listed for the
    // pair, else the child's own, else its DefaultBlendTime.
    class BlendTimes {
    public:
        BlendTimes(const PackageFile& file, const PackageFile::Object& node, float classDefault) : usual_(NumberIn(Field(node.properties, "defaultblendtime"), classDefault)), byChild_(NumbersIn<float>(Field(node.properties, "childblendtimes"))) {
            file.ForEachStruct(Field(node.properties, "specificchildblendtimes"), [this](const Members& entry) { byPair_.try_emplace({IntegerIn(Field(entry, "fromchild"), 0), IntegerIn(Field(entry, "tochild"), 0)}, NumberIn(Field(entry, "blendtime"), 0)); });
        }

        float Between(int from, int to) const {
            if (const auto pair = byPair_.find({from, to}); pair != byPair_.end()) return pair->second;
            const auto child = static_cast<std::size_t>(to);
            return child < byChild_.size() && byChild_[child] >= 0 ? byChild_[child] : usual_;
        }

    private:
        float usual_;
        std::vector<float> byChild_;
        std::map<std::pair<int, int>, float> byPair_;
    };

    // How fast a direction node's shares follow where the player goes.
    float TurnRateOf(const PackageFile::Object& node) {
        constexpr float ClassDefault = 10;
        return NumberIn(Field(node.properties, "m_blendspeed"), ClassDefault);
    }

    DirectionClips DirectionClipsOf(const PackageFile& file, const PackageFile::Object& node) {
        // The node's order is forward, back, left, right, forward right, forward left, back right and back left, then standing.
        constexpr std::array<std::size_t, ChampionMoves::RunDirections> Clockwise = {0, 4, 3, 6, 1, 7, 2, 5};
        std::vector<std::string> anims;
        file.ForEachStruct(Field(node.properties, "anims"), [&](const Members& anim) { anims.push_back(file.NameIn(Field(anim, "animname"))); });
        DirectionClips clips;
        for (std::size_t direction = 0; direction < Clockwise.size(); ++direction)
            if (Clockwise[direction] < anims.size() && anims[Clockwise[direction]] != "none") clips.run[direction] = anims[Clockwise[direction]];
        if (FlagIn(Field(node.properties, "m_bincludestandinganim"), false) && anims.size() > Clockwise.size() && anims[Clockwise.size()] != "none") clips.standing = anims[Clockwise.size()];
        return clips;
    }

    // The blend times of a fall node, whose children are told apart by name, and the rates of the clips under it.
    ChampionMoves::FallBlends FallBlendsOf(PackageFile& file, const PackageFile::Object& node) {
        using ChampionMoves::FallState;
        constexpr std::array<std::pair<std::string_view, FallState>, 6> Named = {{{"up", FallState::TakeOff}, {"uploop", FallState::Rise}, {"pre-down", FallState::Apex}, {"down", FallState::Fall}, {"land", FallState::Land}, {"none", FallState::Standing}}};
        const auto children = ChildrenOf(file, &node);
        const auto stateAt = [&](int child) -> std::optional<std::size_t> {
            if (child < 0 || static_cast<std::size_t>(child) >= children.size()) return std::nullopt;
            const auto found = std::find_if(Named.begin(), Named.end(), [&](const auto& each) { return each.first == children[static_cast<std::size_t>(child)].name; });
            if (found == Named.end()) return std::nullopt;
            return static_cast<std::size_t>(found->second);
        };

        ChampionMoves::FallBlends blends;
        for (auto& from : blends.seconds)
            from.fill(NumberIn(Field(node.properties, "defaultblendtime"), BlendListDefaultTime));
        file.ForEachStruct(Field(node.properties, "specificchildblendtimes"), [&](const Members& entry) {
            const auto from = stateAt(IntegerIn(Field(entry, "fromchild"), 0)), to = stateAt(IntegerIn(Field(entry, "tochild"), 0));
            if (from && to) blends.seconds[*from][*to] = NumberIn(Field(entry, "blendtime"), 0);
        });
        blends.groundAnew = FlagIn(Field(node.properties, "bplayactivechild"), false);

        // While a landing shows, the node sets the rate of this group of the tree's clips (m_nmNameLandingSynchGroup), which
        // few landings are in: 1 for a player who stands.
        constexpr std::string_view LandingGroup = "landingsynch";
        constexpr float UsualMovingRate = 2;
        for (std::size_t child = 0; child < children.size(); ++child) {
            const auto state = stateAt(static_cast<int>(child));
            const auto* clip = state ? file.At(children[child].index) : nullptr;
            if (!clip) continue;
            if (const float rate = NumberIn(Field(clip->properties, "rate"), 1); rate > 0) blends.rates[*state] = rate;
            if (file.NameIn(Field(clip->properties, "synchgroupname")) == LandingGroup) blends.landsMoving = NumberIn(Field(node.properties, "m_flandingmovementplayrate"), UsualMovingRate);
        }
        return blends;
    }

    // Reads a tree with its toggles (TgAnimNodeToggleWithTransition) off, or on when toggled.
    class TreeReader {
    public:
        explicit TreeReader(PackageFile& file, bool toggled = false) : file_(file), toggled_(toggled) {}
        std::vector<TreeChild> Children(int index) {
            return ChildrenOf(file_, file_.At(index));
        }

        // The first clip down a node's usual branches, and whether it loops. Trees share nodes between branches
        // many times over, so each node's answer is kept, and one being worked out reads as none.
        std::pair<std::string, bool> FirstClip(int index, int depth = 0) {
            if (index < 0 || depth > Deepest) return {};
            if (const auto known = firstClips_.find(index); known != firstClips_.end()) return known->second;
            firstClips_[index] = {};
            const auto* node = file_.At(index);
            auto clip = ClipOf(node);
            for (const int child : Branches(node)) {
                if (!clip.first.empty()) break;
                clip = FirstClip(child, depth + 1);
            }
            return firstClips_[index] = clip;
        }

        // What a held loop plays: the first clip down its branches that loops, as Raum's channel warms up before "fire_loop".
        std::string LoopingClip(int index) {
            std::set<int> seen;
            if (auto found = FindLooping(index, 0, seen); !found.empty()) return found;
            return FirstClip(index).first;
        }

        // The first node of a class down a node's branches, -1 for none.
        int FindNode(int index, std::string_view className) {
            std::set<int> seen;
            return FindNode(index, className, 0, seen);
        }

        // The same for a class whose name holds a word.
        int FindNodeLike(int index, std::string_view classWord) {
            std::set<int> seen;
            return FindNodeLike(index, classWord, 0, seen);
        }

        // Every node of a class whose name holds a word, in the order the usual branches come to them.
        std::vector<int> NodesLike(int index, std::string_view classWord) {
            std::set<int> seen;
            std::vector<int> found;
            FindNodesLike(index, classWord, 0, seen, found);
            return found;
        }

        // What a slot plays. A node that names its children as a channel or a grenade's cook chains them,
        // and a sequence chain plays its first child, then its second.
        ChampionMoves::SlotNames Slot(int index, int depth = 0) {
            if (index < 0 || depth > Deepest) return {};
            if (const auto known = slots_.find(index); known != slots_.end()) return known->second;
            slots_[index] = {};
            return slots_[index] = ReadSlot(index, depth);
        }

        // The children of the first node down the usual branches that picks by fire mode, in mode order, and the fit
        // node above it, which fits every mode's shot to its refire time (Zhin's strikes).
        std::vector<int> FireModes(int index, ChampionMoves::DurationFit& fit, int depth = 0) {
            constexpr int DeepestMode = 6;
            if (index < 0 || depth > DeepestMode) return {};
            const auto* node = file_.At(index);
            if (node && node->className.find("firemode") != std::string::npos) {
                std::vector<int> modes;
                for (const auto& child : ChildrenOf(file_, node))
                    modes.push_back(child.index);
                return modes;
            }
            if (!fit.fits && !FitsReload(node)) fit = FitOf(node);
            const auto branches = Branches(node);
            return branches.empty() ? std::vector<int>{} : FireModes(branches.front(), fit, depth + 1);
        }

        // What a fire mode plays. A mode that leans its shot into the way the player runs plays its standing clip, which
        // the shot plays over the run as every shot does: Zhin's strikes.
        ChampionMoves::SlotNames ModeSlot(int index) {
            const auto* node = file_.At(index);
            if (!node || node->className != "tganimnodeblendanimsbydirection") return Slot(index);
            const DirectionClips clips = DirectionClipsOf(file_, *node);
            ChampionMoves::SlotNames slot;
            slot.start = clips.standing.empty() ? clips.run[0] : clips.standing;
            return slot;
        }

        // The stance the nodes under a slot play: its standing loop, its direction node's runs, and the jump of
        // the fall node that holds clips of its own (a tree's outer fall nodes hold whole slot nodes in every child).
        ChampionMoves::StanceNames Stance(int index) {
            ChampionMoves::StanceNames stance;
            stance.idle = FirstClip(index).first;
            std::set<int> seen;
            const RunNodes runs = FindRun(index, 0, seen);
            if (runs.run >= 0) stance.run = DirectionClipsOf(file_, *file_.At(runs.run)).run;
            if (runs.chain >= 0) TakeLeadIn(runs.chain, stance);
            stance.fasterRuns = FasterRuns(index);
            if (const int fall = StanceFall(index); fall >= 0) {
                stance.takeOff = FallClip(fall, "up");
                stance.jumpUp = FallClip(fall, "uploop");
                stance.jumpDown = FallClip(fall, "down");
                stance.land = FallClip(fall, "land");
            }
            return stance;
        }

        // The node under a slot that keeps being in combat and out of it apart, -1 for none, and what it plays on one side.
        int CombatNode(int index) {
            return FindNode(index, "tganimnodeblendbycombatwithtransition");
        }

        int CombatSide(int node, std::string_view side) {
            for (const auto& child : Children(node))
                if (child.name == side) return child.index;
            return -1;
        }

        // What a slot goes over to out of combat. A node with a way there of its own plays that until a clip of it ends.
        ChampionMoves::CalmNames Calm(int index) {
            const int node = CombatNode(index), calm = CombatSide(node, "outofcombat"), way = CombatSide(node, "transitionoutofcombat");
            if (calm < 0) return {};

            ChampionMoves::CalmNames names;
            names.stance = Stance(calm);
            names.blend = NumberIn(Field(file_.At(node)->properties, "defaultblendtime"), BlendListDefaultTime);
            if (way < 0) {
                TakeSettling(calm, names.stance);
                return names;
            }
            const ChampionMoves::StanceNames shown = Stance(way);
            names.stance.settling = {shown.idle};
            names.stance.settlingBlend = names.blend;
            names.stance.leadIn = shown.run;
            names.stance.leadInBlend = names.blend;
            names.settlesOnce = true;
            return names;
        }

        // The runs after the slowest of the first speed node under a slot that has one for each of several speeds.
        std::vector<std::array<std::string, ChampionMoves::RunDirections>> FasterRuns(int index) {
            for (const int speeds : NodesLike(index, "blendbyspeed")) {
                std::vector<std::array<std::string, ChampionMoves::RunDirections>> runs;
                for (const auto& child : Children(speeds))
                    if (const auto* node = file_.At(child.index); node && node->className == "tganimnodeblendanimsbydirection") runs.push_back(DirectionClipsOf(file_, *node).run);
                if (runs.size() < 2) continue;
                runs.erase(runs.begin());
                return runs;
            }
            return {};
        }

        // The fall node of the stance under a slot, as Stance takes its jump from. -1 for none.
        int StanceFall(int index) {
            std::set<int> seen;
            std::vector<int> falls;
            FindNodes(index, "tganimblendbyfall", 0, seen, falls);
            for (const int fall : falls) {
                const std::string up = FallClip(fall, "uploop");
                if (!up.empty() && up != FallClip(fall, "none")) return fall;
            }
            return -1;
        }

        std::string FallClip(int fall, std::string_view name) {
            const auto children = ChildrenOf(file_, file_.At(fall));
            const auto found = std::find_if(children.begin(), children.end(), [name](const TreeChild& child) { return child.name == name && child.index >= 0; });
            return found == children.end() ? std::string() : FirstClip(found->index).first;
        }

        // What the other stance of the first stance transitioner under a node plays, and the seconds after which it goes
        // back. Empty for none. Such a node with no transitions of its own only follows the others' stance.
        std::pair<std::string, float> SecondStance(int index) {
            const int node = FindNode(index, "tganimnodestancetransitionersynchronized");
            const auto children = node >= 0 ? Children(node) : std::vector<TreeChild>{};
            if (children.size() != 2 || children[1].index < 0) return {};
            return {FirstClip(children[1].index).first, AlternateReset(node)};
        }

        // What a node was saved blending away from, and the seconds its blend still takes: a new tree runs it out. Playing the
        // node takes the stances under it on to their second.
        std::pair<std::string, float> SavedBlend(int index) {
            const auto* node = index >= 0 ? file_.At(index) : nullptr;
            const float left = node ? NumberIn(Field(node->properties, "blendtimetogo"), 0) : 0;
            if (left <= 0) return {};
            const auto goal = NumbersIn<float>(Field(node->properties, "targetweight"));
            int from = -1;
            std::size_t each = 0;
            file_.ForEachStruct(Field(node->properties, "children"), [&](const Members& child) {
                if (NumberIn(Field(child, "weight"), 0) >= 1 && each < goal.size() && goal[each] <= 0) from = ExportIn(Field(child, "anim"));
                ++each;
            });
            if (from < 0) return {};
            const std::string second = SecondStance(from).first;
            return {second.empty() ? FirstClip(from).first : second, left};
        }

        // Whether the first stance transitioner under a node goes from its second stance to the first as it plays, which
        // changes the stance of every other in the tree with it: Bomb King throws with his right hand after each reload.
        bool GoesToFirstStance(int index) {
            const int node = FindNode(index, "tganimnodestancetransitionersynchronized");
            bool goes = false;
            if (node >= 0) file_.ForEachStruct(Field(file_.At(node)->properties, "stancetransitioncontrol"), [&](const Members& each) { goes = goes || (IntegerIn(Field(each, "fromchild"), 0) == 1 && IntegerIn(Field(each, "tochild"), 0) == 0); });
            return goes;
        }

        // The clips of the first stance transitioner under a node that steps through three stances or more and back to its
        // first, in the order its plays show them, and the seconds without a play after which it starts over: Koga's claws
        // strike 01, 02, 03, then 01 again. A play shows the stance it is in and moves the node on as it starts, though the
        // switch to the next only comes with the next play, or at once where the node resets on tick. Each of the slot nodes
        // that hold it plays it, and the last one shows: two do in Koga's hands, which strike 02, 01, 03. Empty for none.
        std::pair<std::vector<std::string>, float> StanceCycle(int index, std::size_t holders) {
            const int node = FindNode(index, "tganimnodestancetransitionersynchronized");
            const auto* object = node >= 0 ? file_.At(node) : nullptr;
            if (!object) return {};
            const auto children = ChildrenOf(file_, object);
            // The node takes the first transition from its stance.
            std::map<int, int> next;
            file_.ForEachStruct(Field(object->properties, "stancetransitioncontrol"), [&](const Members& each) { next.try_emplace(IntegerIn(Field(each, "fromchild"), 0), IntegerIn(Field(each, "tochild"), 0)); });
            std::vector<std::string> stances;
            int stance = 0;
            do {
                if (stance < 0 || static_cast<std::size_t>(stance) >= children.size() || children[static_cast<std::size_t>(stance)].index < 0 || stances.size() == children.size()) return {};
                stances.push_back(FirstClip(children[static_cast<std::size_t>(stance)].index).first);
                const auto to = next.find(stance);
                if (to == next.end()) return {};
                stance = to->second;
            } while (stance != 0);
            constexpr std::size_t FewestStances = 3;
            if (stances.size() < FewestStances || stances.size() != children.size()) return {};
            if (FlagIn(Field(object->properties, "canresetstanceontick"), false)) std::rotate(stances.begin(), stances.begin() + 1, stances.end());
            std::vector<std::string> shown;
            for (std::size_t play = 1; play <= stances.size(); ++play)
                shown.push_back(stances[(play * holders - 1) % stances.size()]);
            return {std::move(shown), NumberIn(Field(object->properties, "stanceresettime"), 3)};
        }

        // The clips a toggle under a node plays as it goes on and off, of the first that has any, and the seconds it blends
        // over.
        void ToggleTransitions(int index, ChampionMoves::ToggleNames& names) {
            std::set<int> seen;
            std::vector<int> toggles;
            FindNodes(index, "tganimnodetogglewithtransition", 0, seen, toggles);
            for (const int toggle : toggles) {
                const auto children = ChildrenOf(file_, file_.At(toggle));
                int on = -1, off = -1;
                for (int child = 0; child < static_cast<int>(children.size()); ++child) {
                    const auto& [childIndex, name] = children[static_cast<std::size_t>(child)];
                    if (childIndex < 0) continue;
                    if (name == "inactivetoactive") on = child, names.intro = TransitionClip(childIndex, name);
                    if (name == "activetoinactive") off = child, names.outro = TransitionClip(childIndex, name);
                }
                if (names.intro.empty() && names.outro.empty()) continue;
                const auto& node = *file_.At(toggle);
                names.blend = NumberIn(Field(node.properties, "defaultblendtime"), BlendListDefaultTime);
                names.turnBlend = BlendTimes(file_, node, BlendListDefaultTime).Between(off, on);
                return;
            }
        }

        // The clip under a toggle's switch child. Running, it is the target of a blend over the legs, and a part of a
        // blend that is a toggle of its own plays that toggle's switch (Imani's flames, over the upper body).
        std::string TransitionClip(int index, const std::string& switchName, int depth = 0) {
            const auto* node = file_.At(index);
            if (!node || depth > Deepest) return {};
            if (depth > 0 && node->className == "tganimnodetogglewithtransition") {
                for (const auto& child : ChildrenOf(file_, node))
                    if (child.name == switchName && child.index >= 0) return TransitionClip(child.index, switchName, depth + 1);
                return {};
            }
            if (node->className == "tganimblendperbone") {
                const auto parts = ChildrenOf(file_, node);
                for (const auto& part : parts)
                    if (const auto* inner = file_.At(part.index); inner && inner->className == "tganimnodetogglewithtransition") return TransitionClip(part.index, switchName, depth + 1);
                if (parts.size() >= 2) return TransitionClip(parts[1].index, switchName, depth + 1);
            }
            return FirstClip(index).first;
        }

        bool HasToggle(int index) {
            return FindNode(index, "tganimnodetogglewithtransition") >= 0;
        }

        // Whether a slot's clip, on the ground too, is a fall node's rise, which its fall child follows: Octavia's lift.
        bool GivesWayToFall(int index) {
            const auto* node = file_.At(index);
            if (!node || node->className != "tganimblendbyfall") return false;
            const auto children = ChildrenOf(file_, node);
            const auto clipOf = [&](std::string_view name) {
                const auto child = std::ranges::find(children, name, &TreeChild::name);
                return child == children.end() ? std::string() : FirstClip(child->index).first;
            };
            const std::string rise = clipOf("up");
            return !rise.empty() && rise == clipOf("none") && rise != clipOf("down");
        }

        // The clips of the first percent node under a slot (TgAnimBlendByPercent), each with its child's share.
        std::vector<std::pair<float, std::string>> ByCharge(int index) {
            std::vector<std::pair<float, std::string>> byCharge;
            for (const auto& part : SpinParts(FindNode(index, "tganimblendbypercent")))
                byCharge.emplace_back(part.at, part.clip);
            return byCharge;
        }

        // The children of a percent node, empty for any other.
        std::vector<ChampionMoves::SpinPartOf<std::string>> SpinParts(int index) {
            std::vector<ChampionMoves::SpinPartOf<std::string>> parts;
            const auto* node = file_.At(index);
            if (!node || node->className != "tganimblendbypercent") return parts;
            std::vector<float> shares;
            file_.ForEachStruct(Field(node->properties, "m_childparams"), [&](const Members& entry) { shares.push_back(NumberIn(Field(entry, "fpercent"), 0)); });
            const auto children = ChildrenOf(file_, node);
            int before = -1;
            for (std::size_t child = 0; child < children.size() && child < shares.size(); ++child) {
                const int shown = children[child].index;
                if (shown < 0) continue;
                ChampionMoves::SpinPartOf<std::string> part{shares[child]};
                if (!parts.empty()) part.from = shown == before ? parts.back().from : parts.back().at;
                std::tie(part.clip, part.loops) = FirstClip(shown);
                if (const auto* chain = file_.At(shown); chain->className == "tganimsequencechain")
                    if (const auto links = Children(shown); links.size() > 1) part.after = FirstClip(links[1].index).first;
                if (const int recoil = FindNode(shown, "tganimblendbyrecoiltime"); recoil >= 0)
                    if (const auto ways = Children(recoil); ways.size() > 1) {
                        part.held = FirstClip(ways[1].index).first;
                        part.heldAfter = NumberIn(Field(file_.At(recoil)->properties, "m_fmaxrecoiltime"), 0);
                    }
                parts.push_back(std::move(part));
                before = shown;
            }
            return parts;
        }

        // Every clip the branch of the reload slot, or of the one that draws the weapon, can come to, each with what the nodes
        // above it ask for.
        void Reload(int index, ChampionMoves::ReloadNames& reload) {
            CollectReload(index, {}, 0, reload);
        }

        // The same for the single shots of the fire slot's branch.
        ChampionMoves::ShotNames Shots(int index) {
            ChampionMoves::ShotNames shots;
            CollectShots(index, {}, 0, shots);
            return shots;
        }

        // What a break node plays in place of its idle: one of its random node's children, or the one clip or chain it has,
        // whose last clip loops.
        ChampionMoves::IdleBreakNames Breaks(int node) {
            constexpr float ClassWait = 5;
            constexpr float ClassBlend = 0.2f;
            const auto children = Children(node);
            if (children.size() < 2 || children[1].index < 0) return {};

            const auto& properties = file_.At(node)->properties;
            ChampionMoves::IdleBreakNames breaks;
            breaks.soonest = NumberIn(Field(properties, "minimumidletimebeforefidgeting"), ClassWait);
            breaks.latest = NumberIn(Field(properties, "maximumidletimebeforefidgeting"), ClassWait);
            breaks.endsRound = FlagIn(Field(properties, "allowidleanimtocomplete"), true);
            if (file_.NameIn(Field(properties, "fidgettype")) == "ft_chanceonidlecompletes") breaks.eachRound = NumberIn(Field(properties, "chancetofidgetwhenidlecompletes"), 1);
            breaks.blendIn = NumberIn(Field(properties, "blendtofidgetduration"), ClassBlend);
            breaks.blendOut = NumberIn(Field(properties, "blendfromfidgetduration"), ClassBlend);

            const int random = FindNodeLike(children[1].index, "noderandom");
            if (random < 0) {
                std::vector<std::string> clips;
                CollectChain(children[1].index, 0, clips);
                if (!clips.empty()) breaks.choices.push_back({clips.front(), clips.size() > 1 ? clips.back() : std::string()});
                return breaks;
            }

            const auto picks = Children(random);
            std::vector<float> chances;
            file_.ForEachStruct(Field(file_.At(random)->properties, "randominfo"), [&](const Members& entry) { chances.push_back(NumberIn(Field(entry, "chance"), 1)); });
            for (std::size_t pick = 0; pick < picks.size() && pick < chances.size(); ++pick)
                breaks.choices.push_back({FirstClip(picks[pick].index).first, {}, chances[pick]});
            return breaks;
        }

        // What the idle slot plays standing, by which a slot's side that only holds the body up is told. Before any slot is read.
        void StandsOn(int idleSlot) {
            standing_ = FirstClip(idleSlot).first;
        }

    private:
        void FindNodes(int index, std::string_view className, int depth, std::set<int>& seen, std::vector<int>& found) {
            if (index < 0 || depth > Deepest || !seen.insert(index).second) return;
            const auto* node = file_.At(index);
            if (!node) return;
            if (node->className == className) found.push_back(index);
            for (const int child : Branches(node))
                FindNodes(child, className, depth + 1, seen, found);
        }

        void FindNodesLike(int index, std::string_view classWord, int depth, std::set<int>& seen, std::vector<int>& found) {
            if (index < 0 || depth > Deepest || !seen.insert(index).second) return;
            const auto* node = file_.At(index);
            if (!node) return;
            if (node->className.find(classWord) != std::string::npos) found.push_back(index);
            for (const int child : Branches(node))
                FindNodesLike(child, classWord, depth + 1, seen, found);
        }

        static ChampionMoves::DurationFit FitOf(const PackageFile::Object* node) {
            if (!node || node->className != "tganimnodefittoduration") return {};
            return {true, FlagIn(Field(node->properties, "ballowincreasedplayrate"), true), FlagIn(Field(node->properties, "ballowdecreasedplayrate"), false), NumberIn(Field(node->properties, "m_fdurationmultiplier"), 1)};
        }

        // The second child of a stance transitioner that goes from one of its two stances to the other on each play
        // (TgAnimNodeStanceTransitionerSynchronized's StanceTransitionControl 0->1 and 1->0), -1 for any other node.
        int AlternateChild(int index) {
            const auto* node = index >= 0 ? file_.At(index) : nullptr;
            if (!node || node->className != "tganimnodestancetransitionersynchronized") return -1;
            const auto children = ChildrenOf(file_, node);
            if (children.size() != 2 || children[0].index < 0 || children[1].index < 0) return -1;
            bool there = false, back = false;
            file_.ForEachStruct(Field(node->properties, "stancetransitioncontrol"), [&](const Members& each) {
                const int from = IntegerIn(Field(each, "fromchild"), 0), to = IntegerIn(Field(each, "tochild"), 0);
                there = there || (from == 0 && to == 1);
                back = back || (from == 1 && to == 0);
            });
            return there && back ? children[1].index : -1;
        }

        // The seconds without a play after which a stance transitioner is back at its first stance (StanceResetTime, 3 by
        // default), 0 for one that never goes back. Changing stance changes every synchronized transitioner of the tree with it,
        // so one that never resets itself goes back with one that does, as Makoa's anchor swings with his ultimate's idle.
        float AlternateReset(int index) {
            const auto resetOf = [this](int node) {
                const auto& properties = file_.At(node)->properties;
                return FlagIn(Field(properties, "canresetstanceontick"), false) ? NumberIn(Field(properties, "stanceresettime"), 3) : 0.0f;
            };
            if (const float own = resetOf(index); own > 0) return own;
            const int tree = file_.Package().exports[static_cast<std::size_t>(index)].outerIndex - 1;
            for (const int other : file_.Inside(tree, "tganimnodestancetransitionersynchronized"))
                if (const float reset = resetOf(other); reset > 0) return reset;
            return 0;
        }

        struct AmmoRange {
            int least = 0, most = 0;
            int child = 0;
        };

        // By how many rounds are left an ammo node picks each child. Its own defaults are two or more for the first and one for
        // the second. Ranges overlap (Ash's second to last round is also one of "two or more"), and as the node lets the
        // last one that holds win, they come last first.
        std::vector<AmmoRange> AmmoRanges(const PackageFile::Object& node) const {
            const auto* listed = Field(node.properties, "m_childammoparams");
            if (!listed) return {{1, 1, 1}, {2, 10000, 0}};
            std::vector<AmmoRange> ranges;
            file_.ForEachStruct(listed, [&](const Members& range) { ranges.push_back({IntegerIn(Field(range, "minammo"), 0), IntegerIn(Field(range, "maxammo"), 0), IntegerIn(Field(range, "childnum"), 0)}); });
            std::reverse(ranges.begin(), ranges.end());
            return ranges;
        }

        // How a node gives its children out in turn, one for each play.
        struct InTurn {
            std::size_t first = 0; // The child a row's first play shows.
            float resetAfter = 0;  // As ShotsOf's, and the next.
            bool resetsOnceOut = false;
        };

        std::optional<InTurn> InTurnOf(int index, const PackageFile::Object& node) {
            // A stance over sooner than any weapon fires again never lasts to the next shot, as Imani's frost in third person.
            constexpr float SoonestShot = 0.2f;
            const std::string& type = node.className;
            // A random pick takes any child but its last one, and which can't be known.
            if (type == "tganimnoderandom") return InTurn{};
            if (type.ends_with("sequencechain")) {
                // m_bAdvanceOnReplay without m_bAdvanceOnAnimEnd. It steps on before it plays, so a pawn's first shot shows the
                // second child, but one that resets starts at its first each time it comes back.
                if (!FlagIn(Field(node.properties, "m_badvanceonreplay"), true) || FlagIn(Field(node.properties, "m_badvanceonanimend"), true)) return std::nullopt;
                const bool resets = FlagIn(Field(node.properties, "m_bresetonrelevant"), false);
                return InTurn{resets ? 0u : 1u, 0, resets};
            }

            const bool dualFire = type == "tganimnodestancedualfire";
            if (!dualFire && AlternateChild(index) < 0) return std::nullopt;
            const float reset = NumberIn(Field(node.properties, "stanceresettime"), dualFire ? 0.0f : 3.0f);
            if (reset > 0 && reset < SoonestShot) return std::nullopt;
            const bool switchesAtOnce = !dualFire && FlagIn(Field(node.properties, "canresetstanceontick"), false);
            return InTurn{switchesAtOnce ? 1u : 0u, reset};
        }

        // The single shots under a node, each with the turn, the fire mode and the rounds left that the nodes over it ask for.
        // A held channel, a chain that runs through and the clips of a charge are none, though the slot plays nothing else: false
        // only for a branch that leaves the slot to another, as one that stands does.
        bool CollectShots(int index, const ChampionMoves::ShotWhen& when, int depth, ChampionMoves::ShotNames& shots) {
            const auto* node = file_.At(index);
            if (!node || depth > Deepest) return false;
            if (const std::string clip = ClipOf(node).first; !clip.empty()) {
                if (clip == standing_) return false;
                const float rate = NumberIn(Field(node->properties, "rate"), 1);
                shots.clips.push_back({ShotClip(index), when, rate > 0 ? rate : 1});
                return true;
            }

            const std::string& type = node->className;
            if (type == "tganimnodechannelfire" || type == "tganimblendbypercent") return true;
            bool found = false;
            auto children = ChildrenOf(file_, node);
            const auto collect = [&](int child, const ChampionMoves::ShotWhen& childWhen) { found = CollectShots(child, childWhen, depth + 1, shots) || found; };
            const auto childAt = [&children](int at) { return at >= 0 && at < static_cast<int>(children.size()) ? children[static_cast<std::size_t>(at)].index : -1; };
            const auto childNamed = [&children](std::string_view name) {
                const auto child = std::find_if(children.begin(), children.end(), [name](const TreeChild& each) { return each.name == name; });
                return child == children.end() ? -1 : child->index;
            };
            if (const auto turns = InTurnOf(index, *node)) {
                if (when.every == 1) {
                    shots.resetAfter = turns->resetAfter;
                    shots.resetsOnceOut = turns->resetsOnceOut;
                    shots.chained = type.ends_with("sequencechain");
                }
                std::erase_if(children, [](const TreeChild& child) { return child.index < 0; });
                for (std::size_t nth = 0; nth < children.size(); ++nth) {
                    auto each = when;
                    each.turn += when.every * static_cast<int>(nth);
                    each.every *= static_cast<int>(children.size());
                    collect(children[(turns->first + nth) % children.size()].index, each);
                }
            } else if (type == "tganimblendbyammo") {
                for (const auto& [least, most, child] : AmmoRanges(*node)) {
                    auto each = when;
                    each.leastAmmo = least;
                    each.mostAmmo = most;
                    collect(childAt(child), each);
                }
                collect(childAt(IntegerIn(Field(node->properties, "m_ndefaultchild"), 0)), when);
            } else if (type == "tganimblendbyrecoiltime") {
                constexpr float ClassBlend = 0.2f;
                const std::size_t first = shots.clips.size();
                collect(childAt(0), when);
                ChampionMoves::ShotNames held;
                const float seconds = NumberIn(Field(node->properties, "m_fmaxrecoiltime"), 0);
                if (seconds > 0) CollectShots(childAt(1), when, depth + 1, held);
                if (held.clips.empty()) return found;
                const bool eased = file_.NameIn(Field(node->properties, "blendtype")) == "abt_easeinoutexponent2";
                for (std::size_t each = first; each < shots.clips.size(); ++each)
                    shots.clips[each].held = {held.clips.front().clip, seconds, NumberIn(Field(node->properties, "m_fblendtime"), ClassBlend), eased};
            } else if (type.find("firemode") != std::string::npos) {
                for (std::size_t mode = 0; mode < children.size(); ++mode) {
                    auto each = when;
                    each.mode = static_cast<int>(mode);
                    collect(children[mode].index, each);
                }
            } else if (type == "tganimnodetogglewithtransition") {
                collect(childNamed(toggled_ ? "active" : "inactive"), when);
            } else if (toggled_ && type == "tganimnodeblendbyabilitysimple" && AbilityAtPoint(file_.NameIn(Field(node->properties, "m_eqppoint"))) == 0) {
                collect(childNamed("firing"), when);
            } else if (type == "tganimnodestancefireintercept") {
                // One of Lex's arms, which shoots on its own gun's turn alone.
                if (when.every != 2 || when.turn == IntegerIn(Field(node->properties, "m_nstancetoallow"), 0)) collect(childAt(0), when);
            } else if (type.ends_with("sequencechain")) {
                return true;
            } else {
                for (const int child : Branches(node)) {
                    if (type == "tganimblendperbone" && OnlyStands(Slot(child, depth + 1))) continue;
                    collect(child, when);
                    if (found) break;
                }
            }
            return found;
        }

        static bool FitsReload(const PackageFile::Object* node) {
            return node && FlagIn(Field(node->properties, "m_bscalebyreload"), false);
        }

        void CollectReload(int index, ChampionMoves::ReloadWhen when, int depth, ChampionMoves::ReloadNames& reload) {
            const auto* node = file_.At(index);
            if (!node || depth > Deepest) return;
            const auto collect = [&](int child, const ChampionMoves::ReloadWhen& childWhen) {
                if (child >= 0) CollectReload(child, childWhen, depth + 1, reload);
            };

            // A child under a node that asks what a node above it already settled is that node's pick or never plays.
            const auto collectWhere = [&](int child, int ChampionMoves::ReloadWhen::* asked, int value) {
                if (when.*asked >= 0 && when.*asked != value) return;
                auto narrowed = when;
                narrowed.*asked = value;
                collect(child, narrowed);
            };

            const std::string& type = node->className;
            if (type == "tganimnodeblendanimsbydirection") {
                const DirectionClips clips = DirectionClipsOf(file_, *node);
                for (int direction = 0; direction < ChampionMoves::RunDirections; ++direction) {
                    if (clips.run[direction].empty()) continue;
                    auto running = when;
                    running.direction = direction;
                    if (!clips.standing.empty()) running.moving = 1;
                    reload.clips.push_back({clips.run[direction], running});
                }
                if (!clips.standing.empty()) {
                    auto standing = when;
                    standing.moving = 0;
                    reload.clips.push_back({clips.standing, standing});
                }
                return;
            }
            if (auto clip = ClipOf(node); !clip.first.empty()) {
                when.rate = NumberIn(Field(node->properties, "rate"), 1);
                reload.clips.push_back({std::move(clip.first), when});
                return;
            }
            const auto children = ChildrenOf(file_, node);
            const auto childAt = [&children](std::size_t at) { return at < children.size() ? children[at].index : -1; };
            if (type == "tganimnodefittoduration") {
                if (FitsReload(node) && !reload.fit.fits) reload.fit = FitOf(node);
                collect(childAt(0), when);
            } else if (type == "tganimnodetogglewithtransition") {
                // A toggle with nothing to switch to plays the one child either way.
                if (childAt(0) < 0 || childAt(1) < 0) {
                    collect(childAt(0) >= 0 ? childAt(0) : childAt(1), when);
                } else {
                    for (int on = 0; on < 2; ++on)
                        collectWhere(childAt(static_cast<std::size_t>(on)), &ChampionMoves::ReloadWhen::toggled, on);
                }
            } else if (type == "tganimblendbyprogressivereload") {
                for (int part = 0; part < 3; ++part)
                    collectWhere(childAt(static_cast<std::size_t>(part)), &ChampionMoves::ReloadWhen::part, part);
            } else if (type == "tganimblendbyammo") {
                for (const auto& [least, most, child] : AmmoRanges(*node)) {
                    auto each = when;
                    each.leastAmmo = least;
                    each.mostAmmo = most;
                    collect(childAt(static_cast<std::size_t>(child)), each);
                }
                collect(childAt(static_cast<std::size_t>(IntegerIn(Field(node->properties, "m_ndefaultchild"), 0))), when);
            } else if (const int ability = type == "tganimnodeblendbyabilitysimple" && when.usedAbility < 0 ? AbilityAtPoint(file_.NameIn(Field(node->properties, "m_eqppoint"))) : -1; ability >= 0) {
                when.usedAbility = ability;
                for (const auto& child : children)
                    if (child.name == "inactive" || child.name == "firing") collectWhere(child.index, &ChampionMoves::ReloadWhen::used, child.name == "firing" ? 1 : 0);
            } else if (type.find("blendbyspeed") != std::string::npos) {
                for (int moving = 0; moving < 2; ++moving)
                    collectWhere(childAt(static_cast<std::size_t>(moving)), &ChampionMoves::ReloadWhen::moving, moving);
            } else if (type.find("firemode") != std::string::npos) {
                for (std::size_t mode = 0; mode < children.size(); ++mode)
                    collectWhere(children[mode].index, &ChampionMoves::ReloadWhen::mode, static_cast<int>(mode));
            } else if (type == "tganimblendperbone") {
                // One side is the reload and the other the body it plays over, which is the side with a fall node.
                for (const auto& child : children)
                    if (child.index >= 0 && FindNode(child.index, "tganimblendbyfall") < 0) collect(child.index, when);
            } else {
                const std::size_t before = reload.clips.size();
                for (const int child : Branches(node)) {
                    collect(child, when);
                    if (reload.clips.size() > before) break;
                }
            }
        }

        float ChainBlend(int chain) {
            constexpr float ClassBlend = 0.2f;
            return NumberIn(Field(file_.At(chain)->properties, "defaultblendtime"), ClassBlend);
        }

        // A run's lead-in from the chain that plays it, whose first link it is.
        void TakeLeadIn(int chain, ChampionMoves::StanceNames& stance) {
            stance.leadIn = DirectionClipsOf(file_, *file_.At(Children(chain).front().index)).run;
            stance.leadInBlend = ChainBlend(chain);
        }

        // Every clip a chain plays, through the chains in it.
        void CollectChain(int index, int depth, std::vector<std::string>& clips) {
            const auto* node = file_.At(index);
            if (!node || depth > Deepest) return;
            if (!node->className.ends_with("sequencechain")) {
                clips.push_back(FirstClip(index).first);
                return;
            }
            for (const auto& link : ChildrenOf(file_, node))
                CollectChain(link.index, depth + 1, clips);
        }

        // A stance whose speed node stands in a chain loops its last clip and plays the ones before it once. Azaan's plays a
        // lead-in before his runs too, picked by what showed until then (TgAnimBlendByNodeName), so only once he is down.
        void TakeSettling(int index, ChampionMoves::StanceNames& stance) {
            const int speeds = FindNodeLike(index, "blendbyspeed");
            const auto parts = speeds >= 0 ? Children(speeds) : std::vector<TreeChild>{};
            std::vector<std::string> clips;
            if (!parts.empty()) CollectChain(parts.front().index, 0, clips);
            if (clips.size() < 2) return;
            stance.idle = clips.back();
            clips.pop_back();
            stance.settling = std::move(clips);
            stance.settlingBlend = ChainBlend(parts.front().index);

            for (const int chain : NodesLike(index, "sequencechain")) {
                const auto links = Children(chain);
                const auto* first = links.empty() ? nullptr : file_.At(links.front().index);
                if (!first || first->className != "tganimnodeblendanimsbydirection") continue;
                TakeLeadIn(chain, stance);
                stance.leadInRested = true;
                return;
            }
        }

        // Trees share nodes between branches many times over, so a walk visits each once.
        std::string FindLooping(int index, int depth, std::set<int>& seen) {
            if (index < 0 || depth > Deepest || !seen.insert(index).second) return {};
            const auto* node = file_.At(index);
            if (auto clip = ClipOf(node); !clip.first.empty()) return clip.second ? clip.first : std::string();
            for (const int child : Branches(node))
                if (auto found = FindLooping(child, depth + 1, seen); !found.empty()) return found;
            return {};
        }

        int FindNode(int index, std::string_view className, int depth, std::set<int>& seen) {
            if (index < 0 || depth > Deepest || !seen.insert(index).second) return -1;
            const auto* node = file_.At(index);
            if (!node) return -1;
            if (node->className == className) return index;
            for (const int child : Branches(node))
                if (const int found = FindNode(child, className, depth + 1, seen); found >= 0) return found;
            return -1;
        }

        // -1 for none.
        struct RunNodes {
            int run = -1;   // The direction node a stance runs on.
            int chain = -1; // The chain that plays another direction node, the run's lead-in, before it.
        };

        // The first run down the usual branches.
        RunNodes FindRun(int index, int depth, std::set<int>& seen) {
            if (index < 0 || depth > Deepest || !seen.insert(index).second) return {};
            const auto* node = file_.At(index);
            if (!node) return {};
            if (node->className == "tganimnodeblendanimsbydirection") return {index};
            if (node->className.ends_with("sequencechain")) {
                const auto links = ChildrenOf(file_, node);
                const auto* first = links.size() > 1 ? file_.At(links.front().index) : nullptr;
                if (first && first->className == "tganimnodeblendanimsbydirection")
                    if (const RunNodes last = FindRun(links.back().index, depth + 1, seen); last.run >= 0) return {last.run, index};
            }
            auto branches = Branches(node);
            // A speed node's first child is for standing and comes last: Imani's holds her toggled stance, with a run of its own.
            if (!toggled_ && !branches.empty() && node->className.find("blendbyspeed") != std::string::npos) {
                const int standing = ChildrenOf(file_, node).front().index;
                std::stable_partition(branches.begin(), branches.end(), [standing](int child) { return child != standing; });
            }
            for (const int child : branches)
                if (const RunNodes found = FindRun(child, depth + 1, seen); found.run >= 0) return found;
            return {};
        }

        int FindNodeLike(int index, std::string_view classWord, int depth, std::set<int>& seen) {
            if (index < 0 || depth > Deepest || !seen.insert(index).second) return -1;
            const auto* node = file_.At(index);
            if (!node) return -1;
            if (node->className.find(classWord) != std::string::npos) return index;
            for (const int child : Branches(node))
                if (const int found = FindNodeLike(child, classWord, depth + 1, seen); found >= 0) return found;
            return -1;
        }

        ChampionMoves::SlotNames ReadSlot(int index, int depth) {
            ChampionMoves::SlotNames slot;
            const auto* node = file_.At(index);
            if (auto clip = ClipOf(node); !clip.first.empty()) {
                slot.start = std::move(clip.first);
                slot.startLoops = clip.second;
                if (node->className == "tganimnodeblendanimsbydirection") {
                    DirectionClips directed = DirectionClipsOf(file_, *node);
                    slot.startToward = std::move(directed.run);
                    slot.startStanding = std::move(directed.standing);
                    slot.startTurnRate = TurnRateOf(*node);
                }
                return slot;
            }
            if (const int other = AlternateChild(index); other >= 0) {
                slot = Slot(ChildrenOf(file_, node).front().index, depth + 1);
                const ChampionMoves::SlotNames alternate = Slot(other, depth + 1);
                slot.startAlternate = alternate.start;
                slot.holdAlternate = alternate.hold;
                slot.endAlternate = alternate.end;
                slot.alternateReset = AlternateReset(index);
                return slot;
            }
            const auto children = ChildrenOf(file_, node);
            // The first of these names among the children. Androxus's TgAnimNodeBlendByAbilityReversal: buildup while it
            // absorbs, then hit or miss. Talus's ultimate builds, then hits.
            const auto named = [&children](std::initializer_list<std::string_view> names) {
                for (const auto name : names)
                    for (const auto& child : children)
                        if (child.index >= 0 && child.name == name) return child.index;
                return -1;
            };
            const auto clipOf = [&](std::string_view name) {
                const int child = named({name});
                return child >= 0 ? FirstClip(child).first : std::string();
            };
            const auto loopOf = [&](std::string_view name) {
                const int child = named({name});
                return child >= 0 ? LoopingClip(child) : std::string();
            };
            const auto takeFall = [&](const std::string& rise) {
                slot.takeOff = clipOf("up");
                slot.jumpUp = rise;
                slot.jumpDown = clipOf("down");
                slot.land = clipOf("land");
                slot.fallBlends = FallBlendsOf(file_, *node);
                slot.risesOnEntry = !FlagIn(Field(node->properties, "m_bforcedownonrelevantwhilefalling"), true);
            };

            // Each of Drogoz's slots sits under a flight node (TgAnimNodeBlendByDrogozFlying) whose flying side plays only
            // while his booster holds him up, which the replay doesn't know: the side on the ground.
            if (node && node->className == "tganimnodeblendbydrogozflying")
                if (const int ground = named({"notflying"}); ground >= 0) return Slot(ground, depth + 1);
            if (node && node->className == "tganimnodeblendbyabilityvanguardgrab") {
                slot.start = clipOf("start charge");
                slot.hold = loopOf("charge loop");
                slot.holdLoops = true;
                slot.end = clipOf("throw");
                slot.caught = clipOf("charge hit");
                slot.caughtHold = loopOf("hold loop");
                slot.missed = clipOf("charge missed");
                return slot;
            }
            if (node && node->className == "tganimnodeblendbyabilitydrag") {
                slot.start = clipOf("throw");
                slot.caught = clipOf("hit");
                slot.caughtHold = loopOf("prepullloop");
                slot.pull = clipOf("pull");
                slot.hold = loopOf("pullloop");
                slot.holdLoops = true;
                slot.end = clipOf("endpull");
                slot.missed = clipOf("missthrow");
                slot.missedEnd = clipOf("missthrowend");
                slot.invalid = loopOf("missinvalid");
                slot.invalidEnd = clipOf("missinvalidend");
                slot.drags = true;
                return slot;
            }
            // Terminus's Shatterfall takes off, then rises, falls and lands as its fall node plays them.
            if (node && node->className == "tganimblendbyfalltransition") {
                slot.start = clipOf("up");
                slot.hold = loopOf("uploop");
                slot.holdLoops = true;
                slot.jumpApex = clipOf("pre-down");
                slot.apexVelocity = NumberIn(Field(node->properties, "m_fpredownvelocity"), 0);
                takeFall(slot.hold);
                return slot;
            }

            // Khan's ultimate (VanguardUltAnimUpdate: start, miss, pull, hold, throw) sets its own children by state.
            if (node && node->className == "tganimnodeblendbyabilityvanguardult") {
                slot.start = clipOf("start ability");
                slot.states = {{slot.start, {}}, {clipOf("miss"), {}}, {clipOf("start pull"), loopOf("pull loop")}, {clipOf("start grab"), loopOf("hold")}, {clipOf("throw"), {}}};
                slot.stateOnHit = 2;
                return slot;
            }
            // Drogoz's Dragon Slam (TgDeviceForm_DragonSlam): ready from the ground, or the air where it starts there, flying
            // from the device's shot and the punch from its hit. The end of the flight has no clip.
            if (node && node->className == "tganimnodeblendbyabilitydragonslam") {
                slot.start = clipOf("readyflightfromground");
                slot.states = {{slot.start, {}}, {clipOf("readyflightfromair"), {}}, {{}, loopOf("flying")}, {clipOf("punch"), {}}};
                slot.stateInAir = 1;
                slot.stateOnFire = 2;
                slot.stateOnHit = 3;
                slot.stateFlash = 0;
                return slot;
            }
            // Nyx's Rift Slash (TgDeviceForm_NyxClaw) charges from the device's start, its build-up holding nothing, and
            // strikes on its shot.
            if (node && node->className == "tganimnodechannelfire_nyxclaw") {
                slot.start = clipOf("charge up");
                slot.hold = loopOf("charge up");
                slot.holdLoops = true;
                slot.states = {{}, {slot.start, slot.hold}, {clipOf("fire"), {}}};
                slot.stateOnFire = 2;
                slot.stateFlash = 0;
                return slot;
            }
            // Vora's ultimate (TgAnimNodeChannelFire_CorrupterUlt) builds up and waits underground until the device's shot
            // brings her out. The shot's success and its socket pick execute, damage or no target. The recording carries
            // neither, but without a target there is no shot, and one that executes keeps the device in use for longer.
            if (node && node->className == "tganimnodechannelfire_corrupterult") {
                slot.start = clipOf("build up");
                slot.hold = loopOf("underground");
                slot.holdLoops = true;
                slot.states = {{}, {}, {clipOf("execute"), {}}, {clipOf("noexecute"), {}}};
                slot.stateOnFire = 3;
                slot.stateOnLongFire = 2;
                slot.stateFlash = 0;
                return slot;
            }
            // Yagorath's (YagorathUltAnimState: start, pull, eat, pull cancelled), whose later states are all flashed.
            if (node && node->className == "tganimnodeblendbyabilityyagorathult") {
                slot.start = clipOf("start ability");
                slot.states = {{slot.start, {}}, {clipOf("start pull"), loopOf("start pull")}, {clipOf("eat"), {}}, {clipOf("pull cancelled"), {}}};
                return slot;
            }
            // A node that picks by whether an ability's device is in use (TgAnimNodeBlendByAbilitySimple): Strix's flashbang and
            // reload from his pistol while his Q has it out. Read with the toggles on, its alternate fire is in use.
            if (const int ability = node && node->className == "tganimnodeblendbyabilitysimple" ? AbilityAtPoint(file_.NameIn(Field(node->properties, "m_eqppoint"))) : -1; ability >= 0) {
                const int unused = named({"inactive"}), used = named({"firing"});
                if (toggled_ && ability == 0 && used >= 0) return Slot(used, depth + 1);
                if (unused >= 0 && used >= 0) {
                    slot = Slot(unused, depth + 1);
                    const ChampionMoves::SlotNames other = Slot(used, depth + 1);
                    slot.startWhileUsed = other.startLoops ? std::string() : other.start;
                    slot.holdWhileUsed = other.startLoops ? other.start : other.hold;
                    slot.endWhileUsed = other.end;
                    slot.usedAbility = ability;
                    return slot;
                }
            }
            const std::uint8_t stateFlash = node ? StateFlashOf(node->className) : 0;
            const bool byState = stateFlash != 0;
            if (byState) {
                slot.stateFlash = stateFlash;
                for (const auto& child : children) {
                    const auto [clip, loops] = FirstClip(child.index);
                    slot.states.push_back(loops ? ChampionMoves::SlotNames::StateNames{{}, clip} : ChampionMoves::SlotNames::StateNames{clip, {}});
                }
            }
            const int start = named({"start", "retrievegrenade", "intro", "intro_16", "buildup", "build up", "start charge", "start pull", "build", "build/dash", "fly up", "readyflightfromground", "throw"});
            if (start >= 0) slot.start = FirstClip(start).first;
            const int hold = named({"hold loop", "hold", "loop", "cookloop", "charge loop", "pull loop", "pullloop", "throwloop", "hover", "flying", "charge up", "charge", "underground", "travel", "hit chain"});
            if (hold >= 0) slot.hold = LoopingClip(hold);
            slot.spun = SpinParts(hold);
            if (const auto* split = hold >= 0 ? file_.At(hold) : nullptr; split && split->className == "tganimblendperbone") {
                const auto sides = ChildrenOf(file_, split);
                const auto source = std::find_if(sides.begin(), sides.end(), [](const TreeChild& side) { return side.name == "source" && side.index >= 0; });
                if (ChampionMoves::StanceNames legs = source != sides.end() ? Stance(source->index) : ChampionMoves::StanceNames{}; !legs.run[0].empty() && legs.idle != standing_) {
                    slot.legs = std::move(legs);
                    slot.overJoint = OnlyBranchOf(split);
                }
            }
            const int end = named({"end", "endpull", "outro", "outro_17", "hit outro", "final hit outro", "hitpostfire", "whirl", "execute", "punch", "slam", "fire", "throw", "miss", "put away"});
            if (end >= 0 && end != start && !byState) slot.end = FirstClip(end).first;
            slot.endsOnGeneric1 = node && node->className == "tganimnodeblendbyabilityfraggrenade";
            slot.aims = node && node->className == "tganimnodetargeting";
            if (slot.aims) slot.letGo = clipOf("interrupt");
            if (const int other = AlternateChild(start); other >= 0) {
                slot.startAlternate = FirstClip(other).first;
                slot.alternateReset = AlternateReset(start);
            }
            if (const int other = AlternateChild(hold); other >= 0) slot.holdAlternate = LoopingClip(other);
            if (const int other = end != start ? AlternateChild(end) : -1; other >= 0) slot.endAlternate = FirstClip(other).first;
            if (slot.hold.empty() && (!slot.start.empty() || !slot.end.empty()))
                if (const int hold = named({"idle_0"}); hold >= 0) slot.hold = LoopingClip(hold);
            if (node && node->className.find("paladinscharacter") != std::string::npos)
                if (const int fire = named({"fire inhand_1"}); fire >= 0) slot.fire = FirstClip(fire).first;
            if (!slot.start.empty() || !slot.hold.empty()) {
                slot.holdLoops = true;
                slot.channel = node && node->className == "tganimnodechannelfire";
                return slot;
            }
            if (node && node->className == "tganimnodeblendbysimplestance" && children.size() >= 2 && children[0].index >= 0 && children[1].index >= 0) {
                slot = Slot(children[0].index, depth + 1);
                slot.secondStance = FirstClip(children[1].index).first;
                slot.secondStanceHold = Slot(children[1].index, depth + 1).hold;
                return slot;
            }
            if (const int standing = node && node->className == "tganimblendbyfall" ? named({"none"}) : -1; standing >= 0) {
                slot = Slot(standing, depth + 1);
                if (const std::string up = clipOf("uploop"); !up.empty() && up != FirstClip(standing).first) takeFall(up);
                if (!slot.start.empty() || !slot.hold.empty()) return slot;
            }
            // One with nothing on the ground plays only in the air, as Ash's leap: it takes off, then rises, falls and lands
            // as the player does, as Terminus's Shatterfall. A rise only follows a take-off's clip: without one, as in the
            // slam of Tiberius's ultimate, they fall from the first.
            if (node && node->className == "tganimblendbyfall" && named({"none"}) < 0) {
                const std::string rise = named({"up"}) >= 0 ? loopOf("uploop") : std::string();
                if (const std::string held = rise.empty() ? loopOf("down") : rise; !held.empty()) {
                    slot.start = clipOf("up");
                    slot.hold = held;
                    slot.holdLoops = true;
                    slot.airOnly = true;
                    takeFall(rise);
                    return slot;
                }
            }
            const auto branches = Branches(node);
            if (node && node->className.ends_with("sequencechain") && branches.size() >= 2) {
                slot.start = FirstClip(branches[0]).first;
                // Tiberius's ultimate opens over his upper body alone.
                if (slot.start == standing_) slot.start = Slot(branches[0], depth + 1).start;
                if (ChampionMoves::SlotNames leap = Slot(branches[1], depth + 1); leap.airOnly) {
                    leap.start = slot.start;
                    return leap;
                }
                std::tie(slot.hold, slot.holdLoops) = FirstClip(branches[1]);
                return slot;
            }
            // A blend over part of the body holds the body's own standing, running and jumps on one side and what the slot
            // plays on the other, whichever side that is: Seven's ultimate and Moji's barrier are the target, which takes
            // the joints from the blend's branch down.
            const bool overPart = node && node->className == "tganimblendperbone";
            ChampionMoves::SlotNames body;
            for (const int child : branches) {
                slot = Slot(child, depth + 1);
                if (slot.start.empty() && slot.hold.empty()) continue;
                // Such a node over a shot's clip is given the refire time.
                if (!slot.fit.fits && !FitsReload(node)) slot.fit = FitOf(node);
                if (!overPart || !OnlyStands(slot)) {
                    if (!body.start.empty() && slot.overJoint.empty()) slot.overJoint = OnlyBranchOf(node);
                    if (auto parts = SpinParts(index); !parts.empty()) {
                        // One that comes to a loop holds it as a channel does (Raum's hands).
                        if (parts.back().loops) {
                            slot.start.clear();
                            slot.hold = parts.back().clip;
                            slot.holdLoops = slot.channel = true;
                        }
                        slot.spun = std::move(parts);
                    }
                    return slot;
                }
                if (body.start.empty()) body = slot;
            }
            return body;
        }

        // The joint a blend over part of the body branches at, empty for one that branches at several.
        std::string OnlyBranchOf(const PackageFile::Object* node) const {
            const auto branches = file_.NamesIn(Field(node->properties, "branchstartbonename"));
            return branches.size() == 1 ? branches.front() : std::string();
        }

        // A link of a chain of shots that leans into the way the player runs plays its standing clip, as a fire mode's does.
        std::string ShotClip(int index) {
            const auto* node = file_.At(index);
            if (node && node->className == "tganimnodeblendanimsbydirection")
                if (std::string standing = DirectionClipsOf(file_, *node).standing; !standing.empty()) return standing;
            return FirstClip(index).first;
        }

        bool OnlyStands(const ChampionMoves::SlotNames& slot) const {
            return !standing_.empty() && slot.start == standing_ && slot.hold.empty() && slot.end.empty() && slot.fire.empty();
        }

        static constexpr int Deepest = 10;
        std::pair<std::string, bool> ClipOf(const PackageFile::Object* node) const {
            if (!node) return {};
            std::string clip = file_.NameIn(Field(node->properties, "animseqname"));
            if (clip.empty() || clip == "none") return {};
            const auto* loops = Field(node->properties, "blooping");
            return {std::move(clip), loops && loops->flag};
        }

        // Children in the order worth following: standing still and the usual input first, never a turn's transition.
        std::vector<int> Branches(const PackageFile::Object* node) const {
            constexpr std::string_view Preferred[] = {"none", "input", "source", "activestance", "active", "inactive", "child1", "idle_0", "default", "idle"};
            auto children = ChildrenOf(file_, node);
            std::erase_if(children, [](const TreeChild& child) { return child.index < 0 || child.name == "turntransition"; });
            std::vector<int> order;
            for (const auto name : Preferred)
                for (const auto& child : children)
                    if (child.name == name && (toggled_ || name != "active")) order.push_back(child.index);
            for (const auto& child : children)
                if (std::find(order.begin(), order.end(), child.index) == order.end()) order.push_back(child.index);
            return order;
        }

        PackageFile& file_;
        bool toggled_ = false;
        std::string standing_;
        std::map<int, std::pair<std::string, bool>> firstClips_;
        std::map<int, ChampionMoves::SlotNames> slots_;
    };

    // Every node that picks a clip by which device fires, the fullest first. A tree has two to five, and a
    // slot left empty in one can be filled in another: Evie's soar is only under her jumps. Of nodes as full, the one the
    // usual branches come to first: Rei's arms, before the node that plays her spirit's own clips over its bones.
    std::vector<int> SlotNodes(PackageFile& file, const Found& tree, TreeReader& reader) {
        std::vector<int> order = reader.NodesLike(tree.index, "paladinscharacter");
        for (const int index : file.Inside(tree.index, "paladinscharacter"))
            if (std::find(order.begin(), order.end(), index) == order.end()) order.push_back(index);
        std::vector<std::pair<int, int>> filled;
        for (const int index : order) {
            const auto children = reader.Children(index);
            filled.emplace_back(static_cast<int>(std::count_if(children.begin(), children.end(), [](const TreeChild& child) { return child.index >= 0; })), index);
        }

        std::stable_sort(filled.begin(), filled.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        std::vector<int> nodes;
        for (const auto& [count, index] : filled)
            nodes.push_back(index);
        return nodes;
    }

    // ETG_POSTURE by number, as the posture node's profiles name them after "tg_posture_".
    constexpr std::array<std::string_view, 23> PostureWords = {"default", "rest", "fussy", "intro", "enraged", "patrol", "genericfire1", "genericfire2", "genericfire3", "dead", "searching", "falling", "mount", "stasis", "knockback", "mesmerize", "disarmed", "scared", "stunned", "pulled", "fearlift", "shootwhilepull", "none"};
    int PostureNumber(std::string_view name) {
        constexpr std::string_view Prefix = "tg_posture_";
        if (name.starts_with(Prefix)) name.remove_prefix(Prefix.size());
        const auto found = std::find(PostureWords.begin(), PostureWords.end(), name);
        return found == PostureWords.end() ? -1 : static_cast<int>(found - PostureWords.begin());
    }

    // TgAnimBlendByPosture's DefaultBlendTime.
    constexpr float PostureBlendTime = 0.2f;

    // The branches of the tree's posture node (TgAnimBlendByPosture) that play something of their own. Its profiles
    // name the posture of each child after the first, which is the transition's. A first-person tree keeps its
    // ultimate's in a node of its own after the stuns' (Makoa's anchor), so every node is read there.
    std::vector<ChampionMoves::PostureNames> ReadPostures(PackageFile& file, const Found& tree, TreeReader& reader, bool everyNode) {
        constexpr int Default = 0, Mount = 12;
        std::vector<ChampionMoves::PostureNames> postures;
        for (const int index : file.Inside(tree.index, "tganimblendbyposture")) {
            const auto* node = file.At(index);
            if (!node || node->className != "tganimblendbyposture") continue;
            const auto children = ChildrenOf(file, node);
            std::vector<int> order;
            std::map<std::pair<int, int>, std::string> transitions; // By the postures from and to.
            file.ForEachStruct(Field(node->properties, "m_postureprofiles"), [&](const Members& profile) {
                const int posture = PostureNumber(file.NameIn(Field(profile, "m_posture")));
                order.push_back(posture);
                file.ForEachStruct(Field(profile, "m_transitionanimsets"), [&](const Members& transition) { transitions[{posture, PostureNumber(file.NameIn(Field(transition, "m_transitiontoposture")))}] = file.NameIn(Field(transition, "m_transitionanimname")); });
            });
            const BlendTimes blends(file, *node, PostureBlendTime);
            const auto childOf = [&](std::size_t profile) { return profile + 1 < children.size() ? children[profile + 1].index : -1; };
            // The default posture's place among the children, one past the last for a node that names none.
            const auto defaultAt = static_cast<std::size_t>(std::find(order.begin(), order.end(), Default) - order.begin());
            const int defaultChild = childOf(defaultAt);
            const auto blendBetween = [&](std::size_t from, std::size_t to) { return blends.Between(static_cast<int>(from) + 1, static_cast<int>(to) + 1); };
            for (std::size_t profile = 0; profile < order.size(); ++profile) {
                const int posture = order[profile], child = childOf(profile);
                if (posture < 0 || posture == Default || posture == Mount || child < 0 || child == defaultChild) continue;
                if (std::any_of(postures.begin(), postures.end(), [posture](const auto& known) { return known.posture == posture; })) continue;
                ChampionMoves::PostureNames names{posture};
                names.idle = reader.FirstClip(child).first;
                names.blend = blendBetween(defaultAt, profile);
                names.blendToDefault = blendBetween(profile, defaultAt);
                std::tie(names.idleAlternate, names.alternateReset) = reader.SecondStance(child);
                // A child that holds the legs in one clip under the usual tree's upper body (TgAnimBlendPerBone over a plain
                // clip, as the fall of someone lifted who can still shoot) runs on nothing: the runs below it are that tree's.
                const auto parts = reader.Children(child);
                const auto* holder = file.At(child);
                const auto* legs = holder && holder->className == "tganimblendperbone" && !parts.empty() && parts.front().index >= 0 ? file.At(parts.front().index) : nullptr;
                const bool legsHeld = !everyNode && legs && legs->className.find("sequence") != std::string::npos;
                if (const int runs = legsHeld ? -1 : reader.FindNode(child, "tganimnodeblendanimsbydirection"); runs >= 0) {
                    names.run = DirectionClipsOf(file, *file.At(runs)).run;
                } else if (const int speed = legsHeld ? -1 : reader.FindNode(child, "tganimblendbyspeed"); speed >= 0) {
                    // A first-person posture moves on one clip of its own, as Makoa's "ultimate_idle_moving".
                    const auto speeds = reader.Children(speed);
                    if (speeds.size() >= 2 && speeds[1].index >= 0) names.moving = reader.FirstClip(speeds[1].index).first;
                }
                if (const auto in = transitions.find({Default, posture}); in != transitions.end()) names.intro = in->second;
                if (const auto out = transitions.find({posture, Default}); out != transitions.end()) names.outro = out->second;
                postures.push_back(std::move(names));
            }
            if (!everyNode) break;
        }
        return postures;
    }

    // Of the first posture node with a child for the posture.
    ChampionMoves::PostureBlend ReadPostureBlend(PackageFile& file, const Found& tree, int posture) {
        constexpr int Default = 0;
        for (const int index : file.Inside(tree.index, "tganimblendbyposture")) {
            const auto* node = file.At(index);
            if (!node || node->className != "tganimblendbyposture") continue;
            // The first child is the transition's; the profiles name the rest in order.
            int defaultChild = -1, postureChild = -1, child = 0;
            file.ForEachStruct(Field(node->properties, "m_postureprofiles"), [&](const Members& profile) {
                const int its = PostureNumber(file.NameIn(Field(profile, "m_posture")));
                ++child;
                if (its == Default && defaultChild < 0) defaultChild = child;
                if (its == posture && postureChild < 0) postureChild = child;
            });
            if (postureChild < 0) continue;
            const BlendTimes blends(file, *node, PostureBlendTime);
            return {blends.Between(defaultChild, postureChild), blends.Between(postureChild, defaultChild)};
        }
        return {};
    }

    // The run additives a first-person tree swaps in while an ability fires, by the equip slot of the node's offhand.
    std::vector<ChampionMoves::AbilityRunNames> ReadAbilityRuns(PackageFile& file, const Found& tree, TreeReader& reader) {
        std::vector<ChampionMoves::AbilityRunNames> runs;
        for (const int index : file.Inside(tree.index, "tganimnodeblendbyabilitysimple")) {
            const auto* node = file.At(index);
            if (!node) continue;
            const unsigned equip = EquipOfPoint(file.NameIn(Field(node->properties, "m_eqppoint")));
            if (equip < 2 || equip > 4) continue;
            for (const auto& child : reader.Children(index)) {
                if (child.name != "firing" || child.index < 0) continue;
                if (const int directions = reader.FindNode(child.index, "tganimnodeblendanimsbydirection"); directions >= 0) runs.push_back({static_cast<std::uint8_t>(equip), DirectionClipsOf(file, *file.At(directions)).run});
            }
        }

        // A device-slot node over the run additive holds an ability's own in that ability's child (Viktor's Hustle).
        using ChampionMoves::TreeSlot;
        for (const int index : file.Inside(tree.index, "paladinscharacter")) {
            const auto children = reader.Children(index);
            for (auto slot = static_cast<std::size_t>(TreeSlot::Alt); slot <= static_cast<std::size_t>(TreeSlot::Ultimate) && slot < children.size(); ++slot) {
                const int directions = children[slot].index >= 0 ? reader.FindNode(children[slot].index, "tganimnodeblendanimsbydirection") : -1;
                if (directions < 0) continue;
                auto run = DirectionClipsOf(file, *file.At(directions)).run;
                const std::uint8_t equip = static_cast<std::uint8_t>(ChampionMoves::AbilityEquipSlotOf[slot - static_cast<std::size_t>(TreeSlot::Alt)]);
                if (!run[0].starts_with("add_") || std::any_of(runs.begin(), runs.end(), [equip](const auto& known) { return known.equip == equip; })) continue;
                runs.push_back({equip, std::move(run), FlagIn(Field(file.At(index)->properties, "bplayactivechild"), true)});
            }
        }
        return runs;
    }

    // A speed node's constraints. AnimNodeBlendBySpeed's own defaults are 0, 180, 350 and 900, which a node that doesn't
    // list its constraints keeps.
    std::vector<float> SpeedConstraints(PackageFile& file, int index) {
        const auto* node = file.At(index);
        std::vector<float> constraints = NumbersIn<float>(node ? Field(node->properties, "constraints") : nullptr);
        if (constraints.empty()) constraints = {0, 180, 350, 900};
        return constraints;
    }

    // A speed node's children with the speed each plays whole at, its place in the constraints, where every child is a
    // plain clip. None otherwise.
    std::vector<std::pair<float, std::string>> ClipsBySpeed(PackageFile& file, TreeReader& reader, int index) {
        const auto constraints = SpeedConstraints(file, index);
        const auto children = reader.Children(index);
        std::vector<std::pair<float, std::string>> clips;
        for (std::size_t child = 0; child < children.size() && child < constraints.size(); ++child) {
            const auto* node = file.At(children[child].index);
            if (!node || node->className.find("sequence") == std::string::npos) return {};
            clips.emplace_back(constraints[child], reader.FirstClip(children[child].index).first);
        }
        if (clips.size() < 2) clips.clear();
        return clips;
    }

    // A child of a speed node. Its first is what the node plays standing.
    struct SpeedChild {
        int node = -1;
        std::size_t child = 0;
    };

    // What such a child and a direction node under it go by. The numbers here are the classes' own, for a node that keeps none.
    ChampionMoves::Gait GaitOf(PackageFile& file, const SpeedChild& speed, const PackageFile::Object& runs) {
        constexpr float ClassBlend = 0.1f, ClassDownShare = 0.2f;
        const auto& properties = file.At(speed.node)->properties;
        const auto constraints = SpeedConstraints(file, speed.node);
        ChampionMoves::Gait gait;
        if (speed.child < constraints.size()) {
            const float below = constraints[speed.child - 1];
            gait.above = (std::max)(gait.above, below + (constraints[speed.child] - below) * NumberIn(Field(properties, "blenddownperc"), ClassDownShare));
        }
        gait.toRun = NumberIn(Field(properties, "blenduptime"), ClassBlend);
        gait.toStand = NumberIn(Field(properties, "blenddowntime"), ClassBlend);
        gait.turnRate = TurnRateOf(runs);
        gait.rate = NumberIn(Field(runs.properties, "rate"), 1);
        return gait;
    }

    // The gaits of the runs under a node, each run's by the speed node next above it. Of several that go ahead on one clip
    // the first counts.
    void CollectGaits(PackageFile& file, int index, const SpeedChild& speed, int depth, std::set<int>& seen, std::map<std::string, ChampionMoves::Gait>& gaits) {
        constexpr int Deepest = 16;
        const auto* node = file.At(index);
        if (!node || depth > Deepest || !seen.insert(index).second) return;
        if (node->className == "tganimnodeblendanimsbydirection") {
            const std::string ahead = DirectionClipsOf(file, *node).run[0];
            if (speed.node >= 0 && !ahead.empty()) gaits.try_emplace(ahead, GaitOf(file, speed, *node));
            return;
        }

        const bool bySpeed = node->className.find("blendbyspeed") != std::string::npos;
        const auto children = ChildrenOf(file, node);
        for (std::size_t child = 0; child < children.size(); ++child)
            CollectGaits(file, children[child].index, bySpeed && child > 0 ? SpeedChild{index, child} : speed, depth + 1, seen, gaits);
    }

    // A first-person tree's run additives: each one's direction node names its clips, the first counting, and the speed
    // node above it says how the arms go over to it.
    void ReadRunAdditives(PackageFile& file, const Found& tree, TreeReader& reader, ChampionMoves::TreeSlots& slots) {
        std::set<int> seen;
        for (const int index : file.Inside(tree.index, "blendbyspeed")) {
            const int runs = reader.FindNode(index, "tganimnodeblendanimsbydirection");
            if (runs < 0) continue;
            const DirectionClips clips = DirectionClipsOf(file, *file.At(runs));
            if (!clips.run[0].starts_with("add_")) continue;
            if (slots.runAdditives[0].empty()) slots.runAdditives = clips.run;
            CollectGaits(file, index, {}, 0, seen, slots.gaits);
        }
    }

    std::array<float, 3> VectorIn(const PackageObjects::Property* property) {
        std::array<float, 3> vector{};
        if (property && property->value.size() == sizeof(vector)) std::memcpy(vector.data(), property->value.data(), sizeof(vector));
        return vector;
    }

    // The first of the controls a gate lets through (TgSkelCon_SkinGate, TgSkelCon_MountType), -1 for none.
    int ControlBehind(PackageFile& file, const PackageFile::Object& gate, const Outfit& worn) {
        std::vector<std::pair<int, int>> children; // The control and its skin.
        file.ForEachStruct(Field(gate.properties, "childcontrols"), [&](const Members& child) { children.emplace_back(ExportIn(Field(child, "skelcontrol")), IntegerIn(Field(child, "nskinid"), 0)); });
        if (gate.className == "tgskelcon_mounttype") {
            const auto kind = static_cast<std::size_t>(worn.mount);
            return kind < children.size() ? children[kind].first : -1;
        }
        for (const int skin : {worn.weaponSkin, worn.skin, worn.mountSkin})
            for (const auto& [control, wornWith] : children)
                if (skin && wornWith == skin) return control;
        return ExportIn(Field(file.MembersOf(Field(gate.properties, "defaultchild")), "skelcontrol"));
    }

    // Visits the tree's skeletal controls that act on whoever wears that, each with the name of the joint it moves.
    template<typename Visit>
    void ForEachControl(PackageFile& file, const Found& tree, const Outfit& worn, const Visit& visit) {
        constexpr int LongestChain = 8;
        const auto* treeObject = file.At(tree.index);
        if (!treeObject) return;
        file.ForEachStruct(Field(treeObject->properties, "skelcontrollists"), [&](const Members& list) {
            const std::string joint = file.NameIn(Field(list, "bonename"));
            int index = ExportIn(Field(list, "controlhead"));
            for (int step = 0; step < LongestChain && index >= 0; ++step) {
                const auto* control = file.At(index);
                if (!control) return;
                if (control->className == "tgskelcon_skingate" || control->className == "tgskelcon_mounttype") {
                    index = ControlBehind(file, *control, worn);
                    continue;
                }
                visit(joint, *control);
                index = ExportIn(Field(control->properties, "nextcontrol"));
            }
        });
    }

    // A skeletal control's joint and the scale it holds that joint at when no clip says otherwise, by the control's own
    // BoneScale: nothing for Vivian's ward until it is thrown.
    struct ControlJoint {
        std::string joint;
        float scale = 1;
        float boneScale = 1; // At full strength.
        float nodeScale = 1; // While one of nodeNames plays.
        std::vector<std::string> nodeNames;
        std::array<float, 3> move{}; // In the model's space, at full strength.
    };

    // The tree's skeletal controls, each by name, empty for King Bomb's, which have none. Several joints can share one
    // control name, as Ruckus's four ultimate guns do.
    std::map<std::string, std::vector<ControlJoint>> ReadControlJoints(PackageFile& file, const Found& tree, const Outfit& worn) {
        std::map<std::string, std::vector<ControlJoint>> joints;
        ForEachControl(file, tree, worn, [&](const std::string& joint, const PackageFile::Object& control) {
            const std::string name = file.NameIn(Field(control.properties, "controlname"));
            if (joint.empty()) return;
            // A control at no strength leaves its joint alone.
            const float boneScale = NumberIn(Field(control.properties, "bonescale"), 1);
            const float held = 1 + (boneScale - 1) * NumberIn(Field(control.properties, "controlstrength"), 1);
            ControlJoint entry{joint, held, boneScale};
            if (FlagIn(Field(control.properties, "bsetstrengthfromanimnode"), false) && boneScale != 1) {
                const bool inverted = FlagIn(Field(control.properties, "binvertstrengthfromanimnode"), false);
                // Nodes that don't play give no strength, whatever the control was saved with.
                if (!inverted) entry.scale = 1;
                entry.nodeScale = inverted ? 1.0f : boneScale;
                entry.nodeNames = file.NamesIn(Field(control.properties, "strengthanimnodenamelist"));
            }
            // Without the m_WideScreenBoneTranslationOffset of pictures wider than 1.7 times their height: 2.3 units, Kinessa's alone.
            if (FlagIn(Field(control.properties, "bapplytranslation"), false) && FlagIn(Field(control.properties, "baddtranslation"), false) && file.NameIn(Field(control.properties, "bonetranslationspace")) == "bcs_componentspace") entry.move = VectorIn(Field(control.properties, "bonetranslation"));
            joints[name].push_back(std::move(entry));
        });
        return joints;
    }

    // Every clip beneath the tree nodes whose NodeName is in wanted, by that name. Poses go by clip name, so a clip the tree
    // also plays outside those nodes is left out: Kinessa's first-person "scope" nodes are scoped copies of her idle and
    // reload, which would hide her arms whenever they play unscoped.
    std::map<std::string, std::set<std::string>> ReadNodeClips(PackageFile& file, const Found& tree, const std::set<std::string>& wanted) {
        constexpr int Deepest = 16;
        std::map<std::string, std::set<std::string>> clips;
        if (wanted.empty()) return clips;
        const auto clipOf = [&](const PackageFile::Object& node) -> std::string {
            // One of an emote names a clip of the emote's own set, "emote" by its class.
            if (node.className == "tganimnodeemotesequence") {
                const auto* named = Field(node.properties, "m_nmanimname");
                return named ? file.NameIn(named) : "emote";
            }
            std::string clip = file.NameIn(Field(node.properties, "animseqname"));
            return clip == "none" ? std::string() : clip;
        };

        std::set<int> beneath;
        const auto collect = [&](auto& self, int index, int depth, std::set<std::string>& out) -> void {
            if (index < 0 || depth > Deepest || !beneath.insert(index).second) return;
            const auto* node = file.At(index);
            if (!node) return;
            if (std::string clip = clipOf(*node); !clip.empty()) out.insert(std::move(clip));
            for (const auto& child : ChildrenOf(file, node))
                self(self, child.index, depth + 1, out);
        };

        const auto nodes = file.Inside(tree.index, "anim");
        for (const int index : nodes) {
            const auto* node = file.At(index);
            if (node && wanted.contains(file.NameIn(Field(node->properties, "nodename")))) collect(collect, index, 0, clips[file.NameIn(Field(node->properties, "nodename"))]);
        }
        for (const int index : nodes) {
            const auto* node = file.At(index);
            if (!node || beneath.contains(index)) continue;
            if (const std::string clip = clipOf(*node); !clip.empty())
                for (auto& [name, found] : clips)
                    found.erase(clip);
        }
        return clips;
    }

    // A lobby tree's node per lobby pose (TgAnimNodeBlendByLobby) holds the match pose's champion-select intro as its
    // "matchlobbyintro" child, played once, and the clip it then rests in beneath its "input" child. The other poses'
    // nodes have no intro, as Atlas's battle pass one.
    std::pair<std::string, std::string> ReadLobbyClips(PackageFile& file, const Found& tree) {
        constexpr int Deepest = 16;
        const auto firstClip = [&file](auto& self, int index, int depth) -> std::string {
            const auto* node = depth <= Deepest ? file.At(index) : nullptr;
            if (!node) return {};
            if (std::string clip = Lower(file.NameIn(Field(node->properties, "animseqname"))); !clip.empty() && clip != "none") return clip;
            for (const auto& child : ChildrenOf(file, node))
                if (std::string clip = self(self, child.index, depth + 1); !clip.empty()) return clip;
            return {};
        };

        for (const int index : file.Inside(tree.index, "blendbylobby")) {
            std::pair<std::string, std::string> clips;
            for (const auto& child : ChildrenOf(file, file.At(index))) {
                if (child.name == "matchlobbyintro") clips.first = firstClip(firstClip, child.index, 0);
                if (child.name == "input") clips.second = firstClip(firstClip, child.index, 0);
            }
            if (!clips.first.empty()) return clips;
        }
        return {};
    }

    float ReadTreeScale(const Call& call, int treeResource) {
        if (!treeResource) return 1;
        try {
            const auto tree = FindResource(call, treeResource, "AnimTree");
            if (!tree) return 1;
            PackageFile file(tree->package);
            for (const auto& [name, controls] : ReadControlJoints(file, *tree, {}))
                for (const auto& control : controls)
                    if (control.scale > 0 && control.scale != 1) return control.scale;
        } catch (const std::exception&) {
        }
        return 1;
    }

    std::optional<FacedPlace> ReadFacedPlace(PackageFiles& files, const Found& tree) {
        std::optional<FacedPlace> faced;
        ForEachControl(FileOf(files, tree.package), tree, {}, [&faced](const std::string& joint, const PackageFile::Object& control) {
            const auto* place = Field(control.properties, "desiredtargetlocation");
            if (!faced && place && control.className == "tgskelcon_lookat") faced = {joint, VectorIn(place)};
        });
        return faced;
    }

    // A projectile turns by its tree's spinner, as Maeve's daggers, or its looping clip, Grover's axe by projectile_vertical.
    // Only the clip's name says which way, and one loop is taken as one whole turn.
    ProjectileTurn ReadProjectileTurn(const Call& call, const Json& assembly) {
        const Json sets = assembly.value("DATA_SET_ASM_MESH_ANIM_SETS", Json::array());
        const int treeResource = IntOf(assembly, "ANIM_TREE_RES_ID");
        if (!treeResource) return {};
        ProjectileTurn turn;
        try {
            const auto tree = FindResource(call, treeResource, "AnimTree");
            if (!tree) return {};
            PackageFile treeFile(tree->package);
            ForEachControl(treeFile, *tree, {}, [&](const std::string&, const PackageFile::Object& control) {
                const auto& properties = control.properties;
                if (FlagIn(Field(properties, "bapplyrotation"), false)) turn.guessed = true;
                if (control.className != "tgskelcon_spinner" || !FlagIn(Field(properties, "m_bisspinning"), false)) return;
                const float degreesPerSecond = std::abs(NumberIn(Field(properties, "m_fdegreespersecond"), 0));
                const auto axis = VectorIn(Field(properties, "m_vaxis"));
                turn.seconds = degreesPerSecond > 0 ? 360 / degreesPerSecond : 0;
                turn.flat = std::abs(axis[2]) >= std::abs(axis[1]);
            });
            const auto set = !sets.is_array() || sets.empty() ? std::nullopt : FindResource(call, IntOf(sets[0], "ANIM_SET_RES_ID"), "AnimSet");
            if (!set) return turn;
            std::string clip;
            for (const int index : treeFile.Inside(tree->index, "sequence"))
                if (const auto* node = treeFile.At(index); node && FlagIn(Field(node->properties, "blooping"), false)) {
                    clip = Lower(treeFile.NameIn(Field(node->properties, "animseqname")));
                    break;
                }
            const bool flat = clip.find("horizontal") != std::string::npos;
            if (!flat && clip.find("vertical") == std::string::npos) return turn;
            PackageFile setFile(set->package);
            const auto& exports = setFile.Package().exports;
            for (std::size_t index = 0; index < exports.size(); ++index) {
                if (exports[index].outerIndex != set->index + 1) continue;
                const auto* sequence = setFile.At(static_cast<int>(index));
                if (!sequence || Lower(setFile.NameIn(Field(sequence->properties, "sequencename"))) != clip) continue;
                if (const float seconds = NumberIn(Field(sequence->properties, "sequencelength"), 0); seconds > 0) turn = {seconds, flat, true};
                break;
            }
        } catch (const std::exception&) {
        }
        return turn;
    }

    namespace {
        // The tree of an assembly that can be posed: one with a skeletal mesh and an anim set for its tree's clips.
        std::optional<Found> PosedAssemblyTree(const Call& call, const Json& assembly) {
            const Json sets = assembly.value("DATA_SET_ASM_MESH_ANIM_SETS", Json::array());
            const int treeResource = IntOf(assembly, "ANIM_TREE_RES_ID");
            if (!treeResource || !sets.is_array() || sets.empty() || !FindResource(call, IntOf(assembly, "MESH_RES_ID"), "SkeletalMesh")) return std::nullopt;
            return FindResource(call, treeResource, "AnimTree");
        }
    } // namespace

    // A skinned assembly's tree's clips, lowercase: the first that plays once by itself, as a deployable's arrival, and the
    // first that loops. Empty without a tree, a set or a skeletal mesh. A tree with no loop leaves its one clip first, as
    // Mal'Damba's serpent plays "offhand_01" once over its four seconds.
    std::pair<std::string, std::string> ReadIntroAndLoop(const Call& call, const Json& assembly) {
        std::pair<std::string, std::string> clips;
        try {
            const auto tree = PosedAssemblyTree(call, assembly);
            if (!tree) return {};
            PackageFile treeFile(tree->package);
            for (const int index : treeFile.Inside(tree->index, "sequence")) {
                const auto* node = treeFile.At(index);
                if (!node) continue;
                const std::string clip = Lower(treeFile.NameIn(Field(node->properties, "animseqname")));
                if (clip.empty() || clip == "none") continue;
                std::string& into = FlagIn(Field(node->properties, "blooping"), false) ? clips.second : clips.first;
                if (into.empty()) into = clip;
            }
        } catch (const std::exception&) {
            return {};
        }
        return clips;
    }

    // What a deployable's tree plays, lowercase: the clip it arrives on, the one it then loops and the one it is destroyed
    // on. The tree's root may first tell standing from destroyed (AnimNodeBlendByProperty on m_bInDestroyedState); what
    // stands is a sequence chain of the arrival and the loop (Grohk's totem), a node with a child for spawned, idle and
    // destroyed (TgAnimBlendByDeployable, Vivian's drones) or one clip (Ash's flag). Empty for any other tree.
    DeployedClips ReadDeployedClips(const Call& call, const Json& assembly) {
        DeployedClips clips;
        try {
            const auto tree = PosedAssemblyTree(call, assembly);
            if (!tree) return {};
            PackageFile treeFile(tree->package);
            TreeReader reader(treeFile);
            const auto childOf = [&](int index, std::string_view name) {
                for (const auto& child : reader.Children(index))
                    if (child.index >= 0 && (name.empty() || child.name == name)) return child.index;
                return -1;
            };

            int standing = childOf(tree->index, {}), destroyed = -1;
            const auto* root = standing >= 0 ? treeFile.At(standing) : nullptr;
            if (root && root->className == "animnodeblendbyproperty" && Lower(treeFile.NameIn(Field(root->properties, "propertyname"))) == "m_bindestroyedstate") {
                destroyed = childOf(standing, "true");
                standing = childOf(standing, "false");
            }
            const auto* node = standing >= 0 ? treeFile.At(standing) : nullptr;
            if (!node) return {};
            const auto links = reader.Children(standing);
            if (node->className.ends_with("sequencechain") && links.size() >= 2 && links[0].index >= 0 && links[1].index >= 0) {
                clips.intro = reader.FirstClip(links[0].index).first;
                clips.loop = reader.LoopingClip(links[1].index);
            } else if (const int spawned = childOf(standing, "spawned"), idle = childOf(standing, "idle"); spawned >= 0 && idle >= 0) {
                clips.intro = reader.FirstClip(spawned).first;
                clips.loop = reader.FirstClip(idle).first;
                if (destroyed < 0) destroyed = childOf(standing, "destroyed");
            } else if (links.empty()) {
                const auto [clip, loops] = reader.FirstClip(standing);
                (loops ? clips.loop : clips.intro) = clip;
            }
            if (destroyed >= 0) clips.outro = reader.FirstClip(destroyed).first;
        } catch (const std::exception&) {
            return {};
        }
        return {Lower(clips.intro), Lower(clips.loop), Lower(clips.outro)};
    }

    // The clip a skinned assembly's tree plays once before anything else, lowercase: the first link of a sequence chain
    // that starts over whenever it comes into use (m_bResetOnRelevant), where that link is a plain clip, as Moji's treat
    // pops up before it stands. Empty for a tree without.
    std::string ReadArrival(const Call& call, const Json& assembly) {
        try {
            const auto tree = PosedAssemblyTree(call, assembly);
            if (!tree) return {};
            PackageFile treeFile(tree->package);
            for (const int index : treeFile.Inside(tree->index, "sequencechain")) {
                const auto* chain = treeFile.At(index);
                if (!chain || !FlagIn(Field(chain->properties, "m_bresetonrelevant"), false)) continue;
                const auto links = ChildrenOf(treeFile, chain);
                const auto* first = links.size() >= 2 && links.front().index >= 0 ? treeFile.At(links.front().index) : nullptr;
                if (!first || FlagIn(Field(first->properties, "blooping"), false)) continue;
                const std::string clip = Lower(treeFile.NameIn(Field(first->properties, "animseqname")));
                if (!clip.empty() && clip != "none") return clip;
            }
        } catch (const std::exception&) {
        }
        return {};
    }

    // Each metadata object of a class holding a word on a set's sequences, with the export of its sequence and its own, and the
    // clip's name. A handful of a set's clips have any.
    template<typename Visit>
    void ForEachMetadata(PackageFile& file, const Found& set, std::string_view classWord, const Visit& visit) {
        const auto& exports = file.Package().exports;
        for (std::size_t index = 0; index < exports.size(); ++index) {
            const int sequence = exports[index].outerIndex - 1;
            if (sequence < 0 || static_cast<std::size_t>(sequence) >= exports.size() || exports[static_cast<std::size_t>(sequence)].outerIndex != set.index + 1) continue;
            if (file.Package().ClassName(exports[index]).find(classWord) == std::string::npos) continue;
            const auto* clip = file.At(sequence);
            const auto* metadata = file.At(static_cast<int>(index));
            if (clip && metadata) visit(sequence, static_cast<int>(index), file.NameIn(Field(clip->properties, "sequencename")), *metadata);
        }
    }

    // What a clip says to some of the tree's skeletal controls while it plays.
    struct ControlMetadata {
        int sequence = -1;
        int object = -1;
        std::string clip;
        std::vector<std::string> controls;
    };

    std::vector<ControlMetadata> ReadControlMetadata(PackageFile& file, const Found& set) {
        std::vector<ControlMetadata> found;
        ForEachMetadata(file, set, "animmetadata_skelcontrol", [&](int sequence, int object, const std::string& clip, const PackageFile::Object& metadata) { found.push_back({sequence, object, clip, file.NamesIn(Field(metadata.properties, "skelcontrolnamelist"))}); });
        std::ranges::stable_sort(found, {}, &ControlMetadata::sequence);
        return found;
    }

    ChampionMoves::MovementTurnNames ReadMovementTurn(PackageFiles& files, const Found& set, const std::optional<Found>& tree) {
        // TgSkelCon_RotateToVelocity's own default.
        constexpr float ClassRate = 100;
        ChampionMoves::MovementTurnNames turn;
        if (!tree) return turn;
        try {
            PackageFile& file = FileOf(files, tree->package);
            ForEachControl(file, *tree, {}, [&](const std::string&, const PackageFile::Object& control) {
                const auto& properties = control.properties;
                // One that applies no rotation keeps the body from turning instead.
                if (!turn.clips.empty() || control.className != "tgskelcon_rotatetovelocity" || !FlagIn(Field(properties, "bapplyrotation"), true)) return;
                turn.rate = NumberIn(Field(properties, "m_frotationspeed"), ClassRate);
                if (FlagIn(Field(properties, "bsetstrengthfromanimnode"), false)) {
                    const auto nodes = file.NamesIn(Field(properties, "strengthanimnodenamelist"));
                    for (const auto& [node, clips] : ReadNodeClips(file, *tree, {nodes.begin(), nodes.end()}))
                        turn.clips.insert(turn.clips.end(), clips.begin(), clips.end());
                } else if (FlagIn(Field(properties, "bcontrolledbyanimmetada"), false)) {
                    const std::string name = file.NameIn(Field(properties, "controlname"));
                    for (const auto& metadata : ReadControlMetadata(FileOf(files, set.package), set))
                        if (std::ranges::find(metadata.controls, name) != metadata.controls.end()) turn.clips.push_back(metadata.clip);
                }
            });
        } catch (const std::exception&) {
            return {};
        }
        return turn;
    }

    // Clips that scale joints through those controls, from bone-scale metadata on the set's sequences. Nothing found leaves
    // every joint as the clips put it.
    std::vector<ChampionMoves::ScaleNames> ReadClipScales(PackageFiles& files, const Found& set, const std::optional<Found>& tree, const Outfit& worn) {
        std::vector<ChampionMoves::ScaleNames> scales;
        try {
            const auto joints = tree ? ReadControlJoints(FileOf(files, tree->package), *tree, worn) : std::map<std::string, std::vector<ControlJoint>>{};
            // The controls of one joint multiply, as the two that shrink Yagorath while she rolls.
            const auto hold = [&scales](const std::string& clip, const std::string& joint, float size) {
                const auto held = std::ranges::find_if(scales, [&](const auto& each) { return each.clip == clip && each.joint == joint; });
                if (held != scales.end())
                    held->keys.front().second *= size;
                else
                    scales.push_back({clip, joint, {{0.0f, size}}});
            };
            // With no clip, a joint the tree holds at a size of its own, and the clips under any node whose weight drives a control.
            std::set<std::string> wantedNodes;
            for (const auto& [name, controls] : joints) {
                for (const auto& control : controls) {
                    if (control.scale != 1) hold({}, control.joint, control.scale);
                    wantedNodes.insert(control.nodeNames.begin(), control.nodeNames.end());
                }
            }
            if (tree && !wantedNodes.empty()) {
                const auto nodeClips = ReadNodeClips(FileOf(files, tree->package), *tree, wantedNodes);
                for (const auto& [name, controls] : joints) {
                    for (const auto& control : controls) {
                        std::set<std::string> clips;
                        for (const auto& nodeName : control.nodeNames)
                            if (const auto found = nodeClips.find(nodeName); found != nodeClips.end()) clips.insert(found->second.begin(), found->second.end());
                        for (const auto& clip : clips)
                            hold(clip, control.joint, control.nodeScale);
                    }
                }
            }
            if (!joints.empty()) {
                PackageFile& file = FileOf(files, set.package);
                for (const auto& metadata : ReadControlMetadata(file, set)) {
                    const auto& object = *file.At(metadata.object);
                    // Keyed scales over the clip's length, or one scale for all of it. A key's zeros aren't stored.
                    // TgAnimMetaData_SkelControlKeyFrame (bAdjustControllerStrength) keys the control's strength
                    // instead, which takes the joint from its own size to the control's BoneScale: Kinessa's
                    // transition_from_scope brings her arms back at strength 0, where read as a scale it hid them.
                    const bool keysStrength = object.className == "tganimmetadata_skelcontrolkeyframe";
                    std::vector<std::pair<float, float>> keys;
                    const bool stepped = FlagIn(Field(object.properties, "bsetkeysnointerp"), false);
                    file.ForEachStruct(Field(object.properties, "keyframes"), [&keys, stepped](const Members& key) {
                        const float time = NumberIn(Field(key, "time"), 0);
                        // Without blending, a key's value holds until the next key's time.
                        if (stepped && !keys.empty()) keys.emplace_back(time, keys.back().second);
                        keys.emplace_back(time, NumberIn(Field(key, "targetstrength"), 0));
                    });
                    if (const auto* held = Field(object.properties, "bonescale"); keys.empty() && held) keys.emplace_back(0.0f, NumberIn(held, 1));
                    for (const auto& controlName : metadata.controls) {
                        const auto joint = joints.find(controlName);
                        if (joint == joints.end()) continue;
                        for (const auto& control : joint->second) {
                            ChampionMoves::ScaleNames scale{metadata.clip, control.joint, keys};
                            if (keysStrength && !keys.empty()) {
                                // UAnimMetaData_SkelControlKeyFrame: the strength grows from nothing up to the first key.
                                if (keys.front().first > 0) scale.keys.insert(scale.keys.begin(), {0.0f, 0.0f});
                                const float grown = control.boneScale - 1;
                                for (auto& [time, value] : scale.keys)
                                    value = 1 + grown * value;
                                for (std::size_t axis = 0; axis < scale.move.size() && grown != 0; ++axis)
                                    scale.move[axis] = control.move[axis] / grown;
                            }
                            scales.push_back(std::move(scale));
                        }
                    }
                }
            }
        } catch (const std::exception&) {
        }
        return scales;
    }

    // The clips of the branch a champion's tree plays on a mount, each with the names of all nodes it plays under.
    std::map<std::string, std::set<std::string>> ReadRidingClips(PackageFile& file, const Found& tree, const Outfit& worn) {
        constexpr int Deepest = 16;
        const auto childInUse = [&](const PackageFile::Object& node, const std::vector<TreeChild>& children) -> int {
            if (node.className == "tganimblendbymounttype") {
                const std::string_view name = worn.mount == MountKind::Horse ? "horse" : worn.mount == MountKind::Cat ? "cat" : "vehicle";
                return static_cast<int>(std::find_if(children.begin(), children.end(), [name](const TreeChild& child) { return child.name == name; }) - children.begin());
            }
            int inUse = 0;
            file.ForEachStruct(Field(node.properties, "m_skinmap"), [&](const Members& entry) {
                if (IntegerIn(Field(entry, "nmountskinid"), 0) == worn.mountSkin) inUse = IntegerIn(Field(entry, "nchildindex"), 0);
            });
            return inUse;
        };

        std::map<std::string, std::set<std::string>> clips;
        const auto collect = [&](auto& self, int index, int depth, std::set<std::string> names) -> void {
            const auto* node = index >= 0 && depth <= Deepest ? file.At(index) : nullptr;
            if (!node) return;
            names.insert(file.NameIn(Field(node->properties, "nodename")));
            const auto add = [&](const std::string& clip) {
                if (!clip.empty() && clip != "none") clips[clip].insert(names.begin(), names.end());
            };
            add(file.NameIn(Field(node->properties, "animseqname")));
            if (node->className == "tganimnodeblendanimsbydirection")
                for (const std::string& run : DirectionClipsOf(file, *node).run)
                    add(run);

            const auto children = ChildrenOf(file, node);
            const bool byMount = node->className.find("blendbymount") != std::string::npos;
            const int inUse = byMount ? childInUse(*node, children) : -1;
            for (int child = 0; child < static_cast<int>(children.size()); ++child)
                if (!byMount || child == inUse) self(self, children[static_cast<std::size_t>(child)].index, depth + 1, names);
        };

        // Where a tree picks by the mount's type, the node that picks by its skin is under that one.
        auto mounts = file.Inside(tree.index, "blendbymounttype");
        if (mounts.empty()) mounts = file.Inside(tree.index, "blendbymountskin");
        for (const int mount : mounts)
            collect(collect, mount, 0, {});
        return clips;
    }

    // The branches for the kinds of mounts name their clips alike, so what a node hides goes by the branch in use here.
    std::vector<ChampionMoves::ScaleNames> ReadRiderScales(PackageFiles& files, const Found& set, const Found& tree, const Outfit& worn) {
        auto scales = ReadClipScales(files, set, tree, worn);
        try {
            PackageFile& file = FileOf(files, tree.package);
            const auto clips = ReadRidingClips(file, tree, worn);
            for (const auto& [name, controls] : ReadControlJoints(file, tree, worn))
                for (const auto& control : controls)
                    for (const auto& [clip, nodes] : clips)
                        if (std::any_of(control.nodeNames.begin(), control.nodeNames.end(), [&nodes](const std::string& node) { return nodes.contains(node); })) scales.push_back({clip, control.joint, {{0.0f, control.nodeScale}}});
        } catch (const std::exception&) {
        }
        return scales;
    }

    // A key of an InterpCurveVector, as InterpCurve::Eval reads it.
    struct CurveKey {
        float in = 0;
        std::array<float, 3> out{}, arrive{}, leave{};
        std::string mode;
    };

    std::array<float, 3> CurveAt(const std::vector<CurveKey>& keys, float time) {
        if (time <= keys.front().in) return keys.front().out;
        if (time >= keys.back().in) return keys.back().out;
        const auto next = std::upper_bound(keys.begin(), keys.end(), time, [](float at, const CurveKey& key) { return at < key.in; });
        const CurveKey &from = next[-1], &to = *next;
        const float span = to.in - from.in, a = span > 0 ? (time - from.in) / span : 0;
        std::array<float, 3> value{};
        for (std::size_t axis = 0; axis < value.size(); ++axis) {
            if (from.mode == "cim_constant") {
                value[axis] = from.out[axis];
            } else if (from.mode.starts_with("cim_curve")) {
                const float a2 = a * a, a3 = a2 * a;
                value[axis] = (2 * a3 - 3 * a2 + 1) * from.out[axis] + (a3 - 2 * a2 + a) * from.leave[axis] * span + (3 * a2 - 2 * a3) * to.out[axis] + (a3 - a2) * to.arrive[axis] * span;
            } else {
                value[axis] = from.out[axis] + (to.out[axis] - from.out[axis]) * a;
            }
        }
        return value;
    }

    // One curve of a camera animation's move track from where it starts, KickSamplesPerSecond times a second: "eulertrack"
    // (roll, pitch, yaw in degrees) or "postrack" (ahead, right, up in the view's frame).
    std::vector<std::array<float, 3>> CameraAnimCurve(PackageFile& file, int anim, std::string_view curve) {
        const auto* animation = file.At(anim);
        if (!animation || animation->className != "cameraanim") return {};
        const float length = NumberIn(Field(animation->properties, "animlength"), 0);
        const int group = ExportIn(Field(animation->properties, "camerainterpgroup"));
        const auto tracks = group >= 0 ? file.Inside(group, "interptrackmove") : std::vector<int>{};
        const auto* move = tracks.empty() ? nullptr : file.At(tracks.front());
        if (length <= 0 || !move) return {};
        std::vector<CurveKey> keys;
        const Members track = file.MembersOf(Field(move->properties, curve));
        file.ForEachStruct(Field(track, "points"), [&](const Members& point) {
            CurveKey key{NumberIn(Field(point, "inval"), 0), VectorIn(Field(point, "outval")), VectorIn(Field(point, "arrivetangent")), VectorIn(Field(point, "leavetangent")), file.NameIn(Field(point, "interpmode"))};
            keys.push_back(std::move(key));
        });
        if (keys.empty()) return {};
        const auto first = CurveAt(keys, 0);
        std::vector<std::array<float, 3>> samples;
        for (int sample = 0; sample <= static_cast<int>(std::ceil(length * KickSamplesPerSecond)); ++sample) {
            const auto value = CurveAt(keys, sample / KickSamplesPerSecond);
            samples.push_back({value[0] - first[0], value[1] - first[1], value[2] - first[2]});
        }
        return samples;
    }

    // How a camera animation turns the view, pitch and yaw. Nothing for one that doesn't turn it, as most weapons' fire
    // animations only widen the view.
    std::vector<std::array<float, 2>> CameraAnimTurns(PackageFile& file, int anim) {
        std::vector<std::array<float, 2>> turns;
        bool turned = false;
        for (const auto& euler : CameraAnimCurve(file, anim, "eulertrack")) {
            turns.push_back({euler[1], euler[2]});
            turned = turned || std::abs(euler[1]) > 0.01f || std::abs(euler[2]) > 0.01f;
        }
        return turned ? turns : std::vector<std::array<float, 2>>{};
    }

    std::vector<PostureCamera> ReadPostureCameras(PackageFiles& files, const Found& tree) {
        std::vector<PostureCamera> cameras;
        PackageFile& file = FileOf(files, tree.package);
        for (const int index : file.Inside(tree.index, "tganimblendbyposture")) {
            const auto* node = file.At(index);
            if (!node || node->className != "tganimblendbyposture") continue;
            file.ForEachStruct(Field(node->properties, "m_postureprofiles"), [&](const Members& profile) {
                const int posture = PostureNumber(file.NameIn(Field(profile, "m_posture")));
                const int anim = ExportIn(Field(profile, "m_cameraanim"));
                if (posture < 0 || anim < 0 || std::any_of(cameras.begin(), cameras.end(), [posture](const auto& known) { return known.posture == posture; })) return;
                PostureCamera camera{posture};
                camera.turns = CameraAnimTurns(file, anim);
                camera.moves = CameraAnimCurve(file, anim, "postrack");
                if (std::all_of(camera.moves.begin(), camera.moves.end(), [](const auto& move) { return std::abs(move[0]) + std::abs(move[1]) + std::abs(move[2]) < 0.01f; })) camera.moves.clear();
                if (camera.turns.empty() && camera.moves.empty()) return;
                // The profile's own defaults.
                camera.blendIn = NumberIn(Field(profile, "m_fcameraanimblendintime"), 0.1f);
                camera.blendOut = NumberIn(Field(profile, "m_fcameraanimblendouttime"), 0.1f);
                cameras.push_back(std::move(camera));
            });
        }
        return cameras;
    }

    // The view kicks a first-person clip set's sequences start through their TgAnimNotify_ViewShake notifies, by clip
    // name. Of a camera shake only its animation is kept, as its oscillation is random; an animation in another package
    // is left out.
    std::vector<std::pair<std::string, CameraKick>> ReadCameraKicks(PackageFiles& files, const Found& set) {
        std::vector<std::pair<std::string, CameraKick>> kicks;
        PackageFile& file = FileOf(files, set.package);
        for (const int sequence : file.Inside(set.index, "animsequence")) {
            const auto* object = file.At(sequence);
            if (!object) continue;
            const std::string clip = file.NameIn(Field(object->properties, "sequencename"));
            file.ForEachStruct(Field(object->properties, "notifies"), [&](const Members& entry) {
                const auto* notify = file.At(ExportIn(Field(entry, "notify")));
                if (!notify || notify->className.find("viewshake") == std::string::npos) return;
                const auto* shake = file.At(ExportIn(Field(notify->properties, "shakeparams")));
                if (!shake || FlagIn(Field(shake->properties, "brandomanimsegment"), false)) return;
                CameraKick kick;
                kick.turns = CameraAnimTurns(file, ExportIn(Field(shake->properties, "anim")));
                if (kick.turns.empty()) return;
                kick.at = NumberIn(Field(entry, "time"), 0);
                kick.rate = NumberIn(Field(shake->properties, "animplayrate"), 1);
                kick.scale = NumberIn(Field(shake->properties, "animscale"), 1);
                // CameraShake's own defaults.
                kick.blendIn = NumberIn(Field(shake->properties, "animblendintime"), 0.2f);
                kick.blendOut = NumberIn(Field(shake->properties, "animblendouttime"), 0.2f);
                kicks.emplace_back(clip, std::move(kick));
            });
        }
        return kicks;
    }

    // A struct value's member as the tool writes one, by lowercase name.

    std::vector<std::pair<std::string, CameraKick>> ReadTreeCameraKicks(PackageFiles& files, const Found& tree) {
        std::vector<std::pair<std::string, CameraKick>> kicks;
        PackageFile& file = FileOf(files, tree.package);
        TreeReader reader(file);
        for (const int index : file.Inside(tree.index, "tganimnodetriggercameraanim")) {
            const auto* node = file.At(index);
            if (!node) continue;
            const auto children = reader.Children(index);
            const std::string clip = children.empty() ? std::string() : reader.FirstClip(children.front().index).first;
            if (clip.empty()) continue;
            CameraKick kick;
            kick.turns = CameraAnimTurns(file, ExportIn(Field(node->properties, "cameraanim")));
            if (kick.turns.empty()) continue;
            kick.blendIn = NumberIn(Field(node->properties, "fblendintime"), 0);
            kick.blendOut = NumberIn(Field(node->properties, "fblendouttime"), 0);
            kicks.emplace_back(clip, std::move(kick));
        }
        return kicks;
    }

    // The particle systems a clip set's sequences start through their TgAnimNotify_PlayParticleEffect notifies, by clip name,
    // the template a notify's m_SkinOverrideList gives one of the look's skins in place of its own.
    std::vector<std::pair<std::string, ClipEffect>> ReadClipEffects(PackageFiles& files, const Found& set, const Look& look) {
        std::vector<std::pair<std::string, ClipEffect>> effects;
        PackageFile& file = FileOf(files, set.package);
        for (const int sequence : file.Inside(set.index, "animsequence")) {
            const auto* object = file.At(sequence);
            if (!object) continue;
            const std::string clip = file.NameIn(Field(object->properties, "sequencename"));
            file.ForEachStruct(Field(object->properties, "notifies"), [&](const Members& entry) {
                const auto* notify = file.At(ExportIn(Field(entry, "notify")));
                if (!notify || notify->className.find("playparticleeffect") == std::string::npos) return;
                std::string system = file.PathIn(Field(notify->properties, "pstemplate"));
                file.ForEachStruct(Field(notify->properties, "m_skinoverridelist"), [&](const Members& skin) {
                    const int id = IntegerIn(Field(skin, "nskinid"), 0);
                    if (id > 0 && (id == look.skin || id == look.weaponSkin)) system = file.PathIn(Field(skin, "pstemplate"));
                });
                if (system.empty()) return;
                ClipEffect effect;
                effect.at = NumberIn(Field(entry, "time"), 0);
                effect.effect = {{Effects::Intern(system), 1}, Lower(file.NameIn(Field(notify->properties, "socketname")))};
                effect.attached = FlagIn(Field(notify->properties, "battach"), false);
                effects.emplace_back(clip, std::move(effect));
            });
        }
        return effects;
    }

    std::vector<ClipGroup> ReadClipGroups(PackageFiles& files, const Found& set, std::span<const std::string> clips) {
        std::vector<ClipGroup> groups;
        PackageFile& file = FileOf(files, set.package);
        ForEachMetadata(file, set, "animmetadata_displaygrouppscparam", [&](int, int, const std::string& clip, const PackageFile::Object& object) {
            if (std::find(clips.begin(), clips.end(), Lower(clip)) == clips.end() || !FlagIn(Field(object.properties, "bactivategrouponrelevant"), false)) return;
            ClipGroup group{Lower(file.NameIn(Field(object.properties, "displaygroup"))), Lower(file.NameIn(Field(object.properties, "paramname")))};
            bool first = true;
            file.ForEachStruct(Field(object.properties, "keyframes"), [&](const Members& key) {
                if (first) group.value = NumberIn(Field(key, "targetvalue"), 0);
                first = false;
            });
            if (group.parameter == "none") group.parameter.clear();
            if (!group.group.empty()) groups.push_back(std::move(group));
        });
        return groups;
    }

    namespace {
        std::vector<ClipSettingNames> SettingsOf(const PackageFile& file, const PackageFile::Object& object) {
            const auto& properties = object.properties;
            ClipSettingNames setting;
            setting.parameter = Lower(file.NameIn(Field(properties, "micparametername")));
            file.ForEachStruct(Field(properties, "keyframes"), [&setting](const Members& key) { setting.keys.emplace_back(NumberIn(Field(key, "time"), 0), NumberIn(Field(key, "targetvalue"), 0)); });
            if (setting.keys.empty()) return {};
            std::ranges::stable_sort(setting.keys, {}, &std::pair<float, float>::first);
            // Up to its first key the value runs there from 0, but for one that leaves the parameter as it is until then
            // (UTgAnimMetaData_Keyframed::TickMetaData).
            if (setting.keys.front().first > 0 && Lower(file.NameIn(Field(properties, "onbecomerelevantbehavior"))) != "orb_maintain") setting.keys.insert(setting.keys.begin(), {0.0f, 0.0f});
            if (object.className == "tganimmetadata_micscalarparameter") {
                setting.slot = IntegerIn(Field(properties, "materialindex"), 0);
                return {setting};
            }

            setting.ownMesh = FlagIn(Field(properties, "bsearchself"), true);
            setting.otherMeshes = FlagIn(Field(properties, "bsearchsiblings"), false) || FlagIn(Field(properties, "bsearchchildren"), false);
            const auto* takesOver = Field(properties, "texturestoharvest");
            const auto images = takesOver ? file.NamesIn(takesOver) : std::vector<std::string>{"normal", "diffuse", "specular"};
            const auto forMaterial = [&](const std::string& material, const Members& members) {
                ClipSettingNames each = setting;
                each.material = material;
                each.instead = Lower(file.PathIn(Field(members, "materialtoreplace")));
                if (!each.instead.empty())
                    for (const auto& image : images)
                        each.takesOver.push_back(Lower(image));
                return each;
            };
            if (FlagIn(Field(properties, "bforceallmaterials"), false)) return {forMaterial({}, properties)};
            std::vector<ClipSettingNames> found;
            const auto add = [&](const Members& members) {
                if (const std::string named = Lower(Text::LastName(file.PathIn(Field(members, "materialtofind")))); !named.empty()) found.push_back(forMaterial(named, members));
            };
            add(properties);
            file.ForEachStruct(Field(properties, "alternatemateriallist"), add);
            return found;
        }
    } // namespace

    std::vector<std::pair<std::string, ClipSettingNames>> ReadClipSettings(PackageFiles& files, const Found& set) {
        std::vector<std::pair<std::string, ClipSettingNames>> settings;
        PackageFile& file = FileOf(files, set.package);
        for (const int sequence : file.Inside(set.index, "animsequence")) {
            const auto* clip = file.At(sequence);
            if (!clip) continue;
            const std::string name = file.NameIn(Field(clip->properties, "sequencename"));
            for (const int reference : NumbersIn<int>(Field(clip->properties, "metadata"))) {
                const auto* object = file.At(reference - 1);
                if (!object || object->className.find("animmetadata_micscalarparameter") == std::string::npos) continue;
                for (auto& setting : SettingsOf(file, *object))
                    settings.emplace_back(name, std::move(setting));
            }
        }
        return settings;
    }

    std::vector<ClipSetting> FindClipSettings(const ChampionModel::Clips& clips, std::span<const std::pair<std::string, ClipSettingNames>> names, const ChampionModel::Body* own, const ChampionModel::Body* other) {
        const auto sectionsOf = [](const ClipSettingNames& setting, const ChampionModel::Body* mesh) {
            std::uint32_t sections = 0;
            if (!mesh || !mesh->look) return sections;
            const auto& materials = mesh->look->materials;
            for (std::size_t at = 0; at < (std::min)(materials.size(), std::size_t{32}); ++at) {
                const bool meant = setting.slot >= 0 ? mesh->sections[at].slot == setting.slot : setting.material.empty() || materials[at].name == setting.material;
                // What a material put in its place has is known only once that one is read.
                if (meant && (!setting.instead.empty() || std::ranges::any_of(materials[at].parameters, [&](const std::string& name) { return Text::SameName(name, setting.parameter); }))) sections |= 1u << at;
            }
            return sections;
        };

        std::vector<ClipSetting> found;
        for (const auto& [clip, setting] : names) {
            ClipSetting each{clips.Find(clip), ChampionLook::SettingName(setting.parameter), setting.keys};
            if (each.clip < 0) continue;
            if (setting.ownMesh) each.own = sectionsOf(setting, own);
            if (setting.otherMeshes) each.other = sectionsOf(setting, other);
            each.laidOver = setting.slot >= 0;
            each.instead = setting.instead;
            each.takesOver = setting.takesOver;
            // Where another material already took a section's place, the clip's later ones find it no more.
            if (!each.laidOver)
                for (const ClipSetting& earlier : found) {
                    if (earlier.clip != each.clip || earlier.instead.empty()) continue;
                    each.own &= ~earlier.own;
                    each.other &= ~earlier.other;
                }
            if (each.own || each.other || each.laidOver) found.push_back(std::move(each));
        }
        return found;
    }

    unsigned YieldsTo(PackageFile& file, int nodeIndex, std::size_t slot) {
        constexpr int Children = static_cast<int>(ChampionMoves::SlotPlay::Children);
        const auto* node = file.At(nodeIndex);
        if (!node || slot == 0) return 0;
        const Members params = file.MembersOf(node->Element("m_childparams", static_cast<int>(slot) - 1));
        // The listed slots are the exceptions either way: those it leaves alone, or the only ones it takes the node from.
        unsigned listed = 0;
        for (const int other : NumbersIn<int>(Field(params, "ninterruptexceptionsbychildindex")))
            if (other > 0 && other < Children) listed |= 1u << other;
        return FlagIn(Field(params, "binterruptotheranims"), true) ? listed : ~listed;
    }

    // How a device-slot node plays one of its slots: its blend times from standing and the others and back, and the slot's
    // ChildAnimParameters, of which only what differs from the class's defaults is stored. By those defaults only the
    // weapon's own slot plays its clip in the time the game gives it, and every slot takes the node from any other.
    ChampionMoves::SlotPlay ReadSlotPlay(PackageFile& file, int nodeIndex, std::size_t slot) {
        ChampionMoves::SlotPlay play;
        play.fitsDuration = slot == static_cast<std::size_t>(ChampionMoves::TreeSlot::Fire);
        const auto* node = file.At(nodeIndex);
        if (!node || slot == 0) return play;
        const BlendTimes blends(file, *node, play.blendIn);
        for (std::size_t other = 0; other < play.blendOver.size(); ++other)
            play.blendOver[other] = blends.Between(static_cast<int>(other), static_cast<int>(slot));
        play.blendIn = play.blendOver[0];
        play.blendOut = blends.Between(static_cast<int>(slot), 0);

        const Members params = file.MembersOf(node->Element("m_childparams", static_cast<int>(slot) - 1));
        play.yieldsTo = YieldsTo(file, nodeIndex, slot);
        play.goesOnUnder = FlagIn(Field(params, "baddtostackifotheraniminterrupted"), play.goesOnUnder);
        play.startsOnBuildUp = FlagIn(Field(params, "bblendinonbuildup"), play.startsOnBuildUp);
        play.startsOnAim = FlagIn(Field(params, "bblendinontargeting"), play.startsOnAim);
        play.replays = FlagIn(Field(params, "breplayifactive"), play.replays);
        play.fitsDuration = FlagIn(Field(params, "bautoscalebyduration"), play.fitsDuration);
        play.untilStopped = FlagIn(Field(params, "bblendoutifstopped"), play.untilStopped);
        play.untilClipEnds = FlagIn(Field(params, "bblendoutonanimend"), play.untilClipEnds);
        const bool startsOnStart = FlagIn(Field(params, "bblendinonstartfire"), true);
        play.startsOnFire = !startsOnStart && FlagIn(Field(params, "bblendinonfire"), false);
        play.needsAim = play.startsOnAim && !startsOnStart && !play.startsOnFire;
        play.rateScale = NumberIn(Field(params, "fautoscaledplayratemultiplier"), play.rateScale);
        const auto children = ChildrenOf(file, node);
        play.stands = slot < children.size() && children[slot].index >= 0 && children[slot].index == children.front().index;
        // The node of its own inside the slot that has a way in, whose clip a TgAnimNodeFitToDuration above it fits.
        if (const auto* own = slot < children.size() ? file.At(children[slot].index) : nullptr; own && own->className.find("paladinscharacter") != std::string::npos) {
            constexpr std::size_t Intro = 16;
            const auto inside = ChildrenOf(file, own);
            const auto* way = Intro < inside.size() ? file.At(inside[Intro].index) : nullptr;
            const int fitted = way && way->className == "tganimnodefittoduration" ? AbilityAtPoint(file.NameIn(Field(way->properties, "m_equippoint"))) : -1;
            play.fitsWays = fitted >= 0 && static_cast<std::size_t>(ChampionMoves::TreeSlot::Alt) + fitted == slot;
        }
        return play;
    }

    // Whether a node is another or in its branch.
    bool BranchHolds(PackageFile& file, int from, int wanted) {
        std::set<int> seen;
        std::vector<int> open{from};
        while (!open.empty()) {
            const int at = open.back();
            open.pop_back();
            if (at == wanted) return true;
            if (at < 0 || !seen.insert(at).second) continue;
            for (const auto& child : ChildrenOf(file, file.At(at)))
                open.push_back(child.index);
        }
        return false;
    }

    // A first-person tree's drones (ChampionMoves::DroneNames): each TgAnimBlendByChurchillDrone node's clips, and the
    // first joint of the innermost per-bone blend holding it in its target, whose branch it poses (Vivian's left drone from
    // drone_bn, her right one from r_drone_bn within it).
    std::vector<ChampionMoves::DroneNames> ReadDrones(PackageFile& file, const Found& tree, TreeReader& reader) {
        struct Branch {
            int blend, target;
            std::string joint;
        };

        std::vector<Branch> branches;
        for (const int blend : file.Inside(tree.index, "tganimblendperbone")) {
            const auto* node = file.At(blend);
            const auto parts = ChildrenOf(file, node);
            const auto joints = node ? file.NamesIn(Field(node->properties, "branchstartbonename")) : std::vector<std::string>();
            if (parts.size() >= 2 && !joints.empty()) branches.push_back({blend, parts[1].index, joints.front()});
        }

        std::vector<ChampionMoves::DroneNames> drones;
        for (const int index : file.Inside(tree.index, "tganimblendbychurchilldrone")) {
            const auto* node = file.At(index);
            if (!node) continue;
            ChampionMoves::DroneNames drone;
            drone.left = FlagIn(Field(node->properties, "m_bleftdrone"), false);
            for (const auto& child : reader.Children(index)) {
                std::string* clip = child.name == "inactive" ? &drone.inactive : child.name == "spawned" ? &drone.spawned : child.name == "idle" ? &drone.idle : child.name == "destroyed" ? &drone.destroyed : nullptr;
                if (clip && child.index >= 0) *clip = reader.FirstClip(child.index).first;
            }
            const Branch* innermost = nullptr;
            for (const auto& branch : branches)
                if (BranchHolds(file, branch.target, index) && (!innermost || BranchHolds(file, innermost->target, branch.blend))) innermost = &branch;
            if (!innermost) continue;
            drone.joint = innermost->joint;
            drones.push_back(std::move(drone));
        }

        std::stable_sort(drones.begin(), drones.end(), [](const auto& a, const auto& b) { return a.left > b.left; });
        return drones;
    }

    // The per-bone blends of a first-person tree that lead from the hands' device-slot node `main` to another one
    // (ChampionMoves::SplitNames), each with that node. Left out are those whose joints stand in a stance the reader doesn't
    // know, as Caspian's right arm out of combat.
    std::vector<std::pair<int, int>> SplitNodes(PackageFile& file, const Found& tree, TreeReader& reader, int main) {
        const auto nodeUnder = [&reader](int index) {
            const auto nodes = reader.NodesLike(index, "paladinscharacter");
            return nodes.empty() ? -1 : nodes.front();
        };
        const auto standing = [&reader](int node) {
            const auto children = reader.Children(node);
            return children.empty() ? -1 : children.front().index;
        };

        std::vector<std::pair<int, int>> splits;
        for (const int blend : file.Inside(tree.index, "tganimblendperbone")) {
            const auto* node = file.At(blend);
            const auto parts = ChildrenOf(file, node);
            const bool byNode = FlagIn(Field(node->properties, "m_bsetstrengthfromanimnode"), false);
            if (parts.size() < 2 || (!byNode && NumberIn(Field(node->properties, "child2weighttarget"), 0) < 1)) continue;
            const int own = nodeUnder(parts[1].index);
            if (own < 0 || own == main || nodeUnder(parts[0].index) != main) continue;
            const int stands = standing(own);
            if (stands < 0 || reader.FirstClip(stands).first == reader.FirstClip(standing(main)).first || reader.FindNode(stands, "tganimblendbyammo") >= 0) splits.emplace_back(blend, own);
        }
        return splits;
    }

    // A first-person tree's gates over its run and jump additives (ChampionMoves::HandGates). The nodes above an additive
    // that switch away from the child holding it by the names of nodes playing (TgAnimBlendByNodeName's map, or a per-bone
    // blend's m_bSetStrengthFromAnimNode list over its source) give those names, and each name stands for the slots of the
    // device-slot node whose branch holds a node of that name ("fire" names both Lian's shot and her alternate fire).
    ChampionMoves::HandGates ReadHandGates(PackageFile& file, const Found& tree, TreeReader& reader, int slotNode, std::vector<ChampionMoves::JumpSwapNames>& jumpSwaps) {
        using ChampionMoves::HandGates;
        using ChampionMoves::TreeSlot;
        constexpr int Deepest = 64;
        HandGates gates;
        if (slotNode < 0) return gates;
        // Every node's parents, with the child each holds it as.
        std::map<int, std::vector<std::pair<int, int>>> parents;
        std::set<int> seen{tree.index};
        std::vector<int> open{tree.index};
        while (!open.empty()) {
            const int at = open.back();
            open.pop_back();
            const auto children = reader.Children(at);
            for (std::size_t slot = 0; slot < children.size(); ++slot) {
                const int child = children[slot].index;
                if (child < 0) continue;
                parents[child].emplace_back(at, static_cast<int>(slot));
                if (seen.insert(child).second) open.push_back(child);
            }
        }

        std::map<std::string, unsigned> slotsNamed;
        const auto slots = reader.Children(slotNode);
        // The champion's own children too: Imani's flame cannon is one the jump gate names.
        for (std::size_t slot = 0; slot < slots.size() && slot < static_cast<std::size_t>(HandGates::Children); ++slot) {
            if (slots[slot].index < 0) continue;
            const unsigned off = HandGates::Bit(static_cast<TreeSlot>(slot)), on = HandGates::Toggled(static_cast<TreeSlot>(slot));
            if (reader.FindNode(slots[slot].index, "tganimnodeaimoffset") >= 0) gates.leads |= off;
            // A name stands for the slot with the toggles off under a toggle's switched-off branches, with them on under its
            // switched-on ones, and for both outside any toggle. The idle slot plays whenever no other does, so there a name
            // stands for the toggled stance only under a switched-on branch, and for a posture's own under one but the
            // default's. What another slot plays in such a posture is that posture's.
            const bool idleSlot = slot == static_cast<std::size_t>(TreeSlot::Idle);
            struct Reached {
                int node = -1;
                unsigned bits = 0;
                bool switchedOn = false;
                auto operator<=>(const Reached&) const = default;
            };

            std::set<Reached> walked;
            std::vector<Reached> under{{slots[slot].index, off | on, false}};
            while (!under.empty()) {
                const Reached at = under.back();
                under.pop_back();
                const auto* node = file.At(at.node);
                if (!node || !walked.insert(at).second) continue;
                if (const std::string name = file.NameIn(Field(node->properties, "nodename")); !name.empty() && name != "none" && (!idleSlot || at.switchedOn)) slotsNamed[name] |= at.bits;
                const bool toggles = node->className == "tganimnodetogglewithtransition", postures = node->className == "tganimblendbyposture";
                for (const auto& child : ChildrenOf(file, node)) {
                    if (child.index < 0) continue;
                    if (postures && child.name != "default") {
                        if (idleSlot) under.push_back({child.index, HandGates::Postured, true});
                        continue;
                    }
                    const bool intoOn = toggles && (child.name == "active" || child.name == "inactivetoactive");
                    const unsigned bits = !toggles ? at.bits : at.bits & (intoOn ? on : off);
                    if (bits) under.push_back({child.index, bits, at.switchedOn || intoOn});
                }
            }
        }

        const auto bitsOf = [&slotsNamed](const std::string& name) {
            const auto found = slotsNamed.find(name);
            return found == slotsNamed.end() ? 0u : found->second;
        };

        // The gates above an additive with the child each turns to, innermost first.
        using GatesTo = std::vector<std::pair<ChampionMoves::SlotGate, int>>;
        const auto gatesAbove = [&](int additive, bool* fallStills) {
            GatesTo above;
            bool overPhysics = false;
            int at = additive;
            for (int step = 0; step < Deepest; ++step) {
                const auto up = parents.find(at);
                if (up == parents.end() || up->second.empty()) break;
                const auto [parent, slot] = up->second.front();
                const auto* node = file.At(parent);
                if (!node) break;
                const auto childOf = [&](int child) {
                    const auto children = reader.Children(parent);
                    return child >= 0 && static_cast<std::size_t>(child) < children.size() ? children[static_cast<std::size_t>(child)].index : -1;
                };
                if (node->className == "tganimblendbynodename") {
                    std::map<int, unsigned> byChild;
                    file.ForEachStruct(Field(node->properties, "m_nodenametochildindex"), [&](const Members& entry) {
                        if (const int child = IntegerIn(Field(entry, "childindex"), 0); child != slot) byChild[child] |= bitsOf(file.NameIn(Field(entry, "nodename")));
                    });
                    constexpr float ClassDefault = 0.15f;
                    const BlendTimes times(file, *node, ClassDefault);
                    const bool anew = FlagIn(Field(node->properties, "bplayactivechild"), true);
                    for (const auto& [child, bits] : byChild)
                        if (bits) above.emplace_back(ChampionMoves::SlotGate{bits, true, times.Between(slot, child), times.Between(child, slot), anew, overPhysics}, childOf(child));
                } else if (node->className == "tganimblendperbone" && slot == 0 && FlagIn(Field(node->properties, "m_bsetstrengthfromanimnode"), false)) {
                    unsigned bits = 0;
                    for (const auto& name : file.NamesIn(Field(node->properties, "m_strengthanimnodenamelist")))
                        bits |= bitsOf(name);
                    if (bits) above.emplace_back(ChampionMoves::SlotGate{bits}, childOf(1));
                } else if (fallStills && node->className.find("blendbyphysics") != std::string::npos) {
                    overPhysics = true;
                    // The children's EPhysics, which the file keeps by name. Any without a child of its own takes the first.
                    auto kinds = file.NamesIn(Field(node->properties, "m_physicschildren"));
                    for (auto& kind : kinds)
                        kind = Lower(kind);
                    const auto childFor = [&kinds](std::string_view kind) {
                        const auto found = std::find(kinds.begin(), kinds.end(), kind);
                        return found == kinds.end() ? 0 : static_cast<int>(found - kinds.begin());
                    };
                    if (static_cast<std::size_t>(slot) < kinds.size() && kinds[static_cast<std::size_t>(slot)] == "phys_walking") {
                        *fallStills = childFor("phys_falling") != slot;
                        gates.dashStillsRun = childFor("phys_charging") != slot;
                    }
                    // Its class's DefaultBlendTime where the node keeps none: TgAnimNodeBlendByPhysics's own 0.2, or
                    // TgAnimNodeBlendList's 0.25 for a TgAnimBlendByPhysics.
                    const float classDefault = node->className == "tganimnodeblendbyphysics" ? 0.2f : BlendListDefaultTime;
                    if (*fallStills) {
                        gates.fallBlend = NumberIn(Field(node->properties, "defaultblendtime"), classDefault);
                        gates.groundAnew = FlagIn(Field(node->properties, "bplayactivechild"), false);
                    }
                } else if (fallStills && node->className == "tganimnodetogglewithtransition") {
                    gates.toggleAnew = FlagIn(Field(node->properties, "bplayactivechild"), false);
                }
                at = parent;
            }
            return above;
        };

        for (const int index : file.Inside(tree.index, "tganimnodeblendanimsbydirection")) {
            std::string first;
            file.ForEachStruct(Field(file.At(index)->properties, "anims"), [&](const Members& anim) {
                if (first.empty()) first = file.NameIn(Field(anim, "animname"));
            });
            if (!first.starts_with("add_run")) continue;
            for (const auto& gate : gatesAbove(index, &gates.fallStillsRun) | std::views::keys)
                gates.overRun.push_back(gate);
            gates.read = true;
            break;
        }

        const auto fallClip = [&](int fall, std::string_view name) {
            const auto children = ChildrenOf(file, file.At(fall));
            const auto found = std::find_if(children.begin(), children.end(), [name](const TreeChild& child) { return child.name == name && child.index >= 0; });
            return found == children.end() ? std::string() : reader.FirstClip(found->index).first;
        };

        GatesTo jumpGates;
        for (const int index : file.Inside(tree.index, "tganimblendbyfall")) {
            if (!fallClip(index, "up").starts_with("add_jump")) continue;
            jumpGates = gatesAbove(index, nullptr);
            break;
        }

        // A gate's other child that holds a jump additive of its own plays it, and one that holds none stills the jump.
        for (const auto& [gate, child] : jumpGates) {
            ChampionMoves::JumpSwapNames swap{gate};
            const int fall = child >= 0 ? reader.FindNode(child, "tganimblendbyfall") : -1;
            if (const std::string up = fall >= 0 ? fallClip(fall, "up") : std::string(); up.starts_with("add_") && fallClip(fall, "uploop") != fallClip(fall, "none")) {
                swap.up = up;
                swap.upLoop = fallClip(fall, "uploop");
                swap.down = fallClip(fall, "down");
                swap.land = fallClip(fall, "land");
                swap.still = fallClip(fall, "none");
                swap.blends = FallBlendsOf(file, *file.At(fall));
                swap.jumpsOnly = FlagIn(Field(file.At(fall)->properties, "m_bjumponly"), false);
            }
            jumpSwaps.push_back(std::move(swap));
        }
        return gates;
    }

    // The blend times of the fall node that holds a first-person tree's jump additive.
    ChampionMoves::FallBlends ReadFallBlends(PackageFile& file, const Found& tree, TreeReader& reader) {
        for (const int index : file.Inside(tree.index, "tganimblendbyfall")) {
            const auto children = ChildrenOf(file, file.At(index));
            const auto up = std::find_if(children.begin(), children.end(), [](const TreeChild& child) { return child.name == "up"; });
            if (up != children.end() && up->index >= 0 && reader.FirstClip(up->index).first.starts_with("add_jump")) return FallBlendsOf(file, *file.At(index));
        }
        return {};
    }

    // The blend times of the fall node a third-person tree's stance jumps with: the one under the idle slot, else the first
    // that plays whole jump clips, as where an outer fall node holds the slot nodes (Jenos's). A tree's such nodes keep
    // nearly the same times.
    ChampionMoves::FallBlends ReadStanceFallBlends(PackageFile& file, const Found& tree, TreeReader& reader, int idle) {
        if (const int fall = reader.StanceFall(idle); fall >= 0) return FallBlendsOf(file, *file.At(fall));
        for (const int index : file.Inside(tree.index, "tganimblendbyfall")) {
            const std::string up = reader.FallClip(index, "uploop");
            if (!up.empty() && !up.starts_with("add_") && up != reader.FallClip(index, "none")) return FallBlendsOf(file, *file.At(index));
        }
        return {};
    }

    // An aim node's first profile, the bones it turns or moves: the engine's offsets in the exported clips' axes, which swap
    // the engine's y and z, so a turn's axis flips with them, and count in metres. The engine writes profiles untagged: a
    // name and two ranges, then for each bone its name and nine offsets of a quaternion and a translation, left to right
    // and up to down within each. Empty for one that doesn't read through.
    ChampionMoves::AimNames ReadAimProfile(const PackageFile& file, const PackageFile::Object& node) {
        constexpr float UnitsPerMetre = 100;
        constexpr float StillTurn = 1e-6f;
        constexpr float StillMove = 0.001f;
        constexpr std::size_t Name = 8, Ranges = 16, MostBones = 512;
        struct Offset {
            float turn[4];
            float move[3];
        };

        const auto* profiles = Field(node.properties, "profiles");
        if (!profiles) return {};
        GamePackage::Reader reader(profiles->value);
        if (reader.ReadSize() < 1) return {};
        reader.Skip(Name + Ranges);
        const std::size_t count = reader.ReadSize();
        ChampionMoves::AimNames bones;
        for (std::size_t each = 0; each < count && count <= MostBones && !reader.Failed(); ++each) {
            ChampionMoves::AimBoneName bone{file.Package().ReadName(reader), {}};
            bool used = false;
            for (auto& [turn, move] : bone.offsets.offsets) {
                const auto engine = reader.Read<Offset>();
                const float length = std::sqrt(engine.turn[0] * engine.turn[0] + engine.turn[1] * engine.turn[1] + engine.turn[2] * engine.turn[2] + engine.turn[3] * engine.turn[3]);
                if (length > 0.5f) turn = {-engine.turn[0] / length, -engine.turn[2] / length, -engine.turn[1] / length, engine.turn[3] / length};
                move = {engine.move[0] / UnitsPerMetre, engine.move[2] / UnitsPerMetre, engine.move[1] / UnitsPerMetre};
                used = used || std::abs(turn[3]) < 1 - StillTurn || std::abs(move[0]) > StillMove || std::abs(move[1]) > StillMove || std::abs(move[2]) > StillMove;
            }
            if (used && !bone.bone.empty()) bones.push_back(std::move(bone));
        }
        return reader.Failed() ? ChampionMoves::AimNames{} : bones;
    }

    // The clips under the nodes that turn a tree's blend by node name from its aim node to the same branch without one, each
    // with that aim node's name.
    std::map<std::string, std::string> ReadAimless(PackageFile& file, const Found& tree) {
        std::map<std::string, std::string> skipped;
        for (const int index : file.Inside(tree.index, "tganimblendbynodename")) {
            const auto* node = file.At(index);
            const auto children = ChildrenOf(file, node);
            const auto aims = [&](std::size_t child) {
                const auto* object = child < children.size() ? file.At(children[child].index) : nullptr;
                return object && object->className == "tganimnodeaimoffset";
            };
            if (!aims(0)) continue;
            const std::string aim = file.NameIn(Field(file.At(children[0].index)->properties, "nodename"));
            file.ForEachStruct(Field(node->properties, "m_nodenametochildindex"), [&](const Members& entry) {
                if (const int child = IntegerIn(Field(entry, "childindex"), 0); child > 0 && !aims(static_cast<std::size_t>(child))) skipped.emplace(file.NameIn(Field(entry, "nodename")), aim);
            });
        }

        const auto names = std::views::keys(skipped);
        std::map<std::string, std::string> aimless;
        for (const auto& [name, clips] : ReadNodeClips(file, tree, {names.begin(), names.end()}))
            for (const std::string& clip : clips)
                aimless.emplace(clip, skipped.at(name));
        return aimless;
    }

    // Whether a blend by bones puts its target over the spine or an arm, and not just over legs, a cape or hair.
    bool OverUpperBody(const PackageFile& file, const PackageFile::Object& blend) {
        const auto bones = file.NamesIn(Field(blend.properties, "branchstartbonename"));
        return std::any_of(bones.begin(), bones.end(), [](const std::string& bone) {
            const std::string name = Lower(bone);
            return name.starts_with("spine") || name.ends_with("clavicle") || name.ends_with("upperarm") || name.find("root") != std::string::npos;
        });
    }

    // The tree's aim offsets and the one each clip plays through, that of the aim node above it. A clip has several ways through
    // the tree: first counts the one with every toggle off, as a toggle's side may hold the usual clips under aim nodes of its
    // own, and of a blend by bones the target, which the upper body shows. Last counts what never shows there.
    void ReadClipAims(PackageFile& file, const Found& tree, ChampionMoves::TreeSlots& slots) {
        const auto aimOf = [&](const PackageFile::Object& node) {
            ChampionMoves::AimNames profile = ReadAimProfile(file, node);
            if (profile.empty()) return -1;
            const auto known = std::find(slots.aims.begin(), slots.aims.end(), profile);
            const int number = static_cast<int>(known - slots.aims.begin());
            if (known == slots.aims.end()) slots.aims.push_back(std::move(profile));
            return number;
        };
        const auto reachesOf = [&](const std::string& name) {
            std::uint32_t reaches = 0;
            for (std::size_t each = 0; each < slots.reaches.size(); ++each)
                if (std::ranges::find(slots.reaches[each].nodes, name) != slots.reaches[each].nodes.end()) reaches |= 1u << each;
            return reaches;
        };

        std::map<std::string, ChampionMoves::ClipAim> elsewhere;
        for (const std::string_view state : {"inactive", "active", "inactivetoactive", "activetoinactive"}) {
            std::map<std::string, ChampionMoves::ClipAim> found;
            std::set<std::tuple<int, int, std::uint32_t, bool>> passed;
            const auto walk = [&](const auto& self, int index, ChampionMoves::ClipAim aim, bool upper) -> void {
                const auto* node = file.At(index);
                if (!node || !passed.emplace(index, aim.aim, aim.reaches, upper).second) return;
                if (node->className == "tganimnodeaimoffset") aim.aim = aimOf(*node);
                aim.reaches |= reachesOf(file.NameIn(Field(node->properties, "nodename")));

                const auto take = [&](const std::string& clip) {
                    if (!clip.empty() && clip != "none") (upper ? found : elsewhere).try_emplace(clip, aim);
                };
                take(file.NameIn(Field(node->properties, "animseqname")));
                if (node->className == "tganimnodeblendanimsbydirection") {
                    const DirectionClips clips = DirectionClipsOf(file, *node);
                    take(clips.standing);
                    for (const std::string& clip : clips.run)
                        take(clip);
                }

                auto children = ChildrenOf(file, node);
                const bool toggle = node->className.find("togglewithtransition") != std::string::npos;
                const bool bones = node->className == "tganimblendperbone", over = bones && OverUpperBody(file, *node);
                if (over) std::reverse(children.begin(), children.end());
                for (const TreeChild& child : children)
                    if (!toggle || child.name == state) self(self, child.index, aim, upper && (!bones || over || child.name != "target"));
            };
            walk(walk, tree.index, {}, true);
            // One without an aim may only be the legs under a clip of this state.
            for (const auto& [clip, aim] : found)
                if (const auto [known, added] = slots.clipAims.try_emplace(clip, aim); !added && known->second.aim < 0) known->second = aim;
        }
        slots.clipAims.merge(elsewhere);
        for (const auto& [clip, skipped] : ReadAimless(file, tree)) {
            auto& [aim, reaches] = slots.clipAims[clip];
            aim = -1;
            reaches &= ~reachesOf(skipped);
        }
    }

    std::vector<ChampionMoves::ReachNames> ReadReaches(PackageFile& file, const Found& tree, const Outfit& worn) {
        constexpr float UnitsPerMetre = 100;
        // USkelControl_CCD_IK's own.
        constexpr int ClassJoints = 2, ClassTurnsEach = 3;
        constexpr float ClassPrecision = 0.1f, ClassMostTurn = 0.4f;
        std::vector<ChampionMoves::ReachNames> reaches;
        ForEachControl(file, tree, worn, [&](const std::string& joint, const PackageFile::Object& control) {
            const auto& properties = control.properties;
            if (control.className != "skelcontrol_ccd_ik" || file.NameIn(Field(properties, "effectorlocationspace")) != "bcs_otherbonespace" || !FlagIn(Field(properties, "bsetstrengthfromanimnode"), false)) return;
            ChampionMoves::ReachNames reach{joint, file.NameIn(Field(properties, "effectorspacebonename"))};
            const auto offset = VectorIn(Field(properties, "effectorlocation"));
            reach.how.offset = {offset[0] / UnitsPerMetre, offset[2] / UnitsPerMetre, offset[1] / UnitsPerMetre};
            reach.how.joints = IntegerIn(Field(properties, "numbones"), ClassJoints);
            if (reach.how.joints < 2 || reach.how.joints > ChampionModel::Reach::MostJoints) return;
            // The engine takes one step more than the most it allows, and measures the square of a distance against the precision.
            reach.how.steps = IntegerIn(Field(properties, "maxperboneiterations"), ClassTurnsEach) * (reach.how.joints - 1) + 1;
            const float precision = NumberIn(Field(properties, "precision"), ClassPrecision);
            reach.how.close = precision / (UnitsPerMetre * UnitsPerMetre);
            reach.how.slack = precision / UnitsPerMetre;
            reach.how.mostTurn = NumberIn(Field(properties, "maxanglesteps"), ClassMostTurn);
            reach.how.fromTop = FlagIn(Field(properties, "bstartfromtail"), false);
            reach.inverted = FlagIn(Field(properties, "binvertstrengthfromanimnode"), false);
            reach.nodes = file.NamesIn(Field(properties, "strengthanimnodenamelist"));
            reaches.push_back(std::move(reach));
        });
        return reaches;
    }

    // The PHYS_Custom child of the tree's physics node (TgAnimNodeBlendByPhysics keeps its children's EPhysics by name),
    // and an ability node's firing side under it.
    std::pair<std::string, std::string> ReadClimb(PackageFile& file, TreeReader& reader, int tree) {
        for (const int index : file.Inside(tree, "blendbyphysics")) {
            const auto kinds = file.NamesIn(Field(file.At(index)->properties, "m_physicschildren"));
            const auto custom = std::find_if(kinds.begin(), kinds.end(), [](const std::string& kind) { return Lower(kind) == "phys_custom"; });
            const auto children = reader.Children(index);
            const auto at = static_cast<std::size_t>(custom - kinds.begin());
            if (custom == kinds.end() || at >= children.size() || children[at].index < 0) continue;
            const int climb = children[at].index;
            std::pair<std::string, std::string> clips{reader.FirstClip(climb).first, {}};
            if (const auto* node = file.At(climb); node && node->className.find("blendbyability") != std::string::npos)
                for (const auto& side : reader.Children(climb))
                    if (side.name == "firing") clips.second = reader.FirstClip(side.index).first;
            if (!clips.first.empty()) return clips;
        }
        return {};
    }

    // The flying children of the tree's booster nodes that stand in for the idle slot's clips: a loop for standing and
    // a direction node for running. The node's own default looks back a second (Default__TgAnimNodeBlendByDrogozFlying).
    void ReadFlying(PackageFile& file, TreeReader& reader, int tree, ChampionMoves::TreeSlots& slots) {
        constexpr float DefaultWindow = 1;
        for (const int index : file.Inside(tree, "blendbydrogozflying")) {
            const auto* booster = file.At(index);
            for (const auto& child : reader.Children(index)) {
                const auto* node = child.name == "flying" && child.index >= 0 ? file.At(child.index) : nullptr;
                if (!node) continue;
                const bool runs = node->className == "tganimnodeblendanimsbydirection";
                if (!runs && node->className.find("sequence") == std::string::npos) continue;
                if (runs && slots.flying.run[0].empty()) slots.flying.run = DirectionClipsOf(file, *node).run;
                if (!runs && slots.flying.idle.empty()) slots.flying.idle = reader.FirstClip(child.index).first;
                slots.flyingWindow = NumberIn(Field(booster->properties, "m_fboosterrelevancywindow"), DefaultWindow);
                slots.flyingBlend = NumberIn(Field(booster->properties, "defaultblendtime"), 0);
            }
        }
    }

    void ReadGlide(PackageFile& file, TreeReader& reader, int tree, ChampionMoves::TreeSlots& slots) {
        for (const int index : file.Inside(tree, "blendbyslowfall"))
            for (const auto& child : reader.Children(index)) {
                if (child.name != "slowfall" || child.index < 0) continue;
                slots.glide = reader.FirstClip(child.index).first;
                slots.glideBlend = NumberIn(Field(file.At(index)->properties, "defaultblendtime"), BlendListDefaultTime);
            }
    }

    // The tree's control that rolls a joint as the pawn travels (TgSkelCon_YagorathSpinner), with the clips of the nodes
    // its strength follows (StrengthAnimNodeNameList). No joint for a tree without one.
    ChampionMoves::RollNames ReadRoll(PackageFile& file, const Found& tree) {
        ChampionMoves::RollNames roll;
        std::vector<std::string> nodeNames;
        ForEachControl(file, tree, {}, [&](const std::string& joint, const PackageFile::Object& control) {
            if (!roll.joint.empty() || control.className != "tgskelcon_yagorathspinner") return;
            roll.joint = joint;
            roll.axis = VectorIn(Field(control.properties, "m_vaxis"));
            roll.degreesPerSecond = NumberIn(Field(control.properties, "m_fdegreespersecond"), 180);
            nodeNames = file.NamesIn(Field(control.properties, "strengthanimnodenamelist"));
        });

        for (const int index : roll.joint.empty() ? std::vector<int>{} : file.Inside(tree.index, "anim")) {
            const auto* node = file.At(index);
            if (!node || std::find(nodeNames.begin(), nodeNames.end(), file.NameIn(Field(node->properties, "nodename"))) == nodeNames.end()) continue;
            if (std::string clip = file.NameIn(Field(node->properties, "animseqname")); !clip.empty() && clip != "none") roll.clips.push_back(std::move(clip));
        }
        return roll;
    }

    // A turn in place node (TgAnimTurnInPlace) with what its player node (TgAnimTurnInPlace_Player) plays for each of its
    // transitions, the first down the usual branches where a stance picks one (Strix's rifle, pistol and scope).
    ChampionMoves::TurnNames TurnOf(PackageFile& file, TreeReader& reader, int index) {
        constexpr float DegreesPerUnit = 360.0f / 65536;
        // The class's own, where a node keeps none.
        constexpr std::pair<float, std::string_view> ClassTransitions[] = {{16384, "rt_90"}, {32768, "rt_180"}, {-16384, "lt_90"}, {-32768, "lt_180"}};
        const auto& properties = file.At(index)->properties;
        std::map<std::string, std::string> clipOf;
        for (const auto& child : reader.Children(index)) {
            const int found = child.name == "turntransition" && child.index >= 0 ? reader.FindNode(child.index, "tganimturninplace_player") : -1;
            if (const auto* player = found >= 0 ? file.At(found) : nullptr) file.ForEachStruct(Field(player->properties, "tip_transitions"), [&](const Members& each) { clipOf[Lower(file.NameIn(Field(each, "transname")))] = file.NameIn(Field(each, "animname")); });
        }

        ChampionMoves::TurnNames turn;
        const auto take = [&](float units, const std::string& name) {
            if (const auto clip = clipOf.find(Lower(name)); clip != clipOf.end() && units != 0) turn.transitions.push_back({units * DegreesPerUnit, clip->second});
        };
        if (const auto* own = Field(properties, "rottransitions"))
            file.ForEachStruct(own, [&](const Members& each) { take(NumberIn(Field(each, "rotationoffset"), 0), file.NameIn(Field(each, "transname"))); });
        else
            for (const auto& [units, name] : ClassTransitions)
                take(units, std::string(name));
        turn.threshold = NumberIn(Field(properties, "transitionthresholdangle"), 4096) * DegreesPerUnit;
        turn.blend = NumberIn(Field(properties, "transitionblendtime"), turn.blend);
        turn.switchShare = FlagIn(Field(properties, "m_bcanchoosenewtransition"), true) ? NumberIn(Field(properties, "m_fchoosenewtransitionpercent"), turn.switchShare) : 0;
        return turn;
    }

    // None for a tree without such a node, or whose node never turns the legs (Seven's).
    ChampionMoves::TurnNames ReadTurnInPlace(PackageFile& file, const Found& tree, TreeReader& reader) {
        for (const int index : file.Inside(tree.index, "tganimturninplace")) {
            const auto* node = file.At(index);
            if (!node || node->className != "tganimturninplace") continue;
            if (FlagIn(Field(node->properties, "m_bdisableallturning"), false) || FlagIn(Field(node->properties, "m_bdisablerotation"), false)) return {};
            if (auto turn = TurnOf(file, reader, index); turn.Any()) return turn;
        }
        return {};
    }

    // The one for out of combat, where the tree has one for each (TgAnimNodeBlendByCombat): Vora's.
    ChampionMoves::TurnNames ReadCalmTurn(PackageFile& file, const Found& tree, TreeReader& reader) {
        for (const int index : file.Inside(tree.index, "tganimnodeblendbycombat"))
            for (const auto& child : reader.Children(index))
                if (const auto* node = file.At(child.index); node && child.name == "noncombat" && node->className == "tganimturninplace") return TurnOf(file, reader, child.index);
        return {};
    }

    // None for a control that never does anything.
    std::optional<ChampionMoves::ControlStrengthNames> StrengthOf(PackageFile& file, const Found& tree, const Members& properties) {
        ChampionMoves::ControlStrengthNames strength;
        strength.byClips = FlagIn(Field(properties, "bsetstrengthfromanimnode"), false);
        if (!strength.byClips) {
            strength.most = NumberIn(Field(properties, "controlstrength"), 1);
            return strength.most > 0 ? std::optional(strength) : std::nullopt;
        }
        strength.inverted = FlagIn(Field(properties, "binvertstrengthfromanimnode"), false);
        const auto nodes = file.NamesIn(Field(properties, "strengthanimnodenamelist"));
        for (const auto& [node, clips] : ReadNodeClips(file, tree, {nodes.begin(), nodes.end()}))
            strength.clips.insert(strength.clips.end(), clips.begin(), clips.end());
        return strength.inverted || !strength.clips.empty() ? std::optional(strength) : std::nullopt;
    }

    // The tree's spinner controls in their joints' own frames: one the package has spinning turns all along, as do Jenos's
    // rings and Seris's orb, and Raum's and Ruckus's barrels while their weapon fires. A plain one standing still is kept,
    // with its name, for a device form that spins it as it fires.
    std::vector<ChampionMoves::SpinnerNames> ReadSpinners(PackageFile& file, const Found& tree, const Outfit& worn) {
        // TgSkelCon_Spinner's own default, and TgSkelCon_ClockworkSpinner's.
        constexpr float ClassDegreesPerSecond = 180;
        constexpr float ClassTurning = 10, ClassResting = 1;
        constexpr unsigned WeaponSlot = 1;
        std::vector<ChampionMoves::SpinnerNames> spinners;
        ForEachControl(file, tree, worn, [&](const std::string& joint, const PackageFile::Object& control) {
            const auto& properties = control.properties;
            const bool barrels = control.className == "tgskelcon_raumspinner" || control.className == "tgskelcon_ruckusspinner";
            const bool plain = control.className == "tgskelcon_spinner";
            const bool astro = control.className == "tgskelcon_astrospinner";
            const bool clockwork = control.className == "tgskelcon_clockworkspinner";
            const std::string frame = file.NameIn(Field(properties, "bonerotationspace"));
            if ((!barrels && !plain && !astro && !clockwork) || (frame != "bcs_bonespace" && !(clockwork && frame.empty()))) return;
            auto strength = StrengthOf(file, tree, properties);
            if (!strength) return;

            ChampionMoves::SpinnerNames spinner;
            spinner.joint = joint;
            spinner.name = Lower(file.NameIn(Field(properties, "controlname")));
            spinner.strength = std::move(*strength);
            if (clockwork) {
                const std::string axis = file.NameIn(Field(properties, "rotationaxis"));
                spinner.axis[axis == "axis_x" ? 0 : axis == "axis_y" ? 1 : 2] = 1;
                spinner.turning = NumberIn(Field(properties, "m_finterptime"), ClassTurning);
                spinner.resting = NumberIn(Field(properties, "m_fpausetime"), ClassResting);
                if (spinner.turning <= 0) return;
                spinner.degreesPerSecond = NumberIn(Field(properties, "m_finterprotation"), 0) / spinner.turning;
                spinner.spinning = true;
                spinners.push_back(std::move(spinner));
                return;
            }
            spinner.axis = VectorIn(Field(properties, "m_vaxis"));
            if (const float length = std::hypot(spinner.axis[0], spinner.axis[1], spinner.axis[2]); length > 0)
                for (float& part : spinner.axis)
                    part /= length;
            spinner.degreesPerSecond = NumberIn(Field(properties, "m_fdegreespersecond"), ClassDegreesPerSecond);
            spinner.spinning = astro || (plain && FlagIn(Field(properties, "m_bisspinning"), false));
            spinner.firingEquips = barrels ? 1u << WeaponSlot : 0;
            spinner.spinUp = NumberIn(Field(properties, "m_fspinuptime"), 0);
            spinner.spinDown = NumberIn(Field(properties, "m_fspindowntime"), 0);
            spinners.push_back(std::move(spinner));
        });
        return spinners;
    }

    std::vector<ChampionMoves::SwayNames> ReadSways(PackageFile& file, const Found& tree, const Outfit& worn) {
        // TgSkelCon_OscillateRotation's own axis, which _OscillateTranslation shares.
        constexpr std::array<float, 3> ClassAxis{0, 0, 1};
        std::vector<ChampionMoves::SwayNames> sways;
        ForEachControl(file, tree, worn, [&](const std::string& joint, const PackageFile::Object& control) {
            const bool turns = control.className == "tgskelcon_oscillaterotation";
            if (!turns && control.className != "tgskelcon_oscillatetranslation") return;
            const auto& properties = control.properties;
            const auto* axis = Field(properties, "oscillationaxis");
            const auto strength = StrengthOf(file, tree, properties);
            ChampionMoves::SwayNames sway{joint, {}, turns, axis ? VectorIn(axis) : ClassAxis, NumberIn(Field(properties, "oscillationfrequency"), 1)};
            const float length = std::hypot(sway.reach[0], sway.reach[1], sway.reach[2]);
            if (!strength || length <= 0) return;
            sway.strength = *strength;
            for (float& part : sway.reach)
                part *= NumberIn(Field(properties, "oscillationamplitude"), 1) / (turns ? length : 1);
            if (file.NameIn(Field(properties, "oscillationaxisspace")) == "bcs_otherbonespace") sway.frame = file.NameIn(Field(properties, "oscillationaxisspacebonename"));
            sways.push_back(std::move(sway));
        });
        return sways;
    }

    std::vector<ChampionMoves::LockNames> ReadLocks(PackageFile& file, const Found& tree, const Outfit& worn) {
        std::vector<ChampionMoves::LockNames> locks;
        ForEachControl(file, tree, worn, [&](const std::string& joint, const PackageFile::Object& control) {
            if (control.className != "skelcontrolsinglebone" && control.className != "tgskelcontrolsinglebone") return;
            const auto& properties = control.properties;
            const auto takenFrom = [&](const char* applies, const char* adds, const char* space, const char* bone) {
                const bool taken = FlagIn(Field(properties, applies), false) && !FlagIn(Field(properties, adds), false) && file.NameIn(Field(properties, space)) == "bcs_otherbonespace";
                return taken ? file.NameIn(Field(properties, bone)) : std::string();
            };
            const std::string target = takenFrom("bapplyrotation", "baddrotation", "bonerotationspace", "rotationspacebonename");
            // One that stands beside the other is only ever set by a device's form.
            if (target.empty() || Field(properties, "bonetranslation") || Field(properties, "bonerotation")) return;
            const auto strength = StrengthOf(file, tree, properties);
            if (!strength) return;
            const bool turnsOnly = takenFrom("bapplytranslation", "baddtranslation", "bonetranslationspace", "translationspacebonename") != target;
            const float snapsAt = FlagIn(Field(properties, "snapstrengthfromanimnodes"), false) ? NumberIn(Field(properties, "snapstrengththreshold"), 0) : 0;
            locks.push_back({joint, target, turnsOnly, snapsAt, *strength});
        });
        return locks;
    }

    ChampionMoves::Barrels<std::string> ReadBarrels(PackageFile& file, const Found& tree, const Outfit& worn) {
        static constexpr std::array<std::string_view, 4> Order = {"rt_upperpistonbarrels", "lt_lowerpistonbarrels", "rt_lowerpistonbarrels", "lt_upperpistonbarrels"};
        ChampionMoves::Barrels<std::string> barrels;
        ForEachControl(file, tree, worn, [&](const std::string& joint, const PackageFile::Object& control) {
            if (control.className != "tgskelcontrolsinglebone_pistonbarrel") return;
            const auto named = std::ranges::find(Order, Lower(file.NameIn(Field(control.properties, "controlname"))));
            if (named != Order.end()) barrels[static_cast<std::size_t>(named - Order.begin())].push_back(joint);
        });
        return barrels;
    }

    // The clips under a node that stand in the way of a body that just stands go to `usual`, and those a blend over some
    // joints loops there to `loops`.
    void CollectPartLoops(PackageFile& file, int index, std::set<int>& seen, std::set<std::string>& usual, std::vector<ChampionMoves::PartLoopNames>& loops) {
        const auto* node = file.At(index);
        if (!node || !seen.insert(index).second) return;
        const auto isClip = [](const PackageFile::Object* each) { return each && each->className.ends_with("animnodesequence"); };
        const auto clipOf = [&file](const PackageFile::Object& each) { return file.NameIn(Field(each.properties, "animseqname")); };
        if (isClip(node)) {
            usual.insert(clipOf(*node));
            return;
        }

        const std::string_view type = node->className;
        const auto is = [type](std::string_view word) { return type.find(word) != std::string_view::npos; };
        // The one child a node like that plays then, by how its name starts. Any other plays all of its own.
        const std::string_view only = is("paladinscharacter") ? "idle" : is("blendbyposture") ? "default" : is("togglewithtransition") ? "inactive" : is("blendbyspeed") ? "child1" : "";
        const auto joints = is("blendperbone") ? file.NamesIn(Field(node->properties, "branchstartbonename")) : std::vector<std::string>{};
        for (const auto& child : ChildrenOf(file, node)) {
            if (!child.name.starts_with(only) || child.name == "inactivetoactive" || child.name == "turntransition" || child.name == "additive anim input") continue;
            const auto* played = file.At(child.index);
            if (child.name != "target" || joints.empty() || !isClip(played) || !FlagIn(Field(played->properties, "blooping"), false)) {
                CollectPartLoops(file, child.index, seen, usual, loops);
                continue;
            }
            for (const std::string& joint : joints)
                if (std::ranges::none_of(loops, [&](const auto& loop) { return loop.joint == joint; })) loops.push_back({clipOf(*played), joint, NumberIn(Field(played->properties, "rate"), 1)});
        }
    }

    std::vector<ChampionMoves::PartLoopNames> ReadPartLoops(PackageFile& file, const Found& tree) {
        std::set<int> seen;
        std::set<std::string> usual;
        std::vector<ChampionMoves::PartLoopNames> loops;
        CollectPartLoops(file, tree.index, seen, usual, loops);
        std::erase_if(loops, [&usual](const auto& loop) { return usual.contains(loop.clip); });
        return loops;
    }

    // Of several nodes that play one clip the first counts, as for the gaits. Whatever fits a clip to a time sets the rate
    // of the node, which then only holds what the package was saved with.
    void CollectRates(PackageFile& file, int index, std::set<int>& seen, std::map<std::string, float>& rates) {
        const auto* node = file.At(index);
        if (!node || node->className == "tganimnodefittoduration" || node->className == "tganimblendbyprogressivereload" || !seen.insert(index).second) return;
        if (node->className.ends_with("animnodesequence")) rates.try_emplace(file.NameIn(Field(node->properties, "animseqname")), NumberIn(Field(node->properties, "rate"), 1));
        for (const auto& child : ChildrenOf(file, node))
            CollectRates(file, child.index, seen, rates);
    }

    std::map<std::string, float> ReadRates(PackageFile& file, const Found& tree) {
        std::set<int> seen;
        std::map<std::string, float> rates;
        CollectRates(file, tree.index, seen, rates);
        std::erase_if(rates, [](const auto& each) { return each.second == 1 || each.second <= 0; });
        return rates;
    }

    // What a champion's own device-slot node draws the weapon with after an ability (its OnRetrieve).
    struct OwnDrawRule {
        std::string_view nodeClass;
        ChampionMoves::TreeSlot child;
        int ability; // As AbilityChains.
        ChampionMoves::DrawnAfter after = ChampionMoves::DrawnAfter::Use;
    };

    constexpr std::array OwnDrawRules = {
        OwnDrawRule{"tganimblendbypaladinscharacter_azaan", static_cast<ChampionMoves::TreeSlot>(11), 2},
        OwnDrawRule{"tganimblendbypaladinscharacter_azaan", static_cast<ChampionMoves::TreeSlot>(12), 3},
        OwnDrawRule{"tganimblendbypaladinscharacter_flak", static_cast<ChampionMoves::TreeSlot>(11), 2, ChampionMoves::DrawnAfter::Hit},
        OwnDrawRule{"tganimblendbypaladinscharacter_darklord", static_cast<ChampionMoves::TreeSlot>(14), 3, ChampionMoves::DrawnAfter::Kill},
        OwnDrawRule{"tganimblendbypaladinscharacter_drogoz", ChampionMoves::TreeSlot::Ultimate, 3},
        OwnDrawRule{"tganimblendbypaladinscharacter_barriertank", ChampionMoves::TreeSlot::Ultimate, 3},
    };

    std::vector<ChampionMoves::HitReactionNames> ReadHitReactions(PackageFile& file, const Found& tree) {
        constexpr float DegreesPerUnit = 360.0f / 65536;
        // TgSkelCon_HitReaction's own default.
        constexpr float ClassSeconds = 0.33f;
        // By ChampionMoves::HitFrom.
        constexpr std::array<std::string_view, 4> Sides{"m_recoilfromfront", "m_recoilfromback", "m_recoilfromleft", "m_recoilfromright"};
        const auto wavesOf = [&file](const PackageObjects::Property* recoil) {
            const Members members = file.MembersOf(recoil);
            // Their x is the pitch, their y the yaw and their z the roll.
            const auto turns = VectorIn(Field(members, "rotamplitude")), rates = VectorIn(Field(members, "rotfrequency"));
            ChampionMoves::HitWaves waves;
            waves.seconds = NumberIn(Field(members, "timeduration"), ClassSeconds);
            waves.turns = {turns[2] * DegreesPerUnit, turns[0] * DegreesPerUnit, turns[1] * DegreesPerUnit};
            waves.turnRates = {rates[2], rates[0], rates[1]};
            waves.moves = VectorIn(Field(members, "locamplitude"));
            waves.moveRates = VectorIn(Field(members, "locfrequency"));
            return waves;
        };

        std::vector<ChampionMoves::HitReactionNames> reactions;
        ForEachControl(file, tree, {}, [&](const std::string& joint, const PackageFile::Object& control) {
            if (control.className != "tgskelcon_hitreaction") return;
            ChampionMoves::HitReactionNames reaction{joint};
            for (std::size_t side = 0; side < Sides.size(); ++side) {
                const Members recoil = file.MembersOf(Field(control.properties, Sides[side]));
                reaction.from[side] = {wavesOf(Field(recoil, "min")), wavesOf(Field(recoil, "max"))};
            }
            reactions.push_back(std::move(reaction));
        });
        return reactions;
    }

    // A tree that can't be read leaves every slot empty, which only leaves the abilities without clips.
    ChampionMoves::TreeSlots ReadTreeSlots(PackageFiles& files, const std::optional<Found>& found, bool hands, const Outfit& worn) {
        ChampionMoves::TreeSlots slots;
        try {
            if (!found) return slots;
            PackageFile& file = FileOf(files, found->package);
            TreeReader reader(file);
            const auto nodes = SlotNodes(file, *found, reader);
            const auto childAt = [&reader](int node, std::size_t slot) {
                const auto children = reader.Children(node);
                return slot < children.size() ? children[slot].index : -1;
            };
            // A slot's child and the node that holds it, the fullest node that has one. -1 for an empty slot.
            const auto holderOf = [&](ChampionMoves::TreeSlot which) -> std::pair<int, int> {
                for (const int node : nodes)
                    if (const int child = childAt(node, static_cast<std::size_t>(which)); child >= 0) return {node, child};
                return {nodes.empty() ? -1 : nodes.front(), -1};
            };

            // The node that plays over a first-person tree's hands, which goes by its own rules where it has the slot, and
            // those of some joints alone.
            const auto reached = hands ? reader.NodesLike(found->index, "paladinscharacter") : std::vector<int>();
            const int main = reached.empty() ? -1 : reached.front();
            const auto splits = main >= 0 ? SplitNodes(file, *found, reader, main) : std::vector<std::pair<int, int>>();
            const auto isSplit = [&splits](int node) { return std::ranges::any_of(splits, [node](const auto& split) { return split.second == node; }); };
            const auto splitOnly = [&](std::size_t slot) {
                const auto has = [&](int node) { return childAt(node, slot) >= 0; };
                return std::ranges::any_of(nodes, [&](int node) { return isSplit(node) && has(node); }) && std::ranges::none_of(nodes, [&](int node) { return !isSplit(node) && has(node) && BranchHolds(file, main, node); });
            };
            const auto inPosture = [&](int node) {
                const auto postures = file.Inside(found->index, "tganimblendbyposture");
                return std::ranges::any_of(postures, [&](int posture) {
                    const auto stances = ChildrenOf(file, file.At(posture));
                    const auto holds = [&](const TreeChild& stance) { return BranchHolds(file, stance.index, node); };
                    const auto isDefault = [](const TreeChild& stance) { return stance.name == "default"; };
                    return std::ranges::any_of(stances, holds) && std::ranges::none_of(stances | std::views::filter(isDefault), holds);
                });
            };
            const auto playOf = [&](int holder, std::size_t slot) {
                ChampionMoves::SlotPlay play = ReadSlotPlay(file, holder, slot);
                const int own = childAt(holder, slot);
                if (reader.GivesWayToFall(own)) play.untilClipEnds = true;
                play.postured = main >= 0 && holder != main && inPosture(holder);
                for (std::size_t each = 0; each < nodes.size(); ++each) {
                    if (childAt(nodes[each], slot) >= 0 && !isSplit(nodes[each])) {
                        play.nodes |= 1u << each;
                        const unsigned yieldsTo = YieldsTo(file, nodes[each], slot);
                        for (std::size_t other = 1; other < play.yieldsOn.size(); ++other)
                            play.yieldsOn[other] |= ((yieldsTo >> other) & 1u) << each;
                    }
                    if (own < 0 || nodes[each] == holder || !BranchHolds(file, own, nodes[each])) continue;
                    for (std::size_t inner = static_cast<std::size_t>(ChampionMoves::TreeSlot::Alt); inner < ChampionMoves::SlotPlay::Children; ++inner)
                        if (childAt(nodes[each], inner) >= 0) play.holds |= 1u << inner;
                }
                // Over a slot with such a node that holds the same, the blend is that node's: both of them come to show it.
                for (std::size_t from = static_cast<std::size_t>(ChampionMoves::TreeSlot::Alt); from < play.blendOver.size(); ++from) {
                    const int around = childAt(holder, from);
                    if (from == slot || around < 0 || own < 0) continue;
                    for (const int node : nodes)
                        if (node != holder && childAt(node, slot) == own && BranchHolds(file, around, node)) play.blendOver[from] = ReadSlotPlay(file, node, slot).blendIn;
                }
                return play;
            };

            slots.read = !nodes.empty();
            for (std::size_t slot = 0; slot < slots.plays.size(); ++slot) {
                ChampionMoves::SlotPlay& play = slots.plays[slot];
                play = playOf(childAt(main, slot) >= 0 ? main : holderOf(static_cast<ChampionMoves::TreeSlot>(slot)).first, slot);
                play.splitOnly = splitOnly(slot);
            }
            const int idle = holderOf(ChampionMoves::TreeSlot::Idle).second, fire = holderOf(ChampionMoves::TreeSlot::Fire).second, reload = holderOf(ChampionMoves::TreeSlot::Reload).second;
            reader.StandsOn(idle);
            slots.stance = reader.Stance(idle);
            slots.rates = ReadRates(file, *found);
            slots.spinners = ReadSpinners(file, *found, worn);
            slots.sways = ReadSways(file, *found, worn);
            slots.locks = ReadLocks(file, *found, worn);
            slots.loops = ReadPartLoops(file, *found);
            slots.barrels = ReadBarrels(file, *found, worn);
            std::tie(slots.climb, slots.swappedClimb) = ReadClimb(file, reader, found->index);
            if (!hands) {
                slots.calm = reader.Calm(idle);
                ReadFlying(file, reader, found->index, slots);
                std::set<int> seen;
                CollectGaits(file, idle, {}, 0, seen, slots.gaits);
                for (const int speeds : file.Inside(found->index, "blendbyspeed"))
                    CollectGaits(file, speeds, {}, 0, seen, slots.gaits);
                slots.reaches = ReadReaches(file, *found, worn);
                ReadClipAims(file, *found, slots);
            }
            for (const int node : file.Inside(found->index, "tganimnodefidget"))
                slots.idleBreaks.try_emplace(reader.FirstClip(node).first, reader.Breaks(node));
            if (reload >= 0) reader.Reload(reload, slots.reload);
            if (hands && !nodes.empty()) {
                const int draw = holderOf(ChampionMoves::TreeSlot::Retrieve).second;
                reader.Reload(draw, slots.draw);
                slots.drawnFrom = reader.SavedBlend(draw);
                for (const OwnDrawRule& rule : OwnDrawRules) {
                    if (file.At(nodes.front())->className != rule.nodeClass) continue;
                    const auto [holder, child] = holderOf(rule.child);
                    if (child < 0) continue;
                    slots.ownDraws.push_back({rule.ability, rule.after, playOf(holder, static_cast<std::size_t>(rule.child)), {}});
                    reader.Reload(child, slots.ownDraws.back().clips);
                }
            }
            if (fire >= 0) {
                slots.shots = reader.Shots(fire);
                slots.shots.resetsOnReload = reader.GoesToFirstStance(reload);
                slots.fireByCharge = reader.ByCharge(fire);
            }
            if (hands && !nodes.empty()) slots.gates = ReadHandGates(file, *found, reader, nodes.front(), slots.jumpSwaps);
            slots.fallBlends = hands ? ReadFallBlends(file, *found, reader) : ReadStanceFallBlends(file, *found, reader, idle);
            if (hands) slots.drones = ReadDrones(file, *found, reader);
            for (const auto& [blend, node] : splits) {
                constexpr auto FirstAbility = static_cast<std::size_t>(ChampionMoves::TreeSlot::Alt);
                const auto& properties = file.At(blend)->properties;
                ChampionMoves::SplitNames split{file.NamesIn(Field(properties, "branchstartbonename"))};
                split.inPlace = FlagIn(Field(properties, "bforcelocalspaceblend"), false);
                split.overHands = FlagIn(Field(properties, "m_bsetstrengthfromanimnode"), false);
                const std::string standing = reader.FirstClip(childAt(node, 0)).first;
                if (standing != reader.FirstClip(idle).first) reader.Reload(childAt(node, 0), split.stands);
                for (std::size_t slot = 1; slot < split.plays.size(); ++slot) {
                    const int own = childAt(node, slot);
                    if (own < 0 || reader.FirstClip(own).first == standing) continue;
                    split.slots |= 1u << slot;
                    split.plays[slot] = playOf(node, slot);
                    split.plays[slot].nodes = 1;
                    const auto which = static_cast<ChampionMoves::TreeSlot>(slot);
                    const int theirs = holderOf(which).second;
                    const bool ability = slot >= FirstAbility && slot < FirstAbility + split.abilities.size();
                    if (ability && own != theirs) split.abilities[slot - FirstAbility] = reader.Slot(own);
                    if (reader.FirstClip(own).first == reader.FirstClip(theirs).first) continue;
                    if (which == ChampionMoves::TreeSlot::Fire) split.shots = reader.Shots(own);
                    if (which == ChampionMoves::TreeSlot::Reload) reader.Reload(own, split.reload);
                    if (which == ChampionMoves::TreeSlot::Retrieve) reader.Reload(own, split.draw);
                }
                slots.splits.push_back(std::move(split));
            }
            // Joints that go over into the held shot at a pace of their own, as Koga's left gun, play all else as the hands do.
            for (const int blend : hands ? reader.NodesLike(fire, "tganimblendperbone") : std::vector<int>()) {
                const auto parts = reader.Children(blend);
                if (parts.size() < 2 || reader.FindNode(parts[0].index, "tganimblendbyrecoiltime") < 0 || reader.FindNode(parts[1].index, "tganimblendbyrecoiltime") < 0) continue;
                const auto& properties = file.At(blend)->properties;
                ChampionMoves::SplitNames split{file.NamesIn(Field(properties, "branchstartbonename"))};
                split.inPlace = FlagIn(Field(properties, "bforcelocalspaceblend"), false);
                for (std::size_t slot = 1; slot < split.plays.size(); ++slot) {
                    if (holderOf(static_cast<ChampionMoves::TreeSlot>(slot)).second < 0) continue;
                    split.slots |= 1u << slot;
                    split.plays[slot] = slot < slots.plays.size() ? slots.plays[slot] : playOf(main, slot);
                }
                split.shots = reader.Shots(parts[1].index);
                slots.splits.push_back(std::move(split));
            }
            if (reader.HasToggle(idle) || reader.HasToggle(fire) || reader.HasToggle(reload)) {
                TreeReader toggled(file, true);
                toggled.StandsOn(idle);
                slots.toggled.withAltFire = holderOf(ChampionMoves::TreeSlot::Alt).second < 0;
                slots.toggled.stance = toggled.Stance(idle);
                // A toggle outside the slots can switch the jump and runs too, as Sha Lin's drawn bow does over his tree's fall
                // and run nodes. Toggles name nothing to tell them apart, and other toggles hold other stances' moves (Viktor's
                // Hustle jumps), so only clips named as the toggled idle is count ("drawn_jump_apex" for "drawn_idle").
                auto& stance = slots.toggled.stance;
                const auto idleAt = stance.idle.find("idle");
                const std::string prefix = idleAt == std::string::npos ? std::string() : stance.idle.substr(0, idleAt);
                const auto named = [&prefix](const std::string& clip) { return !prefix.empty() && (clip.starts_with(prefix) || clip.starts_with("add_" + prefix)); };
                bool overJumpSeen = false;
                for (const int toggle : file.Inside(found->index, "togglewithtransition")) {
                    auto outside = toggled.Stance(toggle);
                    if (hands) {
                        // The toggles over the additives, each side read on its own: the readers look down every child.
                        // The jump's blend time counts for both where they differ.
                        const auto sides = ChildrenOf(file, file.At(toggle));
                        const auto sideOf = [&](std::string_view name, TreeReader& from) {
                            const auto side = std::find_if(sides.begin(), sides.end(), [name](const TreeChild& child) { return child.name == name && child.index >= 0; });
                            return side == sides.end() ? ChampionMoves::StanceNames{} : from.Stance(side->index);
                        };
                        const auto off = sideOf("inactive", reader), on = sideOf("active", toggled);
                        const bool overJump = off.jumpUp.starts_with("add_"), overRun = off.run[0].starts_with("add_");
                        if (overJump || (overRun && !overJumpSeen)) slots.toggled.additiveBlend = NumberIn(Field(file.At(toggle)->properties, "defaultblendtime"), BlendListDefaultTime);
                        overJumpSeen = overJumpSeen || overJump;
                        if (overJump && on.jumpUp.empty()) slots.toggled.stillsJump = true;
                        if (overRun && on.run[0].empty()) slots.toggled.stillsRun = true;
                        if (overJump && std::any_of(sides.begin(), sides.end(), [](const TreeChild& child) { return child.name == "inactivetoactive" && child.index >= 0; })) slots.toggled.jumpAfterIntro = true;
                        // Only an additive the switched-on side holds apart from the other is the toggled stance's own:
                        // Strix's scope keeps the rifle's run on both sides and holds no jump, which the reader finds
                        // down the other side.
                        if (overJump && (on.jumpUp.empty() || on.jumpUp == off.jumpUp)) outside.jumpUp.clear();
                        if (overRun && (on.run[0].empty() || on.run[0] == off.run[0])) outside.run[0].clear();
                    }
                    if (stance.jumpUp.empty() && named(outside.jumpUp)) {
                        stance.takeOff = outside.takeOff;
                        stance.jumpUp = outside.jumpUp;
                        stance.jumpDown = outside.jumpDown;
                        stance.land = outside.land;
                    }
                    if (stance.run[0].empty() && named(outside.run[0])) stance.run = outside.run;
                }
                reader.ToggleTransitions(idle, slots.toggled);
                slots.toggled.fire = toggled.Slot(fire);
                slots.toggled.shots = toggled.Shots(fire);
            }
            for (std::size_t slot = 0; slot < slots.slots.size(); ++slot) {
                // Third-person stances come from clip names, and only abilities and fire modes from the tree.
                const auto which = static_cast<ChampionMoves::TreeSlot>(slot);
                if (!hands && (which == ChampionMoves::TreeSlot::Idle || which == ChampionMoves::TreeSlot::Reload)) continue;
                for (const int node : nodes) {
                    const auto children = reader.Children(node);
                    if (slot >= children.size() || children[slot].index < 0) continue;
                    slots.slots[slot] = reader.Slot(children[slot].index);
                    if (which == ChampionMoves::TreeSlot::Fire && slots.fireModes.empty()) {
                        ChampionMoves::DurationFit fit;
                        for (const int mode : reader.FireModes(children[slot].index, fit))
                            slots.fireModes.push_back(reader.ModeSlot(mode));
                        if (!slots.slots[slot].fit.fits) slots.slots[slot].fit = fit;
                        if (std::any_of(slots.fireModes.begin(), slots.fireModes.end(), [](const auto& mode) { return !mode.start.empty() || !mode.hold.empty(); })) break;
                    }
                    if (!slots.slots[slot].start.empty() || !slots.slots[slot].hold.empty()) break;
                }
            }

            // A support device's shot is over the upper body, which the slot's blend may put on either side of it, with
            // the legs' standing and running on the other (Imani's fire stance in third person).
            if (const int support = holderOf(ChampionMoves::TreeSlot::Support).second; support >= 0) {
                auto& shot = slots.slots[static_cast<std::size_t>(ChampionMoves::TreeSlot::Support)];
                if (const std::string standing = reader.FirstClip(idle).first; shot.start == standing)
                    for (const auto& part : reader.Children(support))
                        if (const auto other = reader.Slot(part.index); !other.start.empty() && other.start != standing) shot = other;
                slots.supportByCharge = reader.ByCharge(support);
                const auto holders = std::ranges::count_if(nodes, [&](int node) { return childAt(node, static_cast<std::size_t>(ChampionMoves::TreeSlot::Support)) == support; });
                std::tie(slots.supportStances, slots.supportStanceReset) = reader.StanceCycle(support, static_cast<std::size_t>(holders));
            }

            // The champion's own children past the usual ones and put away (child 10), whose equip slots the node class
            // gives (AssignDeviceSlots) or whose events the pawn's (AssignPawnEvents).
            if (!nodes.empty()) slots.nodeClass = file.At(nodes.front())->className;
            constexpr std::size_t FirstOwnChild = 11;
            for (const int node : nodes) {
                const auto children = reader.Children(node);
                for (std::size_t child = FirstOwnChild; child < children.size(); ++child) {
                    const bool known = std::any_of(slots.deviceSlots.begin(), slots.deviceSlots.end(), [child](const auto& each) { return each.child == static_cast<int>(child); });
                    if (children[child].index < 0 || known) continue;
                    slots.deviceSlots.push_back({static_cast<int>(child), 0, reader.Slot(children[child].index), playOf(node, child)});
                }
            }
            if (!hands) {
                if (const int speeds = reader.FindNodeLike(idle, "blendbyspeed"); speeds >= 0) slots.stanceBySpeed = ClipsBySpeed(file, reader, speeds);
                for (const int index : file.Inside(found->index, "blendbyintroduction"))
                    for (const auto& child : reader.Children(index))
                        if (child.name == "introduction" && child.index >= 0 && slots.introduction.empty()) slots.introduction = reader.FirstClip(child.index).first;
                for (const int index : file.Inside(found->index, "blendbybuffmonsterintro"))
                    for (const auto& child : reader.Children(index))
                        if (child.name == "spawn" && child.index >= 0 && slots.introduction.empty()) slots.introduction = reader.FirstClip(child.index).first;
                const int movement = holderOf(ChampionMoves::TreeSlot::F).second;
                if (const auto* node = file.At(movement); node && node->className == "tganimnodetogglewithtransition")
                    for (const auto& child : reader.Children(movement))
                        if (child.name == "active" && child.index >= 0) slots.movementSwitched = reader.FirstClip(child.index).first;
                if (const auto states = file.Inside(found->index, "tganimnodeblendbysevenlatch"); !states.empty())
                    for (const auto& child : reader.Children(states.front()))
                        slots.stanceStates.push_back(slots.stanceStates.empty() ? ChampionMoves::SlotNames{} : reader.Slot(child.index));
                slots.roll = ReadRoll(file, *found);
                slots.turn = ReadTurnInPlace(file, *found, reader);
                slots.calm.turn = ReadCalmTurn(file, *found, reader);
                ReadBodyPlays(file, *found, nodes, slots);
                for (const int index : file.Inside(found->index, "tganimblendbyfire"))
                    for (const auto& child : reader.Children(index)) {
                        const auto* shot = child.name == "in-hand" && child.index >= 0 && slots.pawnFire.empty() ? file.At(child.index) : nullptr;
                        if (!shot) continue;
                        slots.pawnFire = reader.FirstClip(child.index).first;
                        slots.pawnFireRate = NumberIn(Field(shot->properties, "rate"), 1);
                    }
                for (const int index : file.Inside(found->index, "animnodeblendbyproperty")) {
                    const auto* node = file.At(index);
                    if (!node || Lower(file.NameIn(Field(node->properties, "propertyname"))) != "m_bindestroyedstate") continue;
                    for (const auto& child : reader.Children(index))
                        if (child.name == "true" && child.index >= 0 && slots.destroyed.empty()) slots.destroyed = reader.FirstClip(child.index).first;
                }
            }
            slots.postures = ReadPostures(file, *found, reader, hands);
            if (hands) slots.helplessBlend = ReadPostureBlend(file, *found, TrackPostureStunned);
            if (hands) slots.hitReactions = ReadHitReactions(file, *found);
            if (hands) ReadGlide(file, reader, found->index, slots);
            if (hands) ReadRunAdditives(file, *found, reader, slots);
            if (hands) slots.abilityRuns = ReadAbilityRuns(file, *found, reader);
        } catch (const std::exception&) {
        }
        return slots;
    }

    // The equip slots the device-slot node's class gives its own children (m_ChildParams[child - 1].EquipSlot). Only
    // those of EQP_SUPPORT_2 and EQP_SUPPORT_3 are read: those devices flash on their own slots, while EQP_SUPPORT's
    // children (Zhin's counters) take turns in the class's own code and the rest play from it (retrieves, wall climb).
    void AssignDeviceSlots(const Call& call, ChampionMoves::TreeSlots& slots) {
        if (slots.deviceSlots.empty() || slots.nodeClass.empty()) return;
        if (const auto defaults = FindObject(call, "Default__" + slots.nodeClass, slots.nodeClass.c_str())) {
            const Json object = ObjectAt(call, defaults->package, defaults->index);
            for (const auto& property : object.value("properties", Json::array())) {
                if (Lower(property.value("name", std::string())) != "m_childparams") continue;
                const int child = property.value("index", 0) + 1;
                const auto slot = std::find_if(slots.deviceSlots.begin(), slots.deviceSlots.end(), [child](const auto& each) { return each.child == child; });
                if (slot == slots.deviceSlots.end()) continue;
                for (const auto& member : property.at("value").value("v", Json::array())) {
                    if (Lower(member.value("name", std::string())) != "equipslot") continue;
                    const std::string equip = Lower(member.at("value").value("v", std::string()));
                    slot->equip = equip == "eqp_support_2" ? 12 : equip == "eqp_support_3" ? 14 : 0;
                }
            }
            call("package.close", {{"path", defaults->package}});
        }
    }

    // What a package's material instances give the game's character material, by an instance's path. An instance
    // leaves most values to what it is made from, which is read first as far as it is an instance in this package.
    // Needs no tool. A material that can't be read keeps the game's own values.

} // namespace MatchLedger::ChampionAssets::Detail
