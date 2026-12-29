#include "Assets/MatchLedgerChampionMoves.h"

#include <algorithm>
#include <cctype>
#include <initializer_list>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace MatchLedger::ChampionMoves {
    namespace {
        using Words = std::vector<std::string>;

        // "Fire01_run" reads as fire, 01, run.
        Words Split(std::string_view name) {
            Words words;
            std::string word;
            const auto finish = [&] {
                const auto letters = word.find_last_not_of("0123456789");
                if (letters != std::string::npos && letters + 1 < word.size()) {
                    words.push_back(word.substr(0, letters + 1));
                    word.erase(0, letters + 1);
                }
                if (!word.empty()) words.push_back(word);
                word.clear();
            };

            for (const char c : name) {
                if (c == '_' || c == ' ') {
                    finish();
                } else {
                    word.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
                }
            }
            finish();
            return words;
        }

        bool Contains(std::initializer_list<std::string_view> list, std::string_view word) {
            return std::find(list.begin(), list.end(), word) != list.end();
        }

        // A word that makes a clip something other than plain movement, so that it doesn't count as the move.
        bool IsOtherAction(std::string_view word) {
            return word.starts_with("abil") || word.starts_with("run") || Contains({"ult", "ultimate", "fire", "reload", "rmb", "ads", "add", "offhand", "stimmed", "booster", "illusion", "noncom", "to", "intro", "outro", "var", "blend", "temp", "last", "round", "turn", "aim", "aimarray", "mount", "lobby"}, word);
        }

        // Words for the ordinary fighting stance, which say nothing more about a clip.
        bool IsOrdinary(std::string_view word) {
            return Contains({"com", "enraged", "drawn"}, word) || std::all_of(word.begin(), word.end(), [](unsigned char c) { return std::isdigit(c); });
        }

        constexpr std::array<std::string_view, RunDirections> DirectionNames{"f", "fr", "r", "br", "b", "bl", "l", "fl"};
        int DirectionNamed(std::string_view word) {
            const auto found = std::find(DirectionNames.begin(), DirectionNames.end(), word);
            return found == DirectionNames.end() ? -1 : static_cast<int>(found - DirectionNames.begin());
        }

        // Runs in one direction, by the family of clips they belong to: "run_com_fl", "com_run_f",
        // "smg_run_f", "runf", "combatrunfl", "run_com_f_loop".
        struct RunClip {
            int direction = -1;
            std::string family;
        };

        std::optional<RunClip> ReadRunClip(Words words) {
            if (words.size() > 1 && words.back() == "loop") words.pop_back();
            const std::string last = words.back();
            words.pop_back();
            int direction = DirectionNamed(last);
            if (direction >= 0) {
                const auto run = std::find(words.begin(), words.end(), "run");
                if (run == words.end()) return std::nullopt;
                words.erase(run);
            } else {
                const auto at = last.rfind("run");
                if (at == std::string::npos || (direction = DirectionNamed(std::string_view(last).substr(at + 3))) < 0) return std::nullopt;
                if (at > 0) words.push_back(last.substr(0, at));
            }
            if (std::any_of(words.begin(), words.end(), IsOtherAction)) return std::nullopt;
            std::string family;
            for (const auto& word : words)
                family += word;
            return RunClip{direction, family};
        }

        struct RunFamily {
            std::array<int, RunDirections> clips{-1, -1, -1, -1, -1, -1, -1, -1};
            int count = 0;
        };

        // Several families mean several stances. These are the ones fights are mostly fought in.
        bool IsUsualStance(std::string_view family) {
            return Contains({"com", "enraged", "drawn", "smg", "rifle"}, family);
        }

        using RunFamilies = std::map<std::string, RunFamily>;
        RunFamilies ReadRunFamilies(const std::vector<Words>& names) {
            RunFamilies families;
            for (std::size_t clip = 0; clip < names.size(); ++clip) {
                if (names[clip].empty()) continue;
                const auto run = ReadRunClip(names[clip]);
                if (!run) continue;
                auto& family = families[run->family];
                if (family.clips[run->direction] < 0) ++family.count;
                family.clips[run->direction] = static_cast<int>(clip);
            }
            return families;
        }

        const RunFamilies::value_type* UsualFamily(const RunFamilies& families) {
            const RunFamilies::value_type* best = nullptr;
            for (const auto& entry : families) {
                const auto better = [&] {
                    if (entry.second.count != best->second.count) return entry.second.count > best->second.count;
                    return IsUsualStance(entry.first) && !IsUsualStance(best->first);
                };
                if (!best || better()) best = &entry;
            }
            return best;
        }

        // The stance a swap goes to: it has a run family and a swap clip of its own, and isn't the usual one.
        const RunFamilies::value_type* SwappedFamily(const std::vector<Words>& names, const RunFamilies& families, const std::string& usual) {
            for (const auto& words : names) {
                if (words.size() < 2 || words.front() == usual || std::find(words.begin(), words.end(), "weaponswap") == words.end()) continue;
                const auto family = families.find(words.front());
                if (family != families.end()) return &*family;
            }
            return nullptr;
        }

        std::array<int, RunDirections> WithEveryDirection(std::array<int, RunDirections> clips) {
            const auto filled = clips;
            for (int direction = 0; direction < RunDirections; ++direction) {
                for (int away = 1; clips[direction] < 0 && away <= RunDirections / 2; ++away) {
                    const int right = filled[(direction + away) % RunDirections], left = filled[(direction - away + RunDirections) % RunDirections];
                    clips[direction] = right >= 0 ? right : left;
                }
            }
            return clips;
        }

        // How well a clip fits a move: 3 when it has the stance's name, 2 when it is plain, 1 when it names another of the
        // ordinary stances (Sha Lin's hands hold both "jump_apex" and "drawn_jump_apex") and 0 as a last resort, with words
        // nothing here knows about such as Yagorath's "planted_idle". -1 when it isn't the move.
        int FitOf(const Words& name, std::string_view stance, std::initializer_list<std::string_view> move) {
            Words rest = name;
            for (const auto word : move) {
                const auto found = std::find(rest.begin(), rest.end(), word);
                if (found == rest.end()) return -1;
                rest.erase(found);
            }

            bool own = false, otherStance = false;
            int unknown = 0;
            for (const auto& word : rest) {
                if (!stance.empty() && word == stance) {
                    own = true;
                } else if (IsOtherAction(word)) {
                    return -1;
                } else if (!IsOrdinary(word)) {
                    ++unknown;
                } else if (word == "drawn" || word == "enraged") {
                    otherStance = true;
                }
            }
            constexpr int MostUnknownWords = 2;
            if (unknown > MostUnknownWords) return -1;
            return unknown ? 0 : own ? 3 : otherStance ? 1 : 2;
        }

        int FindMove(const std::vector<Words>& names, std::string_view stance, std::initializer_list<std::string_view> move) {
            int best = -1, bestFit = -1;
            for (std::size_t clip = 0; clip < names.size(); ++clip) {
                const int fit = FitOf(names[clip], stance, move);
                if (fit > bestFit) {
                    best = static_cast<int>(clip);
                    bestFit = fit;
                }
            }
            return best;
        }

        int FindFirstMove(const std::vector<Words>& names, std::string_view stance, std::initializer_list<std::initializer_list<std::string_view>> moves) {
            for (const auto move : moves)
                if (const int clip = FindMove(names, stance, move); clip >= 0) return clip;
            return -1;
        }

        void FindFire(Stance& found, const std::vector<Words>& names, std::string_view stance) {
            // Some champions split a shot into top and bottom, and only the top suits the upper body.
            if (const int top = FindMove(names, stance, {"fire", "top"}); top >= 0) {
                found.fire[found.fires++] = top;
                return;
            }

            int bestFit = 0;
            for (const auto& name : names)
                bestFit = (std::max)(bestFit, FitOf(name, stance, {"fire"}));
            for (std::size_t clip = 0; clip < names.size() && found.fires < MostFireClips; ++clip) {
                if (FitOf(names[clip], stance, {"fire"}) != bestFit) continue;
                found.fire[found.fires++] = static_cast<int>(clip);
                if (bestFit == 0) break;
            }
        }

        void FindAim(Stance& found, const std::vector<Words>& names, std::string_view stance) {
            for (const std::string_view word : {"aim", "aimarray"}) {
                found.aimCentre = FindMove(names, stance, {word, "cc"});
                if (found.aimCentre < 0) continue;
                found.aimUp = FindMove(names, stance, {word, "cu"});
                found.aimDown = FindMove(names, stance, {word, "cd"});
                return;
            }
        }

        Stance ReadStance(const std::vector<Words>& names, std::string_view stance, const std::array<int, RunDirections>& run) {
            Stance found;
            found.run = run;
            found.idle = FindMove(names, stance, {"idle"});
            found.takeOff = FindFirstMove(names, stance, {{"jump", "prejump"}, {"jump", "start"}, {"jump", "up"}});
            found.jumpUp = FindFirstMove(names, stance, {{"jump", "upstate"}, {"jump", "uploop"}, {"jump", "up"}});
            found.jumpDown = FindFirstMove(names, stance, {{"jump", "downstate"}, {"jump", "downloop"}, {"jump", "down"}});
            found.land = FindMove(names, stance, {"jump", "land"});
            FindFire(found, names, stance);
            found.reload = FindFirstMove(names, stance, {{"reload", "start"}, {"reload"}});
            FindAim(found, names, stance);
            found.stunned = FindMove(names, stance, {"stunned"});
            found.feared = FindMove(names, stance, {"feared"});
            found.lifted = FindMove(names, stance, {"stasis"});
            found.pulled = FindMove(names, stance, {"hookedpull"});
            return found;
        }

        // The stance Koga's "ability_q_claws_weaponswap" or Strix's "trans_to_pistol" go to.
        const RunFamilies::value_type* SwappedToInFirstPerson(const std::vector<Words>& names, const RunFamilies& families, const std::string& usual) {
            for (const auto& words : names) {
                const auto has = [&words](std::string_view word) { return std::find(words.begin(), words.end(), word) != words.end(); };
                if (!has("weaponswap") && !has("trans")) continue;
                for (const auto& word : words)
                    if (word != usual)
                        if (const auto family = families.find(word); family != families.end()) return &*family;
            }
            return nullptr;
        }

        // First-person sets name their lead poses "cc", or "lags_cc" and "claws_cc", and all of a set's alike.
        void FindLeadPoses(Stance& found, const ChampionModel::Clips& clips, const std::vector<Words>& names, std::string_view stance) {
            found.aimCentre = FindMove(names, stance, {"cc"});
            if (found.aimCentre < 0) return;
            const std::string& centre = clips.all[found.aimCentre].name;
            const std::string prefix = centre.substr(0, centre.size() - 2);
            found.aimLeft = clips.Find(prefix + "lc");
            found.aimRight = clips.Find(prefix + "rc");
            found.aimUp = clips.Find(prefix + "cu");
            found.aimDown = clips.Find(prefix + "cd");
        }

        Stance ReadHandStance(const ChampionModel::Clips& clips, const std::vector<Words>& names, std::string_view stance, const std::array<int, RunDirections>& run) {
            Stance found;
            found.run = run;
            found.idle = FindMove(names, stance, {"idle"});
            found.takeOff = FindMove(names, stance, {"jump"});
            // The trees loop the one clip through the rest of the rise and through the fall.
            found.jumpUp = found.jumpDown = FindMove(names, stance, {"jump", "apex"});
            found.land = FindMove(names, stance, {"land"});
            FindFire(found, names, stance);
            found.reload = FindFirstMove(names, stance, {{"reload", "start"}, {"reload"}});
            found.stunned = FindFirstMove(names, stance, {{"stun", "loop"}, {"stunned"}});
            FindLeadPoses(found, clips, names, stance);
            return found;
        }

        // Whether names alone say this clip is the move, with no words nothing here knows.
        bool NamedPlainly(const std::vector<Words>& names, std::string_view stance, int clip, std::initializer_list<std::string_view> move) {
            return clip >= 0 && FitOf(names[clip], stance, move) >= 1;
        }

        // Viktor's tree starts its shots with "fire_start", which is over before a shot shows.
        bool OnlyLeadsIn(const Words& name) {
            return std::any_of(name.begin(), name.end(), [](const std::string& word) { return Contains({"start", "intro", "prefire", "initial", "notarget"}, word); });
        }

        // A chain's shots are "fire_01", "fire_02" and so on, wherever the tree's first one is among them.
        void TakeShotsLike(Stance& found, const ChampionModel::Clips& clips, int first) {
            const std::string_view name = clips.all[first].name;
            const std::string_view stem = name.substr(0, name.find_last_not_of("0123456789") + 1);
            found.fires = 0;
            found.fire[found.fires++] = first;
            if (stem.size() == name.size()) return;
            for (std::size_t clip = 0; clip < clips.all.size() && found.fires < MostFireClips; ++clip) {
                const std::string_view other = clips.all[clip].name;
                if (static_cast<int>(clip) == first || !other.starts_with(stem)) continue;
                const std::string_view rest = other.substr(stem.size());
                if (!rest.empty() && std::all_of(rest.begin(), rest.end(), [](unsigned char c) { return std::isdigit(c); })) found.fire[found.fires++] = static_cast<int>(clip);
            }
        }

        void TakeClimb(Stance& stance, Stance& swapped, const ChampionModel::Clips& clips, const TreeSlots& slots) {
            stance.climb = slots.climb.empty() ? -1 : clips.Find(slots.climb);
            const int swappedClimb = slots.swappedClimb.empty() ? -1 : clips.Find(slots.swappedClimb);
            swapped.climb = swappedClimb >= 0 ? swappedClimb : stance.climb;
        }

        // A slot that holds the stance's idle plays nothing of its own.
        AbilityClips ChainOf(const ChampionModel::Clips& clips, const SlotNames& names, int idle) {
            const auto find = [&](const std::string& name) {
                const int clip = name.empty() ? -1 : clips.Find(name);
                return clip == idle ? -1 : clip;
            };

            AbilityClips chain;
            chain.end = find(names.end);
            chain.fire = find(names.fire);
            chain.secondStance = find(names.secondStance);
            chain.secondStanceHold = find(names.secondStanceHold);
            chain.takeOff = find(names.takeOff);
            chain.jumpUp = find(names.jumpUp);
            chain.jumpDown = find(names.jumpDown);
            chain.land = find(names.land);
            chain.apex = {find(names.jumpApex), names.apexVelocity};
            chain.fallBlends = names.fallBlends;
            chain.airOnly = names.airOnly;
            chain.risesOnEntry = names.risesOnEntry;
            chain.caught = find(names.caught);
            chain.caughtHold = find(names.caughtHold);
            chain.missed = find(names.missed);
            chain.pull = find(names.pull);
            chain.missedEnd = find(names.missedEnd);
            chain.invalid = find(names.invalid);
            chain.invalidEnd = find(names.invalidEnd);
            chain.drags = names.drags;
            chain.endsOnGeneric1 = names.endsOnGeneric1;
            chain.letGo = find(names.letGo);
            chain.aims = names.aims;
            for (std::size_t state = 0; state < (std::min)(names.states.size(), MostAnimStates); ++state)
                chain.states[state] = {find(names.states[state].start), find(names.states[state].hold)};
            chain.stateOnFire = names.stateOnFire;
            chain.stateOnHit = names.stateOnHit;
            chain.stateInAir = names.stateInAir;
            chain.fireStateNeedsHit = names.fireStateNeedsHit;
            chain.stateFlash = names.stateFlash;
            for (const auto& part : names.spun)
                chain.spun.push_back({part.at, part.from, find(part.clip), part.loops, find(part.after), find(part.held), part.heldAfter});
            chain.overJoint = names.overJoint.empty() ? -1 : clips.FindJoint(names.overJoint);
            chain.startAlternate = find(names.startAlternate);
            chain.holdAlternate = find(names.holdAlternate);
            chain.endAlternate = find(names.endAlternate);
            chain.alternateReset = names.alternateReset;
            chain.startWhileUsed = find(names.startWhileUsed);
            chain.holdWhileUsed = find(names.holdWhileUsed);
            chain.endWhileUsed = find(names.endWhileUsed);
            chain.usedAbility = names.usedAbility;
            std::ranges::transform(names.startToward, chain.startToward.begin(), find);
            chain.startStanding = find(names.startStanding);
            chain.startTurnRate = names.startTurnRate;
            if (names.startLoops) {
                chain.hold = find(names.start);
                chain.holdAlternate = chain.startAlternate;
                chain.startAlternate = -1;
                chain.holdLoops = true;
                return chain;
            }
            chain.start = find(names.start);
            chain.hold = find(names.hold);
            chain.holdLoops = names.holdLoops;
            return chain;
        }

        AbilityChains ReadAbilities(const ChampionModel::Clips& clips, const TreeSlots& slots, int idle) {
            AbilityChains chains;
            for (std::size_t ability = 0; ability < AbilitySlots; ++ability)
                chains[ability] = ChainOf(clips, slots.slots[static_cast<std::size_t>(TreeSlot::Alt) + ability], idle);
            return chains;
        }

        std::vector<DeviceSlot> ReadDeviceSlots(const ChampionModel::Clips& clips, const TreeSlots& slots, int idle) {
            std::vector<DeviceSlot> found;
            for (const auto& each : slots.deviceSlots)
                if (const auto chain = ChainOf(clips, each.names, idle); (each.equip || each.pawnEvent || each.afterFire > 0) && chain.Any()) found.push_back({each.equip, chain, each.play, each.child, each.pawnEvent, each.afterFire});
            return found;
        }

        // Each of the tree's aim profiles on the clips' joints, in their order. A bone the clips don't have is left out.
        std::vector<std::shared_ptr<const ChampionModel::AimProfile>> ReadAims(const ChampionModel::Clips& clips, const TreeSlots& slots) {
            std::vector<std::shared_ptr<const ChampionModel::AimProfile>> aims;
            for (const AimNames& names : slots.aims) {
                auto profile = std::make_shared<ChampionModel::AimProfile>();
                for (const AimBoneName& each : names) {
                    ChampionModel::AimBone bone = each.offsets;
                    bone.joint = clips.FindJoint(each.bone);
                    if (bone.joint >= 0) profile->bones.push_back(bone);
                }
                std::sort(profile->bones.begin(), profile->bones.end(), [](const ChampionModel::AimBone& a, const ChampionModel::AimBone& b) { return a.joint < b.joint; });
                aims.push_back(std::move(profile));
            }
            return aims;
        }

        std::vector<HandReach> ReadReaches(const ChampionModel::Clips& clips, const TreeSlots& slots) {
            std::vector<HandReach> reaches;
            for (const ReachNames& names : slots.reaches) {
                ChampionModel::Reach how = names.how;
                how.joint = clips.FindJoint(names.joint);
                how.target = clips.FindJoint(names.target);
                int above = 0;
                for (int joint = how.joint; joint >= 0; joint = clips.parents[static_cast<std::size_t>(joint)])
                    ++above;
                const bool there = how.target >= 0 && above > how.joints;
                reaches.push_back({there ? std::make_shared<ChampionModel::Reach>(how) : nullptr, names.inverted});
            }
            return reaches;
        }

        // As Moves::clipAims.
        std::vector<ClipAim> ReadClipAims(const ChampionModel::Clips& clips, const TreeSlots& slots, int idle) {
            if (slots.aims.empty()) return {};
            const auto usual = idle < 0 ? slots.clipAims.end() : slots.clipAims.find(clips.all[static_cast<std::size_t>(idle)].name);
            std::vector<ClipAim> aims(clips.all.size(), usual == slots.clipAims.end() ? ClipAim{0} : usual->second);
            for (const auto& [name, aim] : slots.clipAims)
                if (const int clip = clips.Find(name); clip >= 0) aims[static_cast<std::size_t>(clip)] = aim;
            return aims;
        }

        std::vector<AbilityClips> ReadFireModes(const ChampionModel::Clips& clips, const TreeSlots& slots, int idle) {
            std::vector<AbilityClips> modes;
            for (const auto& names : slots.fireModes)
                modes.push_back(ChainOf(clips, names, idle));
            const bool any = std::any_of(modes.begin(), modes.end(), [](const AbilityClips& mode) { return mode.Any(); });
            return any ? modes : std::vector<AbilityClips>{};
        }

        // Makoa's ultimate holds "ultimate_idle_01" and runs on "ult_run_f". Maeve's Prowl starts on a run of its own
        // ("ability_prowl_runf"), which it runs on for as long as it lasts, standing as usual.
        Stance PostureOf(const ChampionModel::Clips& clips, const AbilityClips& chain, int usualIdle) {
            Stance posture;
            if (chain.start >= 0 && chain.hold < 0) {
                const std::string& start = clips.all[static_cast<std::size_t>(chain.start)].name;
                if (start.ends_with("runf") || start.ends_with("run_f")) {
                    const std::string prefix = start.substr(0, start.size() - 1);
                    for (int direction = 0; direction < RunDirections; ++direction)
                        posture.run[direction] = clips.Find(prefix + std::string(DirectionNames[direction]));
                    posture.run = WithEveryDirection(posture.run);
                    posture.idle = usualIdle;
                    return posture;
                }
            }
            if (chain.hold < 0 || !chain.holdLoops) return posture;
            const std::string& held = clips.all[static_cast<std::size_t>(chain.hold)].name;
            const auto idle = held.find("idle");
            if (idle == std::string::npos || idle == 0) return posture;
            std::string prefix = held.substr(0, idle);
            if (clips.Find(prefix + "run_f") < 0 && prefix.starts_with("ultimate_")) prefix = "ult_" + prefix.substr(9);
            // Terminus's Siphon runs on "ability_q_run_com_f", as his usual stance on "run_com_f".
            std::string run = prefix + "run_";
            if (clips.Find(run + "f") < 0) run = prefix + "run_com_";
            if (clips.Find(run + "f") < 0) return posture;
            for (int direction = 0; direction < RunDirections; ++direction)
                posture.run[direction] = clips.Find(run + std::string(DirectionNames[direction]));
            posture.run = WithEveryDirection(posture.run);
            posture.idle = chain.hold;
            const auto jump = [&](std::initializer_list<const char*> names) {
                for (const char* name : names)
                    if (const int clip = clips.Find(prefix + name); clip >= 0) return clip;
                return -1;
            };
            // Tyra's ultimate has "ult_jump_com_upstate", and Tiberius's "ult_jump_uploop".
            posture.takeOff = jump({"jump_prejump", "jump_com_prejump", "jump_start"});
            posture.jumpUp = jump({"jump_upstate", "jump_com_upstate", "jump_uploop"});
            posture.jumpDown = jump({"jump_downstate", "jump_com_downstate", "jump_downloop"});
            posture.land = jump({"jump_land", "jump_com_land"});
            return posture;
        }

        // Whether the shot found by its name is the alternate fire's: Grover's "fire_01", whose axe has an ability's name.
        bool NamedAlternateFire(const Stance& stance, const ChampionModel::Clips& clips, const TreeSlots& slots) {
            const std::string& alternate = slots[TreeSlot::Alt].start;
            return stance.fires > 0 && !alternate.empty() && alternate != slots[TreeSlot::Fire].start && clips.Find(alternate) == stance.fire[0];
        }

        // A weapon fired by holding plays the tree's channel through a burst, as a fire mode's chain does, where names alone
        // found a clip nothing plays (Raum's "fire_singletick"). A plain slot's clip is often a running one, which names beat.
        // Some third-person trees' fire slots hold an ability's clips ("ability_rmb_..."), and the weapon's own aren't named so.
        // A held channel is the weapon's own whatever its clips are called, as Yagorath's spray and Moji's are "ability_rmb_...".
        // First person takes only a held channel (Fernando's lance, Grohk's staff, Moji's spray, whose clips are "rmb_..."):
        // its other trees chain single shots that the stance's shots play better.
        void TakeTreeFire(std::vector<AbilityClips>& fireModes, Stance& stance, const ChampionModel::Clips& clips, const std::vector<Words>& names, const TreeSlots& slots, bool firstPerson) {
            const SlotNames& slot = slots[TreeSlot::Fire];
            if (!fireModes.empty() || (firstPerson && !slot.channel)) return;
            const AbilityClips chain = ChainOf(clips, slot, stance.idle);
            if (!firstPerson && !slot.channel && chain.start >= 0 && NamedAlternateFire(stance, clips, slots)) {
                stance.fires = 1;
                stance.fire[0] = chain.start;
                return;
            }

            const auto notShot = [&names](int clip) { return clip >= 0 && std::any_of(names[clip].begin(), names[clip].end(), [](const std::string& word) { return word != "fire" && IsOtherAction(word); }); };
            if (!firstPerson && !slot.channel && (notShot(chain.start) || notShot(chain.hold) || notShot(chain.end))) return;
            // A chain of single shots is the tree's shots in turn, and holds nothing.
            if (!slot.startLoops && chain.hold >= 0 && slots.shots.clips.empty()) {
                fireModes = {chain};
                // Bursts are told apart by the stance's shots.
                if (!stance.fires) stance.fire[stance.fires++] = chain.hold;
                return;
            }
            if (!stance.fires && chain.start >= 0 && !OnlyLeadsIn(names[chain.start])) TakeShotsLike(stance, clips, chain.start);
        }

        Shots ReadShots(const ChampionModel::Clips& clips, const ShotNames& names) {
            Shots shots;
            shots.resetAfter = names.resetAfter;
            shots.resetsOnceOut = names.resetsOnceOut;
            shots.resetsOnReload = names.resetsOnReload;
            shots.chained = names.chained;
            for (const auto& [name, when, rate, held] : names.clips) {
                const int clip = clips.Find(name), heldClip = held ? clips.Find(held->clip) : -1;
                if (clip < 0) continue;
                shots.clips.push_back({clip, when, rate});
                if (heldClip >= 0) shots.clips.back().held = {heldClip, held->seconds, held->blend, held->eased};
            }
            return shots;
        }

        Reload ReadReload(const ChampionModel::Clips& clips, const ReloadNames& names) {
            Reload reload;
            for (const auto& [name, when] : names.clips)
                if (const int clip = clips.Find(name); clip >= 0) reload.clips.push_back({clip, when});
            reload.fit = names.fit;
            return reload;
        }

        // The usual stance and what the toggles make of it shoot as the tree says. A stance swapped to has shots of its own.
        void ShootByTree(Stance& stance, TreePlays& tree) {
            stance.shotsByTree = tree.toggled.stance.shotsByTree = !tree.shots.clips.empty();
        }

        std::vector<PostureStance> ReadPostures(const ChampionModel::Clips& clips, const TreeSlots& slots) {
            const auto find = [&clips](const std::string& name) { return name.empty() ? -1 : clips.Find(name); };
            std::vector<PostureStance> postures;
            for (const auto& names : slots.postures) {
                PostureStance posture{names.posture};
                posture.stance.idle = find(names.idle);
                for (int direction = 0; direction < RunDirections; ++direction)
                    posture.stance.run[direction] = find(names.run[direction]);
                posture.stance.run = WithEveryDirection(posture.stance.run);
                posture.intro = find(names.intro);
                posture.outro = find(names.outro);
                posture.moving = find(names.moving);
                posture.idleAlternate = find(names.idleAlternate);
                posture.alternateReset = names.alternateReset;
                posture.blend = names.blend;
                posture.blendToDefault = names.blendToDefault;
                if (posture.stance.idle >= 0 || posture.stance.run[0] >= 0) postures.push_back(posture);
            }
            return postures;
        }

        // The runs the tree names for a stance. `find` finds a clip by its name.
        template<typename FindClip>
        void TakeRuns(Stance& stance, const StanceNames& names, const FindClip& find) {
            const auto clipsOf = [&](const std::array<std::string, RunDirections>& run) {
                std::array<int, RunDirections> clips{};
                std::transform(run.begin(), run.end(), clips.begin(), find);
                return WithEveryDirection(clips);
            };
            stance.run = clipsOf(names.run);
            stance.leadIn = {clipsOf(names.leadIn), names.leadInBlend};
            stance.fasterRuns.clear();
            for (const auto& faster : names.fasterRuns)
                stance.fasterRuns.push_back({clipsOf(faster)});
        }

        // A stance the tree names, as the toggles switch to, with the usual stance's clips where it names none of its own. Its
        // aim poses are named after its idle, as "ability_04_idle" and "ability_04_aim_cc". A tree that layers an additive
        // ("add_drawn_jump_apex") plays its whole clip here where the set has one, as the stance's own moves are whole.
        Stance TreeStance(const ChampionModel::Clips& clips, const StanceNames& names, const Stance& usual) {
            const auto find = [&clips](const std::string& name) {
                if (name.empty()) return -1;
                if (name.starts_with("add_"))
                    if (const int whole = clips.Find(std::string_view(name).substr(4)); whole >= 0) return whole;
                return clips.Find(name);
            };

            Stance stance = usual;
            stance.idle = find(names.idle);
            if (stance.idle < 0 || stance.idle == usual.idle) return Stance{};
            if (find(names.run[0]) >= 0) TakeRuns(stance, names, find);
            if (const int clip = find(names.takeOff); clip >= 0) stance.takeOff = clip;
            if (const int clip = find(names.jumpUp); clip >= 0) stance.jumpUp = clip;
            if (const int clip = find(names.jumpDown); clip >= 0) stance.jumpDown = clip;
            if (const int clip = find(names.land); clip >= 0) stance.land = clip;
            if (const auto idle = names.idle.find("idle"); idle != std::string::npos && idle > 0) {
                const std::string prefix = names.idle.substr(0, idle) + "aim_";
                if (const int centre = clips.Find(prefix + "cc"); centre >= 0) {
                    stance.aimCentre = centre;
                    stance.aimUp = clips.Find(prefix + "cu");
                    stance.aimDown = clips.Find(prefix + "cd");
                }
            }
            return stance;
        }

        TurnInPlace TurnWith(const ChampionModel::Clips& clips, const TurnNames& names) {
            TurnInPlace turn{{}, names.threshold, names.blend, names.switchShare};
            for (const auto& transition : names.transitions)
                if (const int clip = clips.Find(transition.clip); clip >= 0) turn.transitions.push_back({transition.degrees, clip});
            return turn;
        }

        Calm ReadCalm(const ChampionModel::Clips& clips, const CalmNames& names, const Stance& usual) {
            Calm calm{TreeStance(clips, names.stance, usual), TurnWith(clips, names.turn), names.blend, names.settlesOnce};
            if (calm.stance.idle < 0) return calm;
            Settling& settling = calm.stance.settling;
            settling.blend = names.stance.settlingBlend;
            for (const std::string& name : names.stance.settling)
                if (const int clip = clips.Find(name); clip >= 0) settling.clips.push_back(clip);
            if (names.stance.leadInRested && !settling.clips.empty()) calm.stance.leadIn.rested = clips.all[static_cast<std::size_t>(settling.clips.front())].seconds;
            return calm;
        }

        // A slot's place among the abilities, as in AbilityChains.
        constexpr int AbilityOf(TreeSlot slot) {
            return static_cast<int>(slot) - static_cast<int>(TreeSlot::Alt);
        }

        TreePlays ReadTreePlays(const ChampionModel::Clips& clips, const TreeSlots& slots, const Stance& usual) {
            const auto find = [&clips](const std::string& name) { return name.empty() ? -1 : clips.Find(name); };
            TreePlays plays;
            plays.read = slots.read;
            plays.fire = slots.PlayOf(TreeSlot::Fire);
            plays.reload = slots.PlayOf(TreeSlot::Reload);
            plays.draw = slots.PlayOf(TreeSlot::Retrieve);
            plays.support = slots.PlayOf(TreeSlot::Support);
            for (std::size_t ability = 0; ability < AbilitySlots; ++ability)
                plays.abilities[ability] = slots.plays[static_cast<std::size_t>(TreeSlot::Alt) + ability];
            plays.fireFit = slots[TreeSlot::Fire].fit;
            plays.fireLoops = slots[TreeSlot::Fire].startLoops;
            plays.shots = ReadShots(clips, slots.shots);
            plays.reloads = ReadReload(clips, slots.reload);
            plays.draws = ReadReload(clips, slots.draw);
            plays.drawnFrom = {find(slots.drawnFrom.first), slots.drawnFrom.second};
            for (const OwnDrawNames& draw : slots.ownDraws)
                plays.ownDraws.push_back({draw.ability, draw.after, draw.play, ReadReload(clips, draw.clips)});
            plays.stance.idle = find(slots.stance.idle);
            for (int direction = 0; direction < RunDirections; ++direction)
                plays.stance.run[direction] = find(slots.stance.run[direction]);
            plays.stance.takeOff = find(slots.stance.takeOff);
            plays.stance.jumpUp = find(slots.stance.jumpUp);
            plays.stance.jumpDown = find(slots.stance.jumpDown);
            plays.stance.land = find(slots.stance.land);
            for (const auto& [name, rate] : slots.rates)
                if (const int clip = find(name); clip >= 0) plays.rates.emplace_back(clip, rate);
            for (const auto& [speed, name] : slots.stanceBySpeed)
                if (const int clip = find(name); clip >= 0) plays.stanceBySpeed.emplace_back(speed, clip);
            plays.introduction = find(slots.introduction);
            plays.movementSwitched = find(slots.movementSwitched);
            plays.destroyed = find(slots.destroyed);
            plays.pawnFire = find(slots.pawnFire);
            plays.pawnFireRate = slots.pawnFireRate;
            plays.flying.idle = find(slots.flying.idle);
            for (int direction = 0; direction < RunDirections; ++direction)
                plays.flying.run[direction] = find(slots.flying.run[direction]);
            plays.flying.run = WithEveryDirection(plays.flying.run);
            plays.flyingWindow = slots.flyingWindow;
            plays.flyingBlend = slots.flyingBlend;
            const ToggleNames& toggled = slots.toggled;
            plays.toggled.withAltFire = toggled.withAltFire;
            plays.toggled.stance = TreeStance(clips, toggled.stance, usual);
            plays.toggled.intro = find(toggled.intro);
            plays.toggled.outro = find(toggled.outro);
            plays.toggled.blend = toggled.blend;
            plays.toggled.turnBlend = toggled.turnBlend;
            plays.toggled.additiveBlend = toggled.additiveBlend;
            plays.toggled.stillsRun = toggled.stillsRun;
            plays.toggled.stillsJump = toggled.stillsJump;
            plays.toggled.jumpAfterIntro = toggled.jumpAfterIntro;
            // A toggled fire that only loops, as Viktor's and Vivian's sights fire their "ads_fire" channel with no start.
            const std::string& toggledFire = toggled.fire.start.empty() ? toggled.fire.hold : toggled.fire.start;
            if (toggledFire != slots[TreeSlot::Fire].start) {
                plays.toggled.fire = find(toggledFire);
                plays.toggled.shots = ReadShots(clips, toggled.shots);
                plays.toggled.fireFit = toggled.fire.fit;
                plays.toggled.fireLoops = toggled.fire.channel && toggled.fire.start.empty();
            }
            for (const auto& [share, name] : slots.fireByCharge)
                if (const int clip = find(name); clip >= 0) plays.fireByCharge.emplace_back(share, clip);
            for (const auto& [share, name] : slots.supportByCharge)
                if (const int clip = find(name); clip >= 0) plays.supportByCharge.emplace_back(share, clip);
            for (const std::string& name : slots.supportStances)
                plays.supportStances.push_back(find(name));
            if (std::find(plays.supportStances.begin(), plays.supportStances.end(), -1) != plays.supportStances.end()) plays.supportStances.clear();
            plays.supportStanceReset = slots.supportStanceReset;
            if (slots.nodeClass == "tganimblendbypaladinscharacter_bombking") plays.throwsBomb = plays.setsOffBomb = AbilityOf(TreeSlot::F);
            return plays;
        }

        void TakeGaits(Moves& moves, const ChampionModel::Clips& clips, const std::map<std::string, Gait>& gaits) {
            const auto takeRun = [&](const std::array<int, RunDirections>& run, Gait& gait) {
                if (run[0] < 0) return;
                const auto found = gaits.find(clips.all[static_cast<std::size_t>(run[0])].name);
                if (found != gaits.end()) gait = found->second;
            };
            const auto take = [&](Stance& stance) {
                takeRun(stance.run, stance.gait);
                for (FasterRun& faster : stance.fasterRuns)
                    takeRun(faster.run, faster.gait);
            };

            for (Stance* stance : {&moves.stance, &moves.swapped, &moves.calm.stance, &moves.tree.toggled.stance, &moves.tree.flying})
                take(*stance);
            for (Stance& stance : moves.postures)
                take(stance);
            for (PostureStance& posture : moves.treePostures)
                take(posture.stance);
        }

        void TakeIdleBreaks(Stance& stance, const ChampionModel::Clips& clips, const std::map<std::string, IdleBreakNames>& breaks) {
            const auto found = stance.idle < 0 ? breaks.end() : breaks.find(clips.all[static_cast<std::size_t>(stance.idle)].name);
            if (found == breaks.end()) return;
            const IdleBreakNames& names = found->second;
            stance.breaks = {{}, names.soonest, names.latest, names.endsRound, names.eachRound, names.blendIn, names.blendOut};
            for (int child = 0; const auto& choice : names.choices) {
                if (const int clip = clips.Find(choice.clip); clip >= 0) stance.breaks.choices.push_back({clip, clips.Find(choice.loop), choice.chance, child});
                ++child;
            }
        }

        void TakeIdleRate(Stance& stance, const std::vector<std::pair<int, float>>& rates) {
            const auto own = std::ranges::find(rates, stance.idle, &std::pair<int, float>::first);
            if (own != rates.end()) stance.idleRate = own->second;
        }

        ControlStrength FindStrength(const ChampionModel::Clips& clips, const ControlStrengthNames& names) {
            ControlStrength strength{names.most, names.byClips, names.inverted, {}};
            for (const std::string& name : names.clips)
                if (const int clip = clips.Find(name); clip >= 0) strength.clips.push_back(clip);
            return strength;
        }
    } // namespace

    MovingParts FindMovingParts(const ChampionModel::Clips& clips, const TreeSlots& slots) {
        MovingParts parts;
        for (const SpinnerNames& names : slots.spinners)
            if (const int joint = clips.FindJoint(names.joint); joint >= 0 && (names.spinning || names.firingEquips)) parts.spinners.push_back({joint, names.axis, names.degreesPerSecond, names.firingEquips, names.spinUp, names.spinDown, names.turning, names.resting, FindStrength(clips, names.strength)});
        for (const SwayNames& names : slots.sways) {
            const int joint = clips.FindJoint(names.joint), frame = names.frame.empty() ? joint : clips.FindJoint(names.frame);
            if (joint >= 0 && frame >= 0) parts.sways.push_back({joint, frame, names.turns, names.reach, names.perSecond, FindStrength(clips, names.strength)});
        }
        for (const LockNames& names : slots.locks) {
            const int joint = clips.FindJoint(names.joint), target = clips.FindJoint(names.target);
            if (joint < 0 || target < 0 || clips.parents[static_cast<std::size_t>(joint)] < 0) continue;
            Lock lock{joint, target, names.turnsOnly, names.snapsAt, FindStrength(clips, names.strength)};
            // Most hold through an emote alone, whose clips are a set of their own.
            if (lock.strength.byClips && !lock.strength.inverted && lock.strength.clips.empty()) continue;
            // The engine works out a joint others stand as before those.
            const bool leads = std::ranges::find(parts.locks, joint, &Lock::target) != parts.locks.end();
            parts.locks.insert(leads ? parts.locks.begin() : parts.locks.end(), std::move(lock));
        }
        for (const PartLoopNames& names : slots.loops)
            if (const int clip = clips.Find(names.clip), joint = clips.FindJoint(names.joint); clip >= 0 && joint >= 0) parts.loops.push_back({clip, joint, names.rate});
        for (std::size_t barrel = 0; barrel < slots.barrels.size(); ++barrel)
            for (const std::string& name : slots.barrels[barrel])
                if (const int joint = clips.FindJoint(name); joint >= 0) parts.barrels[barrel].push_back(joint);
        return parts;
    }

    float KeyedAt(std::span<const std::pair<float, float>> keys, float seconds) {
        if (seconds <= keys.front().first) return keys.front().second;
        for (std::size_t key = 1; key < keys.size(); ++key) {
            if (seconds > keys[key].first) continue;
            const auto& [fromTime, fromValue] = keys[key - 1];
            const auto& [toTime, toValue] = keys[key];
            return toTime > fromTime ? fromValue + (toValue - fromValue) * (seconds - fromTime) / (toTime - fromTime) : toValue;
        }
        return keys.back().second;
    }

    float ScaleKeys::At(float seconds) const {
        return keys.empty() ? 1 : KeyedAt(keys, seconds);
    }

    std::vector<ScaleKeys> FindScales(const ChampionModel::Clips& clips, const std::vector<ScaleNames>& names, const AbilityChains& abilities, std::span<const Stance> postures, std::span<const PostureStance> treePostures, const Stance& usual) {
        std::vector<ScaleKeys> scales;
        for (const auto& each : names) {
            ScaleKeys found{each.clip.empty() ? -1 : clips.Find(each.clip), clips.FindJoint(each.joint), each.keys, each.move};
            if ((found.clip < 0 && !each.clip.empty()) || found.joint < 0 || found.keys.empty()) continue;
            std::stable_sort(found.keys.begin(), found.keys.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            scales.push_back(std::move(found));
        }

        const auto isUsual = [&usual](int clip) { return clip == usual.idle || clip == usual.takeOff || clip == usual.jumpUp || clip == usual.jumpDown || clip == usual.land || std::find(usual.run.begin(), usual.run.end(), clip) != usual.run.end(); };
        const auto hasScale = [&scales](int clip, int joint) { return std::any_of(scales.begin(), scales.end(), [clip, joint](const ScaleKeys& each) { return each.clip == clip && each.joint == joint; }); };
        const auto show = [&](int clip, int joint) {
            if (clip >= 0 && !isUsual(clip) && !hasScale(clip, joint)) scales.push_back({clip, joint, {{0.0f, 1.0f}}});
        };

        const auto holdStance = [&](int joint, const Stance& stance) {
            for (const int clip : {stance.idle, stance.takeOff, stance.jumpUp, stance.jumpDown, stance.land})
                show(clip, joint);
            for (const int clip : stance.run)
                show(clip, joint);
        };

        const auto holdsJoint = [&scales](int start, int end, int joint) {
            for (const auto& each : scales) {
                if (each.joint != joint || each.keys.empty()) continue;
                if (each.clip == start && each.keys.back().second >= 0.5f) return true;
                if (each.clip == end && each.keys.front().second >= 0.5f) return true;
            }
            return false;
        };

        // A joint the tree holds hidden that an ability's intro brings out (or outro puts away) stays out through its hold and posture.
        std::vector<int> hiddenJoints;
        for (const auto& each : scales)
            if (each.clip < 0 && each.At(0) < 0.5f && std::find(hiddenJoints.begin(), hiddenJoints.end(), each.joint) == hiddenJoints.end()) hiddenJoints.push_back(each.joint);
        for (const int joint : hiddenJoints) {
            for (std::size_t slot = 0; slot < abilities.size(); ++slot) {
                const AbilityClips& chain = abilities[slot];
                if (!holdsJoint(chain.start, chain.end, joint)) continue;
                show(chain.hold, joint);
                if (slot >= postures.size()) continue;
                holdStance(joint, postures[slot]);
                // A run of the usual stance's shows nothing by itself, though the control stays where the intro set it: the
                // second guns of Ruckus's ultimate, in which he walks as he does slowly without it.
                if (std::ranges::none_of(postures[slot].run, [&](int clip) { return clip >= 0 && isUsual(clip); })) continue;
                const auto intro = std::ranges::find_if(scales, [&](const ScaleKeys& each) { return each.clip == chain.start && each.joint == joint; });
                auto keys = chain.start >= 0 && intro != scales.end() ? intro->keys : std::vector<std::pair<float, float>>{{0.0f, 1.0f}};
                scales.push_back({-1, joint, std::move(keys), {}, static_cast<int>(slot)});
            }
            for (const PostureStance& posture : treePostures) {
                if (!holdsJoint(posture.intro, posture.outro, joint)) continue;
                holdStance(joint, posture.stance);
                show(posture.moving, joint);
                show(posture.idleAlternate, joint);
            }
        }
        return scales;
    }

    MovementTurn FindMovementTurn(const ChampionModel::Clips& clips, const MovementTurnNames& names) {
        MovementTurn turn{names.rate, {}};
        for (const std::string& name : names.clips)
            if (const int clip = clips.Find(name); clip >= 0) turn.clips.push_back(clip);
        return turn;
    }

    Moves Find(const ChampionModel::Clips& clips, const TreeSlots& slots) {
        std::vector<Words> names;
        names.reserve(clips.all.size());
        for (const auto& clip : clips.all)
            names.push_back(Split(clip.name));

        Moves moves;
        const auto families = ReadRunFamilies(names);
        const auto* usual = UsualFamily(families);
        moves.facesMovement = usual && usual->second.count == 1;
        // A single clip is a way of travelling and not a stance, so it says nothing about the other moves.
        const std::string stance = usual && !moves.facesMovement ? usual->first : std::string();
        moves.stance = ReadStance(names, stance, usual ? WithEveryDirection(usual->second.clips) : Stance{}.run);
        // The names alone don't tell that a tree has a run for each speed, or a lead-in before its runs.
        const bool moreThanRuns = !slots.stance.fasterRuns.empty() || !slots.stance.leadIn[0].empty();
        if (moreThanRuns && clips.Find(slots.stance.run[0]) >= 0) TakeRuns(moves.stance, slots.stance, [&clips](const std::string& name) { return clips.Find(name); });
        if (const auto* swapped = usual ? SwappedFamily(names, families, usual->first) : nullptr) moves.swapped = ReadStance(names, swapped->first, WithEveryDirection(swapped->second.clips));
        TakeClimb(moves.stance, moves.swapped, clips, slots);

        // By the names the game asks for: TgPawn.GetDeathAnimName's, and TgPawn_Owl's while Strix holds the pistol.
        moves.stance.death = clips.Find("death");
        const int withPistol = clips.Find("pistol_death");
        moves.swapped.death = withPistol >= 0 ? withPistol : moves.stance.death;

        moves.soar = {clips.Find("soar_intro"), clips.Find("soar_idle"), clips.Find("soar_run_f"), clips.Find("soar_outro"), clips.Find("soar_bank_cc"), clips.Find("soar_bank_lc"), clips.Find("soar_bank_rc"), clips.Find("soar_bank_cu"), clips.Find("soar_bank_cd")};
        moves.upperBody = clips.FindJoint("spine");
        moves.chest = (std::max)(clips.FindJoint("spine1"), moves.upperBody);
        moves.arms = {clips.FindJoint("l_upperarm"), clips.FindJoint("r_upperarm")};
        moves.abilities = ReadAbilities(clips, slots, moves.stance.idle);
        moves.support = ChainOf(clips, slots[TreeSlot::Support], moves.stance.idle);
        moves.deviceSlots = ReadDeviceSlots(clips, slots, moves.stance.idle);
        moves.aims = ReadAims(clips, slots);
        moves.reaches = ReadReaches(clips, slots);
        for (const SlotNames& state : slots.stanceStates)
            moves.stanceStates.push_back(ChainOf(clips, state, moves.stance.idle));
        moves.clipAims = ReadClipAims(clips, slots, moves.stance.idle);
        for (std::size_t ability = 0; ability < AbilitySlots; ++ability) {
            const StanceNames& legs = slots.slots[static_cast<std::size_t>(TreeSlot::Alt) + ability].legs;
            moves.postures[ability] = legs.run[0].empty() ? PostureOf(clips, moves.abilities[ability], moves.stance.idle) : TreeStance(clips, legs, moves.stance);
        }
        moves.fireModes = ReadFireModes(clips, slots, moves.stance.idle);
        TakeTreeFire(moves.fireModes, moves.stance, clips, names, slots, false);
        moves.treePostures = ReadPostures(clips, slots);
        moves.tree = ReadTreePlays(clips, slots, moves.stance);
        // A plain slot's one clip is often a running one, which names beat.
        auto& shots = moves.tree.shots.clips;
        if (shots.size() == 1 && shots.front().when.mode < 0) shots.clear();
        ShootByTree(moves.stance, moves.tree);
        moves.calm = ReadCalm(clips, slots.calm, moves.stance);
        TakeGaits(moves, clips, slots.gaits);
        for (Stance* each : {&moves.stance, &moves.swapped, &moves.calm.stance, &moves.tree.toggled.stance}) {
            TakeIdleBreaks(*each, clips, slots.idleBreaks);
            TakeIdleRate(*each, moves.tree.rates);
        }
        moves.fallBlends = slots.fallBlends;
        moves.roll = {slots.roll.joint.empty() ? -1 : clips.FindJoint(slots.roll.joint), slots.roll.axis, slots.roll.degreesPerSecond};
        for (const std::string& name : slots.roll.clips)
            if (const int clip = clips.Find(name); clip >= 0) moves.roll.clips.push_back(clip);
        moves.parts = FindMovingParts(clips, slots);
        moves.turn = TurnWith(clips, slots.turn);
        moves.emote = clips.Find("emote");
        FindBodyPlays(moves, clips, slots);
        return moves;
    }

    namespace {
        int RidingClip(const ChampionModel::Clips& clips, std::initializer_list<std::string_view> names) {
            for (const auto name : names) {
                if (const int clip = clips.Find("mount_" + std::string(name)); clip >= 0) return clip;
                if (const int clip = clips.Find(name); clip >= 0) return clip;
            }
            return -1;
        }

        Ride StraightRide(const ChampionModel::Clips& clips, bool seated) {
            Ride ride;
            ride.stance.idle = RidingClip(clips, {"idle"});
            ride.stance.run[0] = RidingClip(clips, {"run_f"});
            ride.stance.gait = {SlowestRun, 0.2f, 0.5f};
            ride.seated = seated;
            return ride;
        }

        void TakeRidingFalls(Ride& ride, const ChampionModel::Clips& clips, float riseToFall) {
            ride.stance.takeOff = RidingClip(clips, {"jump_prejump"});
            ride.stance.jumpUp = RidingClip(clips, {"jump_upstate"});
            ride.stance.jumpDown = RidingClip(clips, {"jump_downstate"});
            ride.stance.land = RidingClip(clips, {"jump_land"});

            constexpr float Other = 0.25f;
            auto& blends = ride.fallBlends.seconds;
            for (auto& from : blends)
                from.fill(Other);
            FallBlends::Set(blends, FallState::Standing, FallState::TakeOff, 0.15f);
            FallBlends::Set(blends, FallState::TakeOff, FallState::Rise, 0.1f);
            FallBlends::Set(blends, FallState::Rise, FallState::Fall, riseToFall);
            FallBlends::Set(blends, FallState::Fall, FallState::Land, 0.1f);
            FallBlends::Set(blends, FallState::Land, FallState::Standing, 0.2f);
        }

        void TakeLeans(Ride& ride, const ChampionModel::Clips& clips) {
            ride.leanCentre = RidingClip(clips, {"lean_c", "cc", "aims_c"});
            ride.leanLeft = RidingClip(clips, {"lean_l", "lc", "aims_l"});
            ride.leanRight = RidingClip(clips, {"lean_r", "rc", "aims_r"});
        }
    } // namespace

    Ride FindMountRide(const ChampionModel::Clips& clips, bool seated) {
        Ride ride = StraightRide(clips, seated);
        TakeLeans(ride, clips);
        if (seated) {
            ride.fullLean = 90;
            ride.leanRate = 1.75f;
        }

        // Only a mount with a seat has these, and then neither jumps nor turns to where it goes.
        const int back = RidingClip(clips, {"run_b"});
        if (back < 0) {
            TakeRidingFalls(ride, clips, seated ? 0.3f : 0.4f);
            return ride;
        }

        const int right = RidingClip(clips, {"run_r"}), left = RidingClip(clips, {"run_l"});
        ride.stance.run = WithEveryDirection({ride.stance.run[0], RidingClip(clips, {"run_fr", "run_r"}), right, RidingClip(clips, {"run_br", "run_b"}), back, RidingClip(clips, {"run_bl", "run_b"}), left, RidingClip(clips, {"run_fl", "run_l"})});
        ride.stance.gait.turnRate = 1;
        ride.headingRate = 15;
        return ride;
    }

    Ride FindRiderRide(const ChampionModel::Clips& clips, const Ride& mount) {
        Ride ride = StraightRide(clips, mount.seated);
        if (!mount.seated) {
            TakeRidingFalls(ride, clips, 0.2f);
            TakeLeans(ride, clips);
            return ride;
        }

        // On a seat the rider neither jumps nor leans.
        if (mount.TurnsToMovement()) return ride;
        const int right = RidingClip(clips, {"run_r"}), left = RidingClip(clips, {"run_l"});
        ride.stance.run = WithEveryDirection({ride.stance.run[0], right, right, right, RidingClip(clips, {"run_b"}), left, left, left});
        ride.stance.gait.toRun = 0.4f;
        ride.stance.gait.turnRate = 3.25f;
        return ride;
    }

    HandMoves FindHands(const ChampionModel::Clips& clips, const TreeSlots& slots) {
        std::vector<Words> names;
        names.reserve(clips.all.size());
        for (const auto& clip : clips.all)
            names.push_back(Split(clip.name));
        const auto slot = [&](TreeSlot which) { return clips.Find(slots[which].start); };

        HandMoves moves;
        const auto families = ReadRunFamilies(names);
        // Sha Lin's plain clips hold the bow as idle does, and "drawn" is aiming with it. Seris's only
        // runs are those of an ability, which would turn into it at every step.
        const auto plain = families.find("");
        const auto* usual = plain != families.end() ? &*plain : UsualFamily(families);
        if (usual && !usual->first.empty() && !IsUsualStance(usual->first)) usual = nullptr;
        const std::string stance = usual ? usual->first : std::string();
        moves.stance = ReadHandStance(clips, names, stance, usual ? WithEveryDirection(usual->second.clips) : Stance{}.run);
        // The tree names the additive ("add_sprint_f"), which the set keeps as bare differences: layered against the idle as
        // a run is, it pulled every joint to the eye. The whole pose beside it ("sprint_f") layers as the usual runs do.
        const auto wholePose = [&clips](const std::string& name) { return name.empty() ? -1 : clips.Find(name.starts_with("add_") ? name.substr(4) : name); };
        if (moves.stance.run[0] >= 0 && wholePose(slots.runAdditives[0]) == moves.stance.run[0])
            for (int direction = 1; direction < RunDirections; ++direction)
                if (const int run = wholePose(slots.runAdditives[direction]); run >= 0) moves.stance.run[direction] = run;
        const int treeIdle = slot(TreeSlot::Idle);
        if (moves.stance.idle < 0 || NamedPlainly(names, stance, treeIdle, {"idle"})) moves.stance.idle = treeIdle;
        const int idle = moves.stance.idle;
        // The tree's slot is what firing really plays, as Grover's "axe_throw", while sets keep old "fire"
        // clips nothing plays. Only a lead-in in that slot leaves it to the names.
        const int fire = slot(TreeSlot::Fire);
        const bool namedFire = moves.stance.fires && NamedPlainly(names, stance, moves.stance.fire[0], {"fire"});
        if (fire >= 0 && fire != idle && !(namedFire && OnlyLeadsIn(names[fire]))) TakeShotsLike(moves.stance, clips, fire);
        const int reload = slot(TreeSlot::Reload);
        if (!NamedPlainly(names, stance, moves.stance.reload, {"reload"}) && reload >= 0 && reload != idle) moves.stance.reload = reload;
        if (const auto* swapped = usual ? SwappedToInFirstPerson(names, families, usual->first) : nullptr) moves.swapped = ReadHandStance(clips, names, swapped->first, WithEveryDirection(swapped->second.clips));
        TakeClimb(moves.stance, moves.swapped, clips, slots);
        const auto treeLoops = [&](int clip) { return std::any_of(slots.postures.begin(), slots.postures.end(), [&](const PostureNames& posture) { return !posture.idle.empty() && clips.Find(posture.idle) == clip; }); };
        for (Stance* each : {&moves.stance, &moves.swapped}) {
            if (each->stunned < 0 || treeLoops(each->stunned)) continue;
            const Words& words = names[static_cast<std::size_t>(each->stunned)];
            each->stunnedOnce = std::find(words.begin(), words.end(), "loop") == words.end();
        }
        moves.abilities = ReadAbilities(clips, slots, idle);
        moves.support = ChainOf(clips, slots[TreeSlot::Support], idle);
        moves.deviceSlots = ReadDeviceSlots(clips, slots, idle);
        moves.fireModes = ReadFireModes(clips, slots, idle);
        TakeTreeFire(moves.fireModes, moves.stance, clips, names, slots, true);
        moves.tree = ReadTreePlays(clips, slots, moves.stance);
        moves.tree.toggled.outByShot = moves.tree.toggled.outro >= 0 && std::ranges::any_of(moves.fireModes, [&](const AbilityClips& mode) { return mode.start == moves.tree.toggled.outro; });
        if (moves.tree.setsOffBomb >= 0) moves.tree.setsOffBomb = AbilityOf(TreeSlot::Alt);
        ShootByTree(moves.stance, moves.tree);
        moves.treePostures = ReadPostures(clips, slots);
        for (const auto& names : slots.abilityRuns) {
            HandMoves::AbilityRun run{.equip = names.equip, .anew = names.anew};
            for (int direction = 0; direction < RunDirections; ++direction)
                run.run[direction] = wholePose(names.run[direction]);
            run.run = WithEveryDirection(run.run);
            if (run.run[0] >= 0) moves.abilityRuns.push_back(run);
        }

        for (PostureStance& posture : moves.treePostures)
            TakeIdleBreaks(posture.stance, clips, slots.idleBreaks);
        for (Stance* each : {&moves.stance, &moves.swapped, &moves.tree.toggled.stance}) {
            TakeIdleBreaks(*each, clips, slots.idleBreaks);
            if (each->run[0] < 0) continue;
            const auto gait = slots.gaits.find("add_" + clips.all[static_cast<std::size_t>(each->run[0])].name);
            each->gait = gait != slots.gaits.end() ? gait->second : moves.stance.gait;
        }

        moves.gates = slots.gates;
        moves.fallBlends = slots.fallBlends;
        moves.helplessBlend = slots.helplessBlend;
        for (const auto& names : slots.hitReactions)
            if (const int joint = clips.FindJoint(names.joint); joint >= 0) moves.hitReactions.push_back({joint, names.from});
        const auto clipNamed = [&clips](const std::string& name) { return name.empty() ? -1 : clips.Find(name); };
        moves.glide = clipNamed(slots.glide);
        moves.glideBlend = slots.glideBlend;
        moves.parts = FindMovingParts(clips, slots);
        for (const auto& names : slots.jumpSwaps)
            moves.jumpSwaps.push_back({names.gate, clipNamed(names.up), clipNamed(names.upLoop), clipNamed(names.down), clipNamed(names.land), clipNamed(names.still), names.blends, names.jumpsOnly});
        for (const auto& names : slots.drones) {
            const Drone drone{names.left, clips.FindJoint(names.joint), clipNamed(names.inactive), clipNamed(names.spawned), clipNamed(names.idle), clipNamed(names.destroyed)};
            if (drone.joint >= 0 && drone.inactive >= 0) moves.drones.push_back(drone);
        }

        // A drone's branch may hold another's (Vivian's left from drone_bn, the right from r_drone_bn below it): then its own
        // joints are the branch's children that hold no other drone.
        const auto holds = [&clips](int ancestor, int joint) {
            for (; joint >= 0; joint = clips.parents[static_cast<std::size_t>(joint)])
                if (joint == ancestor) return true;
            return false;
        };

        for (auto& drone : moves.drones) {
            const auto holdsOther = [&](int joint) { return std::any_of(moves.drones.begin(), moves.drones.end(), [&](const Drone& other) { return &other != &drone && holds(joint, other.joint); }); };
            if (!holdsOther(drone.joint)) {
                drone.own.push_back(drone.joint);
                continue;
            }
            for (int joint = 0; joint < static_cast<int>(clips.parents.size()); ++joint)
                if (clips.parents[static_cast<std::size_t>(joint)] == drone.joint && !holdsOther(joint)) drone.own.push_back(joint);
        }
        return moves;
    }

    void FindSplits(HandMoves& moves, const ChampionModel::Clips& clips, const TreeSlots& slots) {
        ChampionModel::BodyParts parts;
        for (const SplitNames& names : slots.splits) {
            std::vector<float> shares(clips.parents.size(), 0.0f);
            bool any = false;
            for (const std::string& name : names.joints) {
                const int joint = clips.FindJoint(name);
                if (joint < 0) continue;
                any = true;
                std::fill(shares.begin() + joint, shares.begin() + clips.ends[static_cast<std::size_t>(joint)], 1.0f);
                if (!names.inPlace && clips.parents[static_cast<std::size_t>(joint)] >= 0) parts.keepTurn.push_back(joint);
            }
            if (!any) continue;

            HandMoves::Split split;
            split.part = static_cast<int>(parts.parts.size());
            parts.parts.emplace_back().fill(split.part);
            parts.shares.push_back(std::move(shares));
            const auto has = [&names](int child) { return ((names.slots >> child) & 1u) != 0; };
            const auto hasSlot = [&has](TreeSlot slot) { return has(static_cast<int>(slot)); };
            const auto playOf = [&names](TreeSlot slot) { return names.plays[static_cast<std::size_t>(slot)]; };
            split.shoots = hasSlot(TreeSlot::Fire);
            split.reloads = hasSlot(TreeSlot::Reload);
            split.tree = moves.tree;
            split.tree.fire = playOf(TreeSlot::Fire);
            split.tree.reload = playOf(TreeSlot::Reload);
            split.tree.draw = playOf(TreeSlot::Retrieve);
            split.tree.support = playOf(TreeSlot::Support);
            if (!hasSlot(TreeSlot::Retrieve)) split.tree.draws.clips.clear();
            split.tree.ownDraws.clear();
            split.ownWeapon = !names.shots.clips.empty() || !names.reload.clips.empty() || !names.draw.clips.empty();
            if (!names.shots.clips.empty()) split.tree.shots = ReadShots(clips, names.shots);
            if (!names.reload.clips.empty()) split.tree.reloads = ReadReload(clips, names.reload);
            if (!names.draw.clips.empty()) split.tree.draws = ReadReload(clips, names.draw);
            split.stands = ReadReload(clips, names.stands);
            split.overHands = names.overHands;
            if (hasSlot(TreeSlot::Support)) split.support = moves.support;
            for (std::size_t ability = 0; ability < AbilitySlots; ++ability) {
                const int child = static_cast<int>(TreeSlot::Alt) + static_cast<int>(ability);
                if (!has(child)) continue;
                split.tree.abilities[ability] = names.plays[static_cast<std::size_t>(child)];
                const AbilityClips own = ChainOf(clips, names.abilities[ability], moves.stance.idle);
                split.abilities[ability] = own.Any() ? own : moves.abilities[ability];
            }
            for (DeviceSlot slot : moves.deviceSlots) {
                if (!has(slot.child)) continue;
                slot.play = names.plays[static_cast<std::size_t>(slot.child)];
                split.deviceSlots.push_back(slot);
            }
            moves.splits.push_back(std::move(split));
        }
        if (moves.splits.empty()) return;

        std::ranges::sort(parts.keepTurn);
        parts.keepTurn.erase(std::unique(parts.keepTurn.begin(), parts.keepTurn.end()), parts.keepTurn.end());
        moves.splitParts = std::make_shared<const ChampionModel::BodyParts>(std::move(parts));
    }
} // namespace MatchLedger::ChampionMoves
