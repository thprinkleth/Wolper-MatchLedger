#include "Assets/MatchLedgerChampionAssetsInternal.h"

#include <algorithm>
#include <array>
#include <compare>
#include <cstddef>
#include <initializer_list>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace MatchLedger::ChampionAssets::Detail {
    namespace {
        namespace BodyWay = ChampionModel::BodyWay;
        using ChampionMoves::BlendSides;
        using ChampionMoves::BodyClipNames;
        using ChampionMoves::BodyPlayNames;

        // How a node finds the child that plays.
        enum class Pick {
            Clip,       // Plays one itself.
            Directions, // Plays one of its own by the way the pawn runs.
            First,      // The first there is, whatever goes on.
            TurnInPlace,
            Fall,
            Physics,
            Speed,
            Direction,
            Slot,
            Posture,
            NodeName, // By which named nodes play.
            Parts,    // Two, each on its part of the body.
            Toggle,
            Named // By something the way the body goes doesn't tell, as a channel's parts or a fire mode.
        };

        // By a word of the node's class.
        constexpr std::array<std::pair<std::string_view, Pick>, 20> PickOfClass = {{{"turninplace", Pick::TurnInPlace},  {"blendbyfall", Pick::Fall},   {"blendbyphysics", Pick::Physics},      {"blendbyspeed", Pick::Speed},      {"blendbydirection", Pick::Direction}, {"paladinscharacter", Pick::Slot}, {"blendbyposture", Pick::Posture},
                                                                                    {"blendbynodename", Pick::NodeName}, {"blendperbone", Pick::Parts}, {"togglewithtransition", Pick::Toggle}, {"animnodeslot", Pick::First},      {"blendbylobby", Pick::First},         {"nodefidget", Pick::First},       {"noderandom", Pick::First},
                                                                                    {"blendbyemote", Pick::First},       {"blendbymount", Pick::First}, {"blendbyskin", Pick::First},           {"blendbyweaponskin", Pick::First}, {"additiveblending", Pick::First},     {"blendbyblink", Pick::First}}};

        struct TreeNode {
            Pick pick = Pick::Named;
            std::vector<TreeChild> children;
            std::string name;     // Empty for none.
            DirectionClips clips; // The standing one alone for a node of one clip.
            bool loops = false;
            int set = -1; // As BodyClipNames::set.
            std::vector<std::pair<std::string, int>> childOfName;
            int blend = -1; // Into TreeSlots::partBlends.
            // The nodes while one of which plays the target of a blend over parts shows, or doesn't when inverted. None for one
            // that always shows by its own weight.
            std::vector<std::string> strengthFrom;
            bool inverted = false;
        };

        // -1 for none.
        int ChildNamed(const TreeNode& node, std::initializer_list<std::string_view> names) {
            for (const auto name : names)
                for (const TreeChild& child : node.children)
                    if (child.index >= 0 && child.name == name) return child.index;
            return -1;
        }

        // The child of a toggle in a state. A switch without a clip is over at once.
        int ChildInState(const TreeNode& toggle, std::string_view state) {
            if (state == "inactivetoactive") return ChildNamed(toggle, {state, "active"});
            if (state == "activetoinactive") return ChildNamed(toggle, {state, "inactive"});
            return ChildNamed(toggle, {state});
        }

        // Works out what a third-person tree plays on each part of the body, for each way the body goes, by picking through its
        // nodes as they do in the game.
        class BodyReader {
        public:
            BodyReader(PackageFile& file, int root, std::span<const int> slotNodes, ChampionMoves::TreeSlots& slots) : file_(file), root_(root), slots_(slots) {
                constexpr int PutAway = 10; // Between the usual slots and the champion's own.
                std::set<int> passed;
                CollectChildren(root_, children_, passed);
                children_.erase(Emote);
                children_.erase(PutAway);
                const auto alikeIn = [&](int node, int other, int child) {
                    if (HoldsChild(node, child) != HoldsChild(other, child)) return false;
                    return !HoldsChild(node, child) || YieldsTo(file_, node, static_cast<std::size_t>(child)) == YieldsTo(file_, other, static_cast<std::size_t>(child));
                };
                for (const int node : slotNodes) {
                    unsigned alike = 0;
                    for (std::size_t other = 0; other < slotNodes.size(); ++other)
                        if (std::ranges::all_of(children_, [&](int child) { return alikeIn(node, slotNodes[other], child); })) alike |= 1u << other;
                    slotNodes_.emplace_back(node, alike);
                }
            }

            // The children of the tree's device slot nodes, without the emotes and what is played as the weapon is put away.
            // A slot node below one of those children holds the parts of what that one plays.
            const std::set<int>& Children() const {
                return children_;
            }

            // What plays with one of them. A clip that also plays without it is the body's own movement.
            void Read(int child) {
                const std::size_t before = slots_.bodyPlays.size();
                const auto fullest = std::ranges::find_if(slotNodes_, [&](const auto& each) { return HoldsChild(each.first, child); });
                for (const Path& path : PathsWith(child)) {
                    BodyPlayNames play{child, {}};
                    for (std::size_t way = 0; way < BodyWay::Count; ++way) {
                        const auto& own = OwnClips(child == Idle ? Path{} : path, way);
                        std::map<std::size_t, std::vector<BlendSides>> places;
                        for (Shown& shown : Compose(child, path, way)) {
                            if (shown.clip.empty() || own.contains(shown.clip)) continue;
                            // What another node brings up by the names of those playing goes with the slot's fullest one.
                            if (!shown.nodes && fullest != slotNodes_.end()) shown.nodes = fullest->second;
                            places[ClipNumber(play, shown)].push_back(std::move(shown.sides));
                        }
                        for (auto& [clip, all] : places)
                            play.clips[clip].at[way] = PlaceNumber(std::move(all));
                    }
                    const auto begin = slots_.bodyPlays.begin() + static_cast<std::ptrdiff_t>(before);
                    if (!play.clips.empty() && std::find(begin, slots_.bodyPlays.end(), play) == slots_.bodyPlays.end()) slots_.bodyPlays.push_back(std::move(play));
                }
            }

        private:
            static constexpr int Idle = static_cast<int>(ChampionMoves::TreeSlot::Idle);
            static constexpr int Emote = static_cast<int>(ChampionMoves::TreeSlot::Emote);
            static constexpr int Deepest = 60;

            // What to pick where the way the body goes doesn't tell.
            struct Path {
                std::string_view state;              // Of the toggles, which switch together. Empty for the usual one.
                std::vector<std::string_view> names; // Of other nodes' children, one below the other.

                auto operator<=>(const Path&) const = default;
            };

            // Where a walk down the tree is.
            struct Place {
                std::size_t level = 0; // How many of the path's names the nodes above took.
                bool inSlot = false;   // Below the slot's child.
                int depth = 0;
                unsigned nodes = 0; // As BodyClipNames::nodes, 0 above the slot nodes.

                Place Down() const {
                    return {level, inSlot, depth + 1, nodes};
                }
            };

            struct Shown {
                std::string_view clip; // Empty for the legs' turn in place.
                int set = -1;
                bool withRun = false;
                unsigned nodes = 0;
                BlendSides sides;
            };

            bool HoldsChild(int node, int child) {
                const auto& children = NodeAt(node).children;
                return static_cast<std::size_t>(child) < children.size() && children[static_cast<std::size_t>(child)].index >= 0;
            }

            void CollectChildren(int index, std::set<int>& children, std::set<int>& passed) {
                if (index < 0 || !passed.insert(index).second) return;
                const TreeNode& node = NodeAt(index);
                for (std::size_t child = 0; child < node.children.size(); ++child) {
                    if (node.children[child].index < 0) continue;
                    if (node.pick == Pick::Slot) children.insert(static_cast<int>(child));
                    if (node.pick != Pick::Slot || child == Idle) CollectChildren(node.children[child].index, children, passed);
                }
            }

            const std::set<std::string_view>& OwnClips(const Path& path, std::size_t way) {
                const auto [known, added] = ownClips_.try_emplace(std::pair(path, way));
                if (added)
                    for (const Shown& shown : Compose(Idle, path, way))
                        known->second.insert(shown.clip);
                return known->second;
            }

            // One clip counts for each direction node that shows it, as each has its own time, and for slot nodes that hold
            // different slots.
            static std::size_t ClipNumber(BodyPlayNames& play, const Shown& shown) {
                const auto known = std::find_if(play.clips.begin(), play.clips.end(), [&shown](const BodyClipNames& each) { return each.clip == shown.clip && each.set == shown.set && each.nodes == shown.nodes; });
                const auto number = static_cast<std::size_t>(known - play.clips.begin());
                if (known == play.clips.end()) {
                    BodyClipNames added{std::string(shown.clip), shown.set, shown.withRun, shown.nodes};
                    added.at.fill(-1);
                    play.clips.push_back(std::move(added));
                }
                return number;
            }

            int PlaceNumber(std::vector<BlendSides> places) {
                std::sort(places.begin(), places.end());
                const auto [known, added] = placeNumbers_.try_emplace(std::move(places), static_cast<int>(slots_.places.size()));
                if (added) slots_.places.push_back(known->first);
                return known->second;
            }

            // The direction the body runs in, none for one that stands.
            std::optional<std::size_t> Direction() const {
                if (way_ >= BodyWay::InAirRunning) return way_ - BodyWay::InAirRunning;
                if (way_ >= BodyWay::Running && way_ < BodyWay::InAir) return way_ - BodyWay::Running;
                return std::nullopt;
            }

            std::vector<Shown> Compose(int child, const Path& path, std::size_t way) {
                // Few trees have nodes that ask for the names of others which ask in turn.
                constexpr int MostPasses = 6;
                slot_ = static_cast<std::size_t>(child);
                path_ = path;
                way_ = way;
                playing_.clear();
                for (int pass = 0; pass < MostPasses; ++pass) {
                    shown_.clear();
                    sides_.clear();
                    named_.clear();
                    asksNames_ = false;
                    Walk(root_, {});
                    if (!asksNames_ || named_ == playing_) break;
                    playing_ = named_;
                }
                return std::move(shown_);
            }

            void Show(std::string_view clip, unsigned nodes, int set = -1, bool withRun = false) {
                shown_.push_back({clip, set, withRun, nodes, sides_});
            }

            void Walk(int index, const Place& place) {
                if (index < 0 || place.depth > Deepest) return;
                const TreeNode& node = NodeAt(index);
                if (!node.name.empty()) named_.insert(node.name);
                switch (node.pick) {
                    case Pick::Clip:
                        Show(node.clips.standing, place.nodes);
                        return;
                    case Pick::Directions: {
                        const auto direction = Direction();
                        const std::string& running = direction && !node.clips.run[*direction].empty() ? node.clips.run[*direction] : node.clips.run[0];
                        const bool hasStanding = !node.clips.standing.empty();
                        Show(direction || !hasStanding ? running : node.clips.standing, place.nodes, node.set, node.loops && !hasStanding);
                        return;
                    }
                    case Pick::Parts:
                        WalkParts(node, place);
                        return;
                    case Pick::TurnInPlace:
                        if (way_ == BodyWay::Turning && ChildNamed(node, {"turntransition"}) >= 0) {
                            Show({}, 0);
                            return;
                        }
                        break;
                    default:
                        break;
                }
                auto [child, next] = Picked(node, place);
                if (next.inSlot && !place.inSlot) next.nodes = std::ranges::find(slotNodes_, index, &std::pair<int, unsigned>::first)->second;
                Walk(child, next.Down());
            }

            void WalkParts(const TreeNode& node, const Place& place) {
                const int source = ChildNamed(node, {"source"}), target = ChildNamed(node, {"target"});
                if (source < 0 || target < 0 || !ShowsTarget(node)) {
                    Walk(source >= 0 ? source : target, place.Down());
                    return;
                }
                const std::size_t before = shown_.size();
                sides_.emplace_back(node.blend, true);
                Walk(target, place.Down());
                sides_.pop_back();
                // A target that plays nothing leaves the whole body to the source.
                const bool cut = shown_.size() > before;
                if (cut) sides_.emplace_back(node.blend, false);
                Walk(source, place.Down());
                if (cut) sides_.pop_back();
            }

            bool ShowsTarget(const TreeNode& node) {
                if (node.strengthFrom.empty()) return node.blend >= 0;
                asksNames_ = true;
                const bool playing = std::any_of(node.strengthFrom.begin(), node.strengthFrom.end(), [this](const std::string& name) { return playing_.contains(name); });
                return playing != node.inverted;
            }

            // The child that plays, -1 for none, and where the walk is then.
            std::pair<int, Place> Picked(const TreeNode& node, const Place& place) {
                const auto there = [](const TreeChild& child) { return child.index >= 0; };
                const auto first = std::find_if(node.children.begin(), node.children.end(), there);
                if (first == node.children.end()) return {-1, place};
                const bool inAir = way_ >= BodyWay::InAir;
                switch (node.pick) {
                    case Pick::TurnInPlace:
                        return {ChildNamed(node, {"source", "input"}), place};
                    case Pick::Fall:
                        return {inAir ? ChildNamed(node, {"uploop", "none"}) : ChildNamed(node, {"none"}), place};
                    case Pick::Physics:
                        return {ChildNamed(node, {inAir ? "unsupported physics mode" : "walking"}), place};
                    case Pick::Speed:
                        return {Direction() ? std::find_if(node.children.rbegin(), node.children.rend(), there)->index : first->index, place};
                    case Pick::Direction: {
                        constexpr std::array<std::string_view, BodyWay::Directions> Clockwise = {"forward", "forwardright", "right", "backright", "backward", "backleft", "left", "forwardleft"};
                        const auto direction = Direction();
                        const int child = ChildNamed(node, {direction ? Clockwise[*direction] : "standing"});
                        return {child >= 0 ? child : first->index, place};
                    }
                    case Pick::Slot: {
                        if (place.inSlot) return OnPath(node, first->index, place);
                        const bool has = slot_ < node.children.size() && there(node.children[slot_]);
                        return {node.children[has ? slot_ : 0].index, {place.level, has && slot_ != Idle, place.depth}};
                    }
                    case Pick::NodeName: {
                        asksNames_ = true;
                        const auto named = std::find_if(node.childOfName.begin(), node.childOfName.end(), [this](const auto& each) { return playing_.contains(each.first); });
                        const auto child = static_cast<std::size_t>(named == node.childOfName.end() ? 0 : named->second);
                        return {child < node.children.size() ? node.children[child].index : -1, place};
                    }
                    case Pick::Toggle: {
                        const int child = ChildInState(node, path_.state);
                        return {child >= 0 ? child : first->index, place};
                    }
                    case Pick::Posture:
                        return OnPath(node, ChildNamed(node, {"default"}), place);
                    case Pick::Named:
                        return OnPath(node, first->index, place);
                    default:
                        return {first->index, place};
                }
            }

            // The child the path names next, or else the usual one.
            std::pair<int, Place> OnPath(const TreeNode& node, int usual, const Place& place) const {
                for (std::size_t level = place.level; level < path_.names.size(); ++level)
                    if (const int child = ChildNamed(node, {path_.names[level]}); child >= 0) return {child, {level + 1, place.inSlot, place.depth, place.nodes}};
                return {usual, place};
            }

            static void AddPath(std::vector<Path>& paths, Path path) {
                constexpr std::size_t MostPaths = 48;
                if (paths.size() < MostPaths && std::find(paths.begin(), paths.end(), path) == paths.end()) paths.push_back(std::move(path));
            }

            // Every path that brings up other clips while a child plays, the usual one first.
            std::vector<Path> PathsWith(int child) {
                std::vector<Path> paths;
                slot_ = static_cast<std::size_t>(child);
                path_ = {};
                playing_.clear();
                for (const std::size_t way : {BodyWay::Standing, BodyWay::Running, BodyWay::InAir}) {
                    way_ = way;
                    paths_.clear();
                    for (const Path& path : PathsBelow(root_, {}))
                        AddPath(paths, path);
                }
                return paths;
            }

            const std::vector<Path>& PathsBelow(int index, const Place& place) {
                const auto [known, added] = paths_.try_emplace(std::pair(index, place.inSlot));
                std::vector<Path>& paths = known->second;
                if (!added) return paths;
                paths = place.depth > Deepest ? std::vector<Path>{} : PathsThrough(NodeAt(index), place);
                if (paths.empty()) paths.push_back({});
                return paths;
            }

            std::vector<Path> PathsThrough(const TreeNode& node, const Place& place) {
                std::vector<Path> paths;
                const auto take = [&](int child, std::string_view name) {
                    if (child < 0) return;
                    for (Path path : PathsBelow(child, place.Down())) {
                        if (!name.empty()) path.names.insert(path.names.begin(), name);
                        AddPath(paths, std::move(path));
                    }
                };

                const auto filled = std::count_if(node.children.begin(), node.children.end(), [](const TreeChild& child) { return child.index >= 0; });
                if (node.pick == Pick::Posture) {
                    // The one posture an ability takes that isn't a stance of its own.
                    constexpr std::string_view Firing = "genericfire1";
                    take(ChildNamed(node, {"default"}), {});
                    take(ChildNamed(node, {Firing}), Firing);
                } else if (node.pick == Pick::Toggle) {
                    for (const TreeChild& child : node.children) {
                        if (child.index < 0) continue;
                        for (Path path : PathsBelow(child.index, place.Down())) {
                            if (path.state.empty()) path.state = child.name;
                            if (ChildInState(node, path.state) == child.index) AddPath(paths, std::move(path));
                        }
                    }
                } else if (node.pick == Pick::Slot && place.inSlot) {
                    for (std::size_t child = 0; child < node.children.size(); ++child)
                        if (child != Emote) take(node.children[child].index, node.children[child].name);
                } else if (node.pick == Pick::Named && filled > 1) {
                    for (const TreeChild& child : node.children)
                        take(child.index, child.name);
                } else if (node.pick == Pick::NodeName || node.pick == Pick::Parts) {
                    for (const TreeChild& child : node.children)
                        take(child.index, {});
                } else if (const auto [child, next] = Picked(node, place); child >= 0) {
                    paths = PathsBelow(child, next.Down());
                }
                return paths;
            }

            const TreeNode& NodeAt(int index) {
                const auto [known, added] = nodes_.try_emplace(index);
                if (added) known->second = ReadNode(index);
                return known->second;
            }

            TreeNode ReadNode(int index) {
                TreeNode node;
                const auto* object = file_.At(index);
                if (!object) return node;
                const auto& properties = object->properties;
                node.children = ChildrenOf(file_, object);
                if (std::string name = file_.NameIn(Field(properties, "nodename")); name != "none") node.name = std::move(name);
                node.loops = FlagIn(Field(properties, "blooping"), false);
                if (object->className == "tganimnodeblendanimsbydirection") {
                    node.pick = Pick::Directions;
                    node.clips = DirectionClipsOf(file_, *object);
                    std::string all = (node.loops ? "loops|" : "") + node.clips.standing;
                    for (const std::string& clip : node.clips.run)
                        all += '|' + clip;
                    node.set = sets_.try_emplace(std::move(all), static_cast<int>(sets_.size())).first->second;
                    return node;
                }
                if (std::string clip = file_.NameIn(Field(properties, "animseqname")); !clip.empty() && clip != "none") {
                    node.pick = Pick::Clip;
                    node.clips.standing = std::move(clip);
                    return node;
                }

                const auto pick = std::find_if(PickOfClass.begin(), PickOfClass.end(), [object](const auto& each) { return object->className.find(each.first) != std::string::npos; });
                if (pick != PickOfClass.end()) node.pick = pick->second;
                if (node.pick == Pick::NodeName) file_.ForEachStruct(Field(properties, "m_nodenametochildindex"), [&](const Members& entry) { node.childOfName.emplace_back(file_.NameIn(Field(entry, "nodename")), IntegerIn(Field(entry, "childindex"), 0)); });
                if (node.pick == Pick::Parts) ReadParts(node, properties);
                if (object->className.ends_with("sequencechain") && LeadsIntoRun(node)) {
                    node.pick = Pick::First;
                    node.children.erase(node.children.begin(), node.children.end() - 1);
                }
                return node;
            }

            void ReadParts(TreeNode& node, const Members& properties) {
                ChampionMoves::PartBlend blend{file_.NamesIn(Field(properties, "branchstartbonename")), NumberIn(Field(properties, "child2weighttarget"), 0), FlagIn(Field(properties, "bforcelocalspaceblend"), false)};
                // Its strength is then theirs, all or nothing.
                if (FlagIn(Field(properties, "m_bsetstrengthfromanimnode"), false)) {
                    node.strengthFrom = file_.NamesIn(Field(properties, "m_strengthanimnodenamelist"));
                    node.inverted = FlagIn(Field(properties, "m_binvertstrengthfromanimnode"), false);
                    blend.weight = 1;
                }
                if (blend.joints.empty() || blend.weight <= 0) return;
                auto& blends = slots_.partBlends;
                const auto known = std::find(blends.begin(), blends.end(), blend);
                node.blend = static_cast<int>(known - blends.begin());
                if (known == blends.end()) blends.push_back(std::move(blend));
            }

            // Whether a chain plays a lead-in to a run before the run itself, which it stays on: Seris's "run_..._intro".
            bool LeadsIntoRun(const TreeNode& chain) {
                if (chain.children.size() < 2 || chain.children.front().index < 0 || chain.children.back().index < 0) return false;
                const TreeNode &leadIn = NodeAt(chain.children.front().index), &run = NodeAt(chain.children.back().index);
                const auto runs = [](const TreeNode& node) { return node.pick == Pick::Directions && node.clips.standing.empty(); };
                return runs(leadIn) && !leadIn.loops && runs(run) && run.loops;
            }

            PackageFile& file_;
            int root_;
            ChampionMoves::TreeSlots& slots_;
            std::set<int> children_;
            std::vector<std::pair<int, unsigned>> slotNodes_; // Each with those that hold the same slots by the same rules, by SlotPlay::nodes.
            std::map<int, TreeNode> nodes_;
            std::map<std::string, int> sets_;
            std::map<std::vector<BlendSides>, int> placeNumbers_;
            std::map<std::pair<Path, std::size_t>, std::set<std::string_view>> ownClips_;
            std::map<std::pair<int, bool>, std::vector<Path>> paths_; // By node, and whether below the slot's child.
            // Of the walk under way.
            std::size_t slot_ = 0;
            std::size_t way_ = BodyWay::Standing;
            Path path_;
            std::vector<Shown> shown_;
            BlendSides sides_;
            bool asksNames_ = false;
            std::set<std::string_view> named_;   // The nodes passed.
            std::set<std::string_view> playing_; // Those the walk before passed.
        };
    } // namespace

    void ReadBodyPlays(PackageFile& file, const Found& tree, std::span<const int> slotNodes, ChampionMoves::TreeSlots& slots) {
        constexpr int Idle = static_cast<int>(ChampionMoves::TreeSlot::Idle);
        // Of the idle slot only what the toggles switch to is a play, which for Seris is her fire.
        const std::set<std::string_view> switched = {slots.toggled.intro, slots.toggled.outro, slots.toggled.stance.idle};
        BodyReader reader(file, tree.index, slotNodes, slots);
        for (const int child : reader.Children())
            if (child != Idle || switched.size() > 1) reader.Read(child);
        std::erase_if(slots.bodyPlays, [&](const BodyPlayNames& play) { return play.child == Idle && std::none_of(play.clips.begin(), play.clips.end(), [&](const BodyClipNames& each) { return switched.contains(each.clip); }); });
    }
} // namespace MatchLedger::ChampionAssets::Detail
