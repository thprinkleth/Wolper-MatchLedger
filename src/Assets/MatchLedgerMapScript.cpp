#include "Assets/MatchLedgerMapScript.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>
#include <queue>
#include <set>
#include "Assets/MatchLedgerGameFiles.h"
#include "Assets/MatchLedgerPackageObjects.h"
#include "Model/MatchLedgerPlayback.h"
#include "Product/MatchLedgerRuntime.h"
#include "Support/MatchLedgerText.h"
#include "src/Game/GamePackage.h"

namespace fs = std::filesystem;

namespace MatchLedger::MapScript {
    namespace {
        using PackageObjects::Property;

        // The engine's own, when a map leaves them unset: SequenceEvent fires once, the game's own events and a remote
        // event without end, and a touch waits a tenth of a second before it fires again. A trigger's cylinder is 40 by 40.
        constexpr int EventTriggersByDefault = 1;
        constexpr float TouchRetriggerByDefault = 0.1f;
        constexpr float TriggerSizeByDefault = 40;
        // A champion's own cylinder, near enough for whether it overlaps a trigger.
        constexpr float PawnRadius = 40, PawnHalfHeight = 90;
        // Against a script whose ops fire each other without end at one moment.
        constexpr std::size_t MostSteps = 4'000'000;

        template<class T>
        T ValueOr(const Property& property, T otherwise) {
            if (property.value.size() < sizeof(T)) return otherwise;
            T value{};
            std::memcpy(&value, property.value.data(), sizeof(T));
            return value;
        }

        std::string TextOf(const Property& property) {
            GamePackage::Reader reader(property.value);
            return Text::Lower(reader.ReadString());
        }

        struct Level {
            std::string name;
            GamePackage::Package package;
        };

        std::string NameOf(const Level& level, const Property& property) {
            GamePackage::Reader reader(property.value);
            return Text::Lower(level.package.ReadName(reader));
        }

        // Export index of an object reference, or -1 for none or one in another package.
        int ExportOf(const Level& level, const Property& property) {
            const auto reference = ValueOr<std::int32_t>(property, 0);
            return reference > 0 && static_cast<std::size_t>(reference) <= level.package.exports.size() ? reference - 1 : -1;
        }

        std::vector<int> ExportsOf(const Level& level, const Property& property) {
            std::vector<int> found;
            GamePackage::Reader reader(property.value);
            const std::size_t count = reader.ReadSize();
            for (std::size_t each = 0; each < count && !reader.Failed(); ++each) {
                const auto reference = reader.Read<std::int32_t>();
                if (!reader.Failed() && reference > 0 && static_cast<std::size_t>(reference) <= level.package.exports.size()) found.push_back(reference - 1);
            }
            return found;
        }

        Kind KindOf(const std::string& className) {
            static const std::map<std::string, Kind, std::less<>> known = {
                {"seqevent_levelloaded", Kind::LevelLoaded},
                {"seqevent_touch", Kind::Touch},
                {"tgseqevent_botspawned", Kind::BotSpawned},
                {"tgseqevent_botdied", Kind::BotDied},
                {"tgseqevent_chaosobjectiveactive", Kind::ObjectiveActive},
                {"tgseqevent_spawngatedeactivate", Kind::GatesOpen},
                {"tgseqevent_spawngateactivate", Kind::GatesShut},
                {"seqevent_remoteevent", Kind::RemoteEvent},
                {"seqact_activateremoteevent", Kind::ActivateRemoteEvent},
                {"seqact_interp", Kind::Interp},
                {"seqact_togglehidden", Kind::ToggleHidden},
                {"seqact_toggle", Kind::Toggle},
                {"seqact_changecollision", Kind::ChangeCollision},
                {"seqact_gate", Kind::Gate},
                {"seqact_delay", Kind::Delay},
                {"seqact_setbool", Kind::SetBool},
                {"seqact_setint", Kind::SetInt},
                {"seqact_addint", Kind::AddInt},
                {"seqact_subtractint", Kind::SubtractInt},
                {"seqcond_compareint", Kind::CompareInt},
                {"seqcond_comparebool", Kind::CompareBool},
                {"tgseqact_gettaskforcenumber", Kind::TaskForceNumber},
                {"tgseqcond_isspectating", Kind::Spectating},
            };
            if (const auto found = known.find(className); found != known.end()) return found->second;
            return className.starts_with("seqcond_") || className.starts_with("tgseqcond_") ? Kind::Condition : Kind::Other;
        }

        bool IsOp(const std::string& className) {
            for (const char* prefix : {"seqact_", "seqevent_", "seqcond_", "tgseqact_", "tgseqevent_", "tgseqcond_"})
                if (className.starts_with(prefix)) return true;
            return false;
        }

        Variable::Type VariableTypeOf(const std::string& className) {
            if (className == "seqvar_object") return Variable::Type::Object;
            if (className == "seqvar_int") return Variable::Type::Int;
            if (className == "seqvar_bool") return Variable::Type::Bool;
            if (className == "seqvar_float") return Variable::Type::Float;
            if (className == "seqvar_named") return Variable::Type::Named;
            return Variable::Type::Other;
        }

        class Reader {
        public:
            explicit Reader(std::vector<std::unique_ptr<Level>>& levels) : levels_(levels) {}

            Script Read() {
                for (std::size_t level = 0; level < levels_.size(); ++level)
                    Catalogue(level);
                for (std::size_t level = 0; level < levels_.size(); ++level) {
                    const auto& exports = levels_[level]->package.exports;
                    for (std::size_t index = 0; index < exports.size(); ++index) {
                        if (const auto op = opAt_.find({level, index}); op != opAt_.end()) ReadOp(level, index, script_.ops[static_cast<std::size_t>(op->second)]);
                        if (const auto variable = variableAt_.find({level, index}); variable != variableAt_.end()) ReadVariable(level, index, script_.variables[static_cast<std::size_t>(variable->second)]);
                    }
                }
                NameVariables();
                BindActors();
                return std::move(script_);
            }

        private:
            using Where = std::pair<std::size_t, std::size_t>; // Level, export.

            void Catalogue(std::size_t level) {
                const GamePackage::Package& package = levels_[level]->package;
                for (std::size_t index = 0; index < package.exports.size(); ++index) {
                    const std::string className = package.ClassName(package.exports[index]);
                    if (IsOp(className)) {
                        opAt_[{level, index}] = static_cast<int>(script_.ops.size());
                        Op op;
                        op.kind = KindOf(className);
                        op.maxTriggers = className.starts_with("tgseqevent_") || op.kind == Kind::RemoteEvent || className == "seqevent_console" ? 0 : EventTriggersByDefault;
                        if (op.kind == Kind::Touch) op.retrigger = TouchRetriggerByDefault;
                        script_.ops.push_back(std::move(op));
                    } else if (className.starts_with("seqvar_")) {
                        variableAt_[{level, index}] = static_cast<int>(script_.variables.size());
                        script_.variables.push_back({VariableTypeOf(className)});
                    } else if (className == "interpdata") {
                        // Matinee data is a variable the interp links to as its Data.
                        variableAt_[{level, index}] = static_cast<int>(script_.variables.size());
                        script_.variables.push_back({Variable::Type::Other});
                        matineeOf_[{level, index}] = -1;
                    } else if (className == "tgchaoscapturepoint" && level == 0) {
                        pointAt_[index] = static_cast<int>(pointAt_.size());
                    }
                }
            }

            template<class Visit>
            bool ReadObject(std::size_t level, std::size_t index, Visit&& visit) {
                GamePackage::Package& package = levels_[level]->package;
                const auto data = package.ExportData(index);
                return data && PackageObjects::ReadObjectProperties(package, package.exports[index], *data, visit);
            }

            template<class Visit>
            bool ReadActor(std::size_t level, int index, Visit&& visit) {
                if (index < 0) return false;
                GamePackage::Package& package = levels_[level]->package;
                const auto data = package.ExportData(static_cast<std::size_t>(index));
                return data && PackageObjects::ReadActorProperties(package, package.exports[static_cast<std::size_t>(index)], *data, visit);
            }

            template<class Visit>
            bool ReadComponent(std::size_t level, int index, Visit&& visit) {
                if (index < 0) return false;
                GamePackage::Package& package = levels_[level]->package;
                const auto data = package.ExportData(static_cast<std::size_t>(index));
                return data && PackageObjects::ReadComponentProperties(package, package.exports[static_cast<std::size_t>(index)], *data, visit);
            }

            int OpOf(std::size_t level, int index) const {
                const auto found = opAt_.find({level, static_cast<std::size_t>(index)});
                return index < 0 || found == opAt_.end() ? -1 : found->second;
            }

            int VariableOf(std::size_t level, int index) const {
                const auto found = variableAt_.find({level, static_cast<std::size_t>(index)});
                return index < 0 || found == variableAt_.end() ? -1 : found->second;
            }

            void ReadOp(std::size_t level, std::size_t index, Op& op) {
                const Level& from = *levels_[level];
                const auto& package = from.package;
                int originator = -1, data = -1;
                ReadObject(level, index, [&](const Property& property) {
                    const std::string& name = property.name;
                    if (name == "inputlinks") {
                        PackageObjects::ReadList(
                            package, property,
                            [&](const Property& member) {
                                if (member.name == "linkdesc") op.inputs.push_back(TextOf(member));
                            },
                            [] {});
                    } else if (name == "outputlinks") {
                        Output output;
                        PackageObjects::ReadList(
                            package, property,
                            [&](const Property& member) {
                                if (member.name == "linkdesc") output.name = TextOf(member);
                                if (member.name == "activatedelay") output.delay = ValueOr(member, 0.0f);
                                if (member.name != "links") return;
                                Link link;
                                PackageObjects::ReadList(
                                    package, member,
                                    [&](const Property& inner) {
                                        if (inner.name == "linkedop") link.op = OpOf(level, ExportOf(from, inner));
                                        if (inner.name == "inputlinkidx") link.input = ValueOr<std::int32_t>(inner, 0);
                                    },
                                    [&] {
                                        if (link.op >= 0) output.links.push_back(link);
                                        link = {};
                                    });
                            },
                            [&] {
                                op.outputs.push_back(std::move(output));
                                output = {};
                            });
                    } else if (name == "variablelinks") {
                        VariableLink link;
                        PackageObjects::ReadList(
                            package, property,
                            [&](const Property& member) {
                                if (member.name == "linkdesc") link.name = TextOf(member);
                                if (member.name == "linkedvariables")
                                    for (const int variable : ExportsOf(from, member))
                                        if (const int at = VariableOf(level, variable); at >= 0) {
                                            link.variables.push_back(at);
                                            if (link.name == "data" || matineeOf_.contains({level, static_cast<std::size_t>(variable)})) data = variable;
                                        }
                            },
                            [&] {
                                op.variables.push_back(std::move(link));
                                link = {};
                            });
                    } else if (name == "eventlinks") {
                        PackageObjects::ReadList(
                            package, property,
                            [&](const Property& member) {
                                if (member.name != "linkedevents") return;
                                for (const int event : ExportsOf(from, member))
                                    if (const int at = OpOf(level, event); at >= 0) op.events.push_back(at);
                            },
                            [] {});
                    } else if (name == "collisiontype") {
                        const std::string type = NameOf(from, property);
                        op.solid = type == "collide_blockall" || type == "collide_blockallbutweapons";
                    } else if (name == "originator") {
                        originator = ExportOf(from, property);
                    } else if (name == "maxtriggercount") {
                        op.maxTriggers = ValueOr<std::int32_t>(property, op.maxTriggers);
                    } else if (name == "retriggerdelay") {
                        op.retrigger = ValueOr(property, op.retrigger);
                    } else if (name == "benabled") {
                        op.enabled = property.flag;
                    } else if (name == "eventname") {
                        op.name = NameOf(from, property);
                    } else if (name == "playrate") {
                        op.playRate = ValueOr(property, op.playRate);
                    } else if (name == "blooping") {
                        op.looping = property.flag;
                    } else if (name == "bforcestartpos") {
                        op.startsThere = property.flag;
                    } else if (name == "forcestartposition") {
                        op.startAt = ValueOr(property, op.startAt);
                    } else if (name == "bopen") {
                        op.open = property.flag;
                    } else if (name == "autoclosecount") {
                        op.autoClose = ValueOr<std::int32_t>(property, 0);
                    } else if (name == "duration") {
                        op.duration = ValueOr(property, op.duration);
                    } else if (name == "valuea") {
                        op.valueA = ValueOr<std::int32_t>(property, 0);
                    } else if (name == "valueb") {
                        op.valueB = ValueOr<std::int32_t>(property, 0);
                    } else if (name == "defaultvalue" && op.kind == Kind::SetBool) {
                        op.valueA = property.flag ? 1 : 0;
                    } else if (name == "value" && op.kind == Kind::SetInt) {
                        op.valueA = ValueOr<std::int32_t>(property, 0);
                    }
                });
                if (op.kind == Kind::Touch) ReadTrigger(level, originator, op);
                if (op.kind == Kind::BotSpawned || op.kind == Kind::BotDied)
                    ReadActor(level, originator, [&](const Property& property) {
                        if (property.name == "s_ntaskforce") op.team = property.value.size() == 1 ? property.value[0] : ValueOr<std::int32_t>(property, 0);
                    });
                if (op.kind == Kind::ObjectiveActive && level == 0 && originator >= 0)
                    if (const auto point = pointAt_.find(static_cast<std::size_t>(originator)); point != pointAt_.end()) op.point = point->second;
                if (op.kind == Kind::Interp && data >= 0) op.matinee = MatineeAt(level, static_cast<std::size_t>(data));
            }

            // Only a trigger's cylinder is known; a touch of a volume never fires.
            void ReadTrigger(std::size_t level, int trigger, Op& op) {
                if (trigger < 0 || levels_[level]->package.ClassName(levels_[level]->package.exports[static_cast<std::size_t>(trigger)]) != "trigger") return;
                int cylinder = -1;
                ReadActor(level, trigger, [&](const Property& property) {
                    if (property.name == "location" && property.value.size() == sizeof(op.at)) std::memcpy(op.at.data(), property.value.data(), sizeof(op.at));
                    if (property.name == "cylindercomponent") cylinder = ExportOf(*levels_[level], property);
                });
                op.radius = op.height = TriggerSizeByDefault;
                ReadComponent(level, cylinder, [&](const Property& property) {
                    if (property.name == "collisionradius") op.radius = ValueOr(property, op.radius);
                    if (property.name == "collisionheight") op.height = ValueOr(property, op.height);
                });
            }

            void ReadVariable(std::size_t level, std::size_t index, Variable& variable) {
                const Level& from = *levels_[level];
                const auto at = static_cast<int>(&variable - script_.variables.data());
                ReadObject(level, index, [&](const Property& property) {
                    if (property.name == "intvalue" || property.name == "bvalue") variable.number = ValueOr<std::int32_t>(property, 0);
                    if (property.name == "floatvalue") variable.real = ValueOr(property, 0.0f);
                    if (property.name == "varname") named_.try_emplace(NameOf(from, property), at);
                    if (property.name == "findvarname") findName_[at] = NameOf(from, property);
                    if (property.name != "objvalue") return;
                    if (const int object = ExportOf(from, property); object >= 0) objectOf_[at] = {level, static_cast<std::size_t>(object)};
                });
            }

            void NameVariables() {
                for (const auto& [variable, name] : findName_)
                    if (const auto found = named_.find(name); found != named_.end()) script_.variables[static_cast<std::size_t>(variable)].target = found->second;
            }

            int MatineeAt(std::size_t level, std::size_t index) {
                int& known = matineeOf_[{level, index}];
                if (known >= 0) return known;
                const Level& from = *levels_[level];
                Matinee matinee;
                std::vector<int> groups;
                ReadObject(level, index, [&](const Property& property) {
                    if (property.name == "interplength") matinee.length = ValueOr(property, 0.0f);
                    if (property.name == "interpgroups") groups = ExportsOf(from, property);
                });
                for (const int group : groups) {
                    if (from.package.ClassName(from.package.exports[static_cast<std::size_t>(group)]) != "interpgroup") continue;
                    std::string name;
                    std::vector<int> tracks;
                    ReadObject(level, static_cast<std::size_t>(group), [&](const Property& property) {
                        if (property.name == "groupname") name = NameOf(from, property);
                        if (property.name == "interptracks") tracks = ExportsOf(from, property);
                    });
                    for (const int track : tracks)
                        if (from.package.ClassName(from.package.exports[static_cast<std::size_t>(track)]) == "interptrackmove") {
                            matinee.groups.emplace_back(name, ReadMove(level, static_cast<std::size_t>(track)));
                            break;
                        }
                }
                known = static_cast<int>(script_.matinees.size());
                script_.matinees.push_back(std::move(matinee));
                return known;
            }

            Move ReadMove(std::size_t level, std::size_t index) {
                const Level& from = *levels_[level];
                Move move;
                ReadObject(level, index, [&](const Property& property) {
                    if (property.name == "moveframe") move.relative = NameOf(from, property) == "imf_relativetoinitial";
                    if (property.name != "postrack" && property.name != "eulertrack") return;
                    Curve& curve = property.name == "postrack" ? move.position : move.rotation;
                    GamePackage::Reader members(property.value);
                    PackageObjects::ReadProperties(from.package, members, [&](const Property& list) {
                        if (list.name != "points") return;
                        Curve::Key key;
                        PackageObjects::ReadList(
                            from.package, list,
                            [&](const Property& member) {
                                const auto vector = [&member](Vector& out) {
                                    if (member.value.size() == sizeof(out)) std::memcpy(out.data(), member.value.data(), sizeof(out));
                                };
                                if (member.name == "inval") key.in = ValueOr(member, 0.0f);
                                if (member.name == "outval") vector(key.out);
                                if (member.name == "arrivetangent") vector(key.arrive);
                                if (member.name == "leavetangent") vector(key.leave);
                                if (member.name == "interpmode") {
                                    const std::string mode = NameOf(from, member);
                                    key.mode = mode == "cim_linear" ? Curve::Mode::Linear : mode == "cim_constant" ? Curve::Mode::Constant : Curve::Mode::Curve;
                                }
                            },
                            [&] {
                                curve.keys.push_back(key);
                                key = {};
                            });
                    });
                });
                return move;
            }

            // The InterpActors the interps move and the toggles hide, each bound to the Matinee group its link names, and the
            // walls the script switches.
            void BindActors() {
                std::map<Where, int> actorAt, wallAt;
                const auto objectOfClass = [&](int& variable, std::string_view kind) -> const Where* {
                    while (variable >= 0 && script_.variables[static_cast<std::size_t>(variable)].type == Variable::Type::Named)
                        variable = script_.variables[static_cast<std::size_t>(variable)].target;
                    const auto object = objectOf_.find(variable);
                    if (variable < 0 || object == objectOf_.end()) return nullptr;
                    const GamePackage::Package& package = levels_[object->second.first]->package;
                    return package.ClassName(package.exports[object->second.second]).find(kind) == std::string::npos ? nullptr : &object->second;
                };
                const auto wallOf = [&](int variable) {
                    const Where* where = objectOfClass(variable, "blockingvolume");
                    if (!where) return -1;
                    const auto [found, added] = wallAt.try_emplace(*where, static_cast<int>(script_.walls.size()));
                    if (added) script_.walls.push_back({levels_[where->first]->name, where->second});
                    return found->second;
                };
                const auto actorOf = [&](int variable) {
                    const Where* where = objectOfClass(variable, "interpactor");
                    if (!where) return -1;
                    const auto [level, index] = *where;
                    const auto [found, added] = actorAt.try_emplace(*where, static_cast<int>(script_.actors.size()));
                    if (added) {
                        Actor actor;
                        actor.level = levels_[level]->name;
                        actor.exportIndex = index;
                        ReadActor(level, static_cast<int>(index), [&](const Property& property) {
                            if (property.name == "location" && property.value.size() == sizeof(actor.location)) std::memcpy(actor.location.data(), property.value.data(), sizeof(actor.location));
                            if (property.name == "rotation" && property.value.size() == sizeof(actor.rotation)) std::memcpy(actor.rotation.data(), property.value.data(), sizeof(actor.rotation));
                            if (property.name == "bhidden") actor.hidden = property.flag;
                        });
                        script_.actors.push_back(std::move(actor));
                    }
                    script_.variables[static_cast<std::size_t>(variable)].actor = found->second;
                    return found->second;
                };

                for (std::size_t at = 0; at < script_.ops.size(); ++at) {
                    Op& op = script_.ops[at];
                    if (op.kind == Kind::ToggleHidden) {
                        for (const VariableLink& link : op.variables)
                            for (const int variable : link.variables)
                                actorOf(variable);
                    }
                    if (op.kind == Kind::Toggle || op.kind == Kind::ChangeCollision) {
                        for (const VariableLink& link : op.variables)
                            for (const int variable : link.variables)
                                if (const int wall = wallOf(variable); wall >= 0) op.walls.push_back(wall);
                    }
                    if (op.kind != Kind::Interp || op.matinee < 0) continue;
                    const Matinee& matinee = script_.matinees[static_cast<std::size_t>(op.matinee)];
                    for (const VariableLink& link : op.variables) {
                        const auto group = std::find_if(matinee.groups.begin(), matinee.groups.end(), [&link](const auto& each) { return each.first == link.name; });
                        if (group == matinee.groups.end()) continue;
                        for (const int variable : link.variables)
                            if (const int actor = actorOf(variable); actor >= 0) script_.actors[static_cast<std::size_t>(actor)].moves.emplace_back(static_cast<int>(at), static_cast<int>(group - matinee.groups.begin()));
                    }
                }
                // Objects the script only ever holds as players or gives to other ops keep no actor.
                for (auto& [variable, where] : objectOf_)
                    if (const auto found = actorAt.find(where); found != actorAt.end()) script_.variables[static_cast<std::size_t>(variable)].actor = found->second;
            }

            std::vector<std::unique_ptr<Level>>& levels_;
            Script script_;
            std::map<Where, int> opAt_, variableAt_, matineeOf_;
            std::map<std::size_t, int> pointAt_;
            std::map<int, Where> objectOf_; // By variable.
            std::map<int, std::string> findName_;
            std::map<std::string, int> named_;
        };

        // The persistent level and the levels its WorldInfo streams in.
        std::vector<std::unique_ptr<Level>> OpenLevels(const std::string& map) {
            std::vector<std::unique_ptr<Level>> levels;
            const auto open = [&levels](const std::string& name) {
                auto level = std::make_unique<Level>();
                level->name = Text::Lower(name);
                if (name.empty() || name.find_first_of("\\/:") != std::string::npos || !level->package.Open(Runtime::CookedFolder() / (fs::path(name).wstring() + L".upk"))) return false;
                levels.push_back(std::move(level));
                return true;
            };
            if (!open(map)) return levels;
            GamePackage::Package& persistent = levels.front()->package;
            std::vector<int> streamed;
            for (std::size_t index = 0; index < persistent.exports.size(); ++index) {
                if (persistent.ClassName(persistent.exports[index]) != "worldinfo") continue;
                if (const auto data = persistent.ExportData(index))
                    PackageObjects::ReadActorProperties(persistent, persistent.exports[index], *data, [&](const Property& property) {
                        if (property.name == "streaminglevels") streamed = ExportsOf(*levels.front(), property);
                    });
                break;
            }
            std::set<std::string> names;
            for (const int streaming : streamed) {
                const auto data = persistent.ExportData(static_cast<std::size_t>(streaming));
                if (!data) continue;
                PackageObjects::ReadObjectProperties(persistent, persistent.exports[static_cast<std::size_t>(streaming)], *data, [&](const Property& property) {
                    if (property.name == "packagename") names.insert(NameOf(*levels.front(), property));
                });
            }
            for (const std::string& name : names)
                if (name != levels.front()->name) open(name);
            return levels;
        }

        std::mutex mutex;
        std::map<std::string, std::shared_ptr<const Script>> scripts; // Null while being read.

        // ----- playing -----

        bool SwitchedOn(const Played::Switches& switches, float clock, bool atFirst) {
            const auto after = std::upper_bound(switches.begin(), switches.end(), clock, [](float at, const auto& each) { return at < each.first; });
            return after == switches.begin() ? atFirst : (after - 1)->second;
        }

        struct Pending {
            enum class What : std::uint8_t {
                Input,
                Fire,
                Finish
            };

            float at = 0;
            std::uint64_t order = 0;
            What what = What::Input;
            int op = -1;
            int index = 0; // An input, or for Fire an output.
            int pawn = -1;
            std::uint32_t generation = 0;

            bool operator>(const Pending& other) const {
                return at != other.at ? at > other.at : order > other.order;
            }
        };

        class Player {
        public:
            Player(const Script& script, const Facts& facts) : script_(script), facts_(facts), states_(script.ops.size()), values_(script.variables.size()), hidden_(script.actors.size()) {
                played_.runs.resize(script.ops.size());
                played_.hidden.resize(script.actors.size());
                played_.stands.resize(script.walls.size());
                for (std::size_t op = 0; op < script.ops.size(); ++op) {
                    states_[op].enabled = script.ops[op].enabled;
                    states_[op].open = script.ops[op].open;
                    states_[op].closesIn = script.ops[op].autoClose;
                }
                for (std::size_t variable = 0; variable < script.variables.size(); ++variable) {
                    const Variable& each = script.variables[variable];
                    values_[variable] = {each.number, each.real, -1, each.actor};
                }
                for (std::size_t actor = 0; actor < script.actors.size(); ++actor)
                    hidden_[actor] = script.actors[actor].hidden;
            }

            Played Play() {
                Happenings();
                for (std::size_t steps = 0; !queue_.empty() && steps < MostSteps; ++steps) {
                    const Pending next = queue_.top();
                    queue_.pop();
                    if (next.at > facts_.end) break;
                    now_ = next.at;
                    switch (next.what) {
                        case Pending::What::Fire:
                            Fire(next.op, next.index, next.pawn);
                            break;
                        case Pending::What::Input:
                            Activate(next.op, next.index, next.pawn);
                            break;
                        case Pending::What::Finish:
                            if (states_[static_cast<std::size_t>(next.op)].generation == next.generation) Finish(next.op);
                            break;
                    }
                }
                return std::move(played_);
            }

        private:
            struct State {
                bool enabled = true, open = true;
                int triggers = 0, closesIn = 0;
                float lastTrigger = -std::numeric_limits<float>::infinity();
                // An interp's or a delay's.
                bool started = false, running = false, paused = false, backwards = false;
                float position = 0, since = 0, left = 0;
                std::uint32_t generation = 0;
            };

            struct Value {
                int number = 0;
                float real = 0;
                int pawn = -1;
                int actor = -1;
            };

            void Push(Pending pending) {
                pending.order = order_++;
                queue_.push(pending);
            }

            int OutputNamed(const Op& op, std::string_view name) const {
                for (std::size_t output = 0; output < op.outputs.size(); ++output)
                    if (op.outputs[output].name == name) return static_cast<int>(output);
                return -1;
            }

            void Happen(float at, int op, std::string_view output, int pawn = -1) {
                const int index = OutputNamed(script_.ops[static_cast<std::size_t>(op)], output);
                if (index >= 0) Push({at, 0, Pending::What::Fire, op, index, pawn});
            }

            void Happenings() {
                for (std::size_t at = 0; at < script_.ops.size(); ++at) {
                    const Op& op = script_.ops[at];
                    const int index = static_cast<int>(at);
                    switch (op.kind) {
                        case Kind::LevelLoaded:
                            Happen(0, index, "loaded and visible");
                            Happen(0, index, "beginning of level");
                            break;
                        case Kind::Touch:
                            Touches(index);
                            break;
                        case Kind::BotSpawned:
                        case Kind::BotDied:
                            Bots(index);
                            break;
                        case Kind::ObjectiveActive:
                            Objectives(index);
                            break;
                        case Kind::GatesOpen:
                        case Kind::GatesShut:
                            for (const Playback::GateChange& change : Playback::GateChanges(facts_.objective))
                                if (change.kind == 0 && change.open == (op.kind == Kind::GatesOpen)) Happen((std::max)(change.at, 0.0f), index, "out");
                            break;
                        default:
                            break;
                    }
                }
            }

            static bool Overlaps(const Op& trigger, const TrackRecord& point) {
                if (point.flags & TrackAvatar) return false;
                const float dx = point.x - trigger.at[0], dy = point.y - trigger.at[1], reach = trigger.radius + PawnRadius;
                return dx * dx + dy * dy < reach * reach && std::abs(point.z - trigger.at[2]) < trigger.height + PawnHalfHeight;
            }

            // A player touches while their pawn overlaps, and stops touching when it leaves or the track breaks off, as at a death.
            void Touches(int index) {
                const Op& op = script_.ops[static_cast<std::size_t>(index)];
                if (op.radius <= 0) return;
                for (std::size_t pawn = 0; pawn < facts_.pawns.size(); ++pawn) {
                    bool inside = false;
                    float last = 0;
                    for (const TrackRecord& point : facts_.pawns[pawn].track) {
                        if (inside && point.at - last > LongestTrackGap) {
                            Happen(last, index, "untouched", static_cast<int>(pawn));
                            inside = false;
                        }
                        const bool now = Overlaps(op, point);
                        if (now != inside) Happen(point.at, index, now ? "touched" : "untouched", static_cast<int>(pawn));
                        inside = now;
                        last = point.at;
                    }
                    if (inside && facts_.end - last > LongestTrackGap) Happen(last, index, "untouched", static_cast<int>(pawn));
                }
            }

            static bool PayloadOut(const ObjectiveRecord& record, int team) {
                return record.attackers == team && (record.flags & (ObjectiveRoundEnding | ObjectiveMatchOver)) == 0;
            }

            // The factory's bot is the payload, which the game spawns as a push begins and kills as it ends.
            void Bots(int index) {
                const Op& op = script_.ops[static_cast<std::size_t>(index)];
                if (op.team != 1 && op.team != 2) return;
                const bool spawned = op.kind == Kind::BotSpawned;
                bool out = false;
                for (const ObjectiveRecord& record : facts_.objective) {
                    const bool now = PayloadOut(record, op.team);
                    if (now != out && now == spawned) Happen(record.at, index, "out");
                    out = now;
                }
            }

            void Objectives(int index) {
                const Op& op = script_.ops[static_cast<std::size_t>(index)];
                if (op.point < 0) return;
                const auto point = static_cast<std::size_t>(op.point);
                bool active = false;
                for (const ObjectiveRecord& record : facts_.objective) {
                    const bool now = point < record.pointCount && point < std::size(record.points) && record.points[point].status == Playback::PointActive;
                    if (now != active) Happen(record.at, index, now ? "active" : "inactive");
                    active = now;
                }
            }

            void Fire(int index, int output, int pawn) {
                const Op& op = script_.ops[static_cast<std::size_t>(index)];
                State& state = states_[static_cast<std::size_t>(index)];
                if (!state.enabled || (op.maxTriggers > 0 && state.triggers >= op.maxTriggers) || now_ - state.lastTrigger < op.retrigger) return;
                ++state.triggers;
                state.lastTrigger = now_;
                for (const int variable : Linked(op, "instigator"))
                    values_[static_cast<std::size_t>(variable)] = {0, 0, pawn, -1};
                Emit(index, output, pawn);
            }

            void Emit(int index, int output, int pawn = -1) {
                const Op& op = script_.ops[static_cast<std::size_t>(index)];
                if (output < 0 || static_cast<std::size_t>(output) >= op.outputs.size()) return;
                const Output& out = op.outputs[static_cast<std::size_t>(output)];
                for (const Link& link : out.links)
                    Push({now_ + out.delay, 0, Pending::What::Input, link.op, link.input, pawn});
            }

            void Emit(int index, std::string_view output) {
                Emit(index, OutputNamed(script_.ops[static_cast<std::size_t>(index)], output));
            }

            // The variables a link names, each named one followed to the one it stands for.
            std::vector<int> Linked(const Op& op, std::string_view name) const {
                std::vector<int> found;
                for (const VariableLink& link : op.variables) {
                    if (link.name != name) continue;
                    for (int variable : link.variables) {
                        for (int hops = 0; variable >= 0 && hops < 8 && script_.variables[static_cast<std::size_t>(variable)].type == Variable::Type::Named; ++hops)
                            variable = script_.variables[static_cast<std::size_t>(variable)].target;
                        if (variable >= 0) found.push_back(variable);
                    }
                }
                return found;
            }

            int IntIn(const Op& op, std::string_view name, int otherwise) const {
                const auto linked = Linked(op, name);
                return linked.empty() ? otherwise : values_[static_cast<std::size_t>(linked.front())].number;
            }

            void SetInts(const Op& op, std::string_view name, int number) {
                for (const int variable : Linked(op, name)) {
                    values_[static_cast<std::size_t>(variable)].number = number;
                    values_[static_cast<std::size_t>(variable)].real = static_cast<float>(number);
                }
            }

            std::string_view InputName(const Op& op, int input) const {
                return input >= 0 && static_cast<std::size_t>(input) < op.inputs.size() ? std::string_view(op.inputs[static_cast<std::size_t>(input)]) : std::string_view();
            }

            void Stand(int wall, bool stands) {
                played_.stands[static_cast<std::size_t>(wall)].emplace_back(now_, stands);
            }

            void Activate(int index, int input, int pawn) {
                const Op& op = script_.ops[static_cast<std::size_t>(index)];
                State& state = states_[static_cast<std::size_t>(index)];
                const std::string_view name = InputName(op, input);
                switch (op.kind) {
                    case Kind::Interp:
                        Interp(index, name);
                        break;
                    case Kind::Delay:
                        Delay(index, name);
                        break;
                    case Kind::ToggleHidden:
                        for (const int variable : Linked(op, "target"))
                            if (const int actor = values_[static_cast<std::size_t>(variable)].actor; actor >= 0) {
                                const bool hidden = name == "hide" ? true : name == "toggle" ? !hidden_[static_cast<std::size_t>(actor)] : false;
                                if (hidden == hidden_[static_cast<std::size_t>(actor)]) continue;
                                hidden_[static_cast<std::size_t>(actor)] = hidden;
                                played_.hidden[static_cast<std::size_t>(actor)].emplace_back(now_, hidden);
                            }
                        Emit(index, 0, pawn);
                        break;
                    case Kind::Toggle:
                        for (const int event : op.events) {
                            bool& enabled = states_[static_cast<std::size_t>(event)].enabled;
                            enabled = name == "turn on" ? true : name == "turn off" ? false : !enabled;
                        }
                        for (const int wall : op.walls)
                            Stand(wall, name == "turn on" ? true : name == "turn off" ? false : !SwitchedOn(played_.stands[static_cast<std::size_t>(wall)], now_, true));
                        Emit(index, 0, pawn);
                        break;
                    case Kind::ChangeCollision:
                        for (const int wall : op.walls)
                            Stand(wall, op.solid);
                        Emit(index, 0, pawn);
                        break;
                    case Kind::Gate:
                        if (name == "open" || name == "close" || name == "toggle") {
                            state.open = name == "open" ? true : name == "close" ? false : !state.open;
                            if (state.open) state.closesIn = op.autoClose;
                        } else if (state.open) {
                            Emit(index, 0, pawn);
                            if (op.autoClose > 0 && --state.closesIn <= 0) state.open = false;
                        }
                        break;
                    case Kind::SetBool: {
                        const auto value = Linked(op, "value");
                        const int number = value.empty() ? op.valueA : values_[static_cast<std::size_t>(value.front())].number != 0;
                        SetInts(op, "target", number);
                        Emit(index, 0, pawn);
                        break;
                    }
                    case Kind::SetInt:
                        SetInts(op, "target", IntIn(op, "value", op.valueA));
                        Emit(index, 0, pawn);
                        break;
                    case Kind::AddInt:
                    case Kind::SubtractInt: {
                        const int a = IntIn(op, "a", op.valueA), b = IntIn(op, "b", op.valueB);
                        const int result = op.kind == Kind::AddInt ? a + b : a - b;
                        SetInts(op, "intresult", result);
                        for (const int variable : Linked(op, "floatresult"))
                            values_[static_cast<std::size_t>(variable)].real = static_cast<float>(result);
                        Emit(index, 0, pawn);
                        break;
                    }
                    case Kind::CompareInt: {
                        const int a = IntIn(op, "a", op.valueA), b = IntIn(op, "b", op.valueB);
                        if (a <= b) Emit(index, "a <= b");
                        if (a > b) Emit(index, "a > b");
                        if (a == b) Emit(index, "a == b");
                        if (a < b) Emit(index, "a < b");
                        if (a >= b) Emit(index, "a >= b");
                        break;
                    }
                    case Kind::CompareBool: {
                        const auto bools = Linked(op, "bool");
                        const bool all = std::all_of(bools.begin(), bools.end(), [this](int variable) { return values_[static_cast<std::size_t>(variable)].number != 0; });
                        Emit(index, all ? "true" : "false");
                        break;
                    }
                    case Kind::TaskForceNumber: {
                        int team = 0;
                        for (const int variable : Linked(op, "actor"))
                            if (const int who = values_[static_cast<std::size_t>(variable)].pawn; who >= 0) team = facts_.pawns[static_cast<std::size_t>(who)].team;
                        SetInts(op, "taskforcenumber", team);
                        Emit(index, 0, pawn);
                        break;
                    }
                    case Kind::Spectating:
                        Emit(index, "false");
                        break;
                    case Kind::ActivateRemoteEvent:
                        for (std::size_t other = 0; other < script_.ops.size(); ++other)
                            if (script_.ops[other].kind == Kind::RemoteEvent && script_.ops[other].name == op.name) Fire(static_cast<int>(other), 0, pawn);
                        Emit(index, 0, pawn);
                        break;
                    case Kind::Other:
                        if (!op.inputs.empty()) Emit(index, 0, pawn);
                        break;
                    default:
                        break;
                }
            }

            float LengthOf(const Op& op) const {
                return op.matinee >= 0 ? script_.matinees[static_cast<std::size_t>(op.matinee)].length : 0;
            }

            // Where a running interp is now, before what changes it.
            void Catch(int index) {
                const Op& op = script_.ops[static_cast<std::size_t>(index)];
                State& state = states_[static_cast<std::size_t>(index)];
                if (!state.running || state.paused) {
                    state.since = now_;
                    return;
                }
                const float length = LengthOf(op);
                float position = state.position + (state.backwards ? -1.0f : 1.0f) * op.playRate * (now_ - state.since);
                if (op.looping && length > 0)
                    position = position - length * std::floor(position / length);
                else
                    position = std::clamp(position, 0.0f, length);
                state.position = position;
                state.since = now_;
            }

            // Notes the interp's new course, and when it ends unless it loops or stands still.
            void Steer(int index) {
                const Op& op = script_.ops[static_cast<std::size_t>(index)];
                State& state = states_[static_cast<std::size_t>(index)];
                const bool moving = state.running && !state.paused;
                const float speed = moving ? (state.backwards ? -op.playRate : op.playRate) : 0;
                auto& runs = played_.runs[static_cast<std::size_t>(index)];
                if (!runs.empty() && runs.back().at == now_) runs.pop_back();
                runs.push_back({now_, state.position, speed});
                ++state.generation;
                if (!moving || op.looping || op.playRate <= 0) return;
                const float left = state.backwards ? state.position : LengthOf(op) - state.position;
                Push({now_ + (std::max)(left, 0.0f) / op.playRate, 0, Pending::What::Finish, index, 0, -1, state.generation});
            }

            void Interp(int index, std::string_view input) {
                const Op& op = script_.ops[static_cast<std::size_t>(index)];
                State& state = states_[static_cast<std::size_t>(index)];
                Catch(index);
                if (input == "play") {
                    if (op.startsThere && !state.running)
                        state.position = op.startAt;
                    else if (state.position >= LengthOf(op) && !state.backwards)
                        state.position = 0;
                    state.backwards = false;
                    state.running = true;
                    state.paused = false;
                } else if (input == "reverse") {
                    state.backwards = true;
                    state.running = true;
                    state.paused = false;
                } else if (input == "stop") {
                    if (!state.started) return;
                    state.running = false;
                    state.paused = false;
                } else if (input == "pause") {
                    if (!state.running) return;
                    state.paused = !state.paused;
                } else if (input == "change dir") {
                    state.backwards = !state.backwards;
                } else if (input == "reset") {
                    state.position = 0;
                    state.running = false;
                } else {
                    return;
                }
                state.started = true;
                Steer(index);
            }

            void Delay(int index, std::string_view input) {
                const Op& op = script_.ops[static_cast<std::size_t>(index)];
                State& state = states_[static_cast<std::size_t>(index)];
                if (input == "start") {
                    const auto duration = Linked(op, "duration");
                    state.left = duration.empty() ? op.duration : values_[static_cast<std::size_t>(duration.front())].real;
                    state.running = true;
                    state.paused = false;
                } else if (input == "stop") {
                    state.running = false;
                } else if (input == "pause" && state.running) {
                    state.paused = !state.paused;
                    if (state.paused) state.left -= now_ - state.since;
                } else {
                    return;
                }
                state.since = now_;
                ++state.generation;
                if (state.running && !state.paused) Push({now_ + (std::max)(state.left, 0.0f), 0, Pending::What::Finish, index, 0, -1, state.generation});
            }

            void Finish(int index) {
                const Op& op = script_.ops[static_cast<std::size_t>(index)];
                State& state = states_[static_cast<std::size_t>(index)];
                state.running = false;
                if (op.kind == Kind::Delay) {
                    Emit(index, "finished");
                    return;
                }
                state.position = state.backwards ? 0 : LengthOf(op);
                Steer(index);
                Emit(index, state.backwards ? "reversed" : "completed");
            }

            const Script& script_;
            const Facts& facts_;
            Played played_;
            std::vector<State> states_;
            std::vector<Value> values_;
            std::vector<bool> hidden_;
            std::priority_queue<Pending, std::vector<Pending>, std::greater<>> queue_;
            std::uint64_t order_ = 0;
            float now_ = 0;
        };

        // ----- posing -----

        using Matrix = std::array<std::array<double, 4>, 3>; // Rows of x, y and z; the fourth column moves.

        // The engine's FRotationTranslationMatrix, turned to take a column: its columns are the turned axes.
        Matrix Placed(const Vector& at, double pitch, double yaw, double roll) {
            const double sp = std::sin(pitch), cp = std::cos(pitch), sy = std::sin(yaw), cy = std::cos(yaw), sr = std::sin(roll), cr = std::cos(roll);
            const std::array<std::array<double, 3>, 3> axes = {{
                {cp * cy, cp * sy, sp},
                {sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp},
                {-(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp},
            }};
            Matrix m{};
            for (std::size_t row = 0; row < 3; ++row) {
                for (std::size_t column = 0; column < 3; ++column)
                    m[row][column] = axes[column][row];
                m[row][3] = at[row];
            }
            return m;
        }

        constexpr double RadiansPerTurnUnit = 3.14159265358979323846 / 32768;
        constexpr double RadiansPerDegree = 3.14159265358979323846 / 180;

        Matrix RestOf(const Actor& actor) {
            return Placed(actor.location, actor.rotation[0] * RadiansPerTurnUnit, actor.rotation[1] * RadiansPerTurnUnit, actor.rotation[2] * RadiansPerTurnUnit);
        }

        Matrix Times(const Matrix& a, const Matrix& b) {
            Matrix m{};
            for (std::size_t row = 0; row < 3; ++row) {
                for (std::size_t column = 0; column < 4; ++column) {
                    double sum = column == 3 ? a[row][3] : 0;
                    for (std::size_t k = 0; k < 3; ++k)
                        sum += a[row][k] * b[k][column];
                    m[row][column] = sum;
                }
            }
            return m;
        }

        // A turn and a move only: the turn's transpose, and the move turned back.
        Matrix Inverse(const Matrix& m) {
            Matrix inverse{};
            for (std::size_t row = 0; row < 3; ++row) {
                for (std::size_t column = 0; column < 3; ++column)
                    inverse[row][column] = m[column][row];
                inverse[row][3] = -(inverse[row][0] * m[0][3] + inverse[row][1] * m[1][3] + inverse[row][2] * m[2][3]);
            }
            return inverse;
        }

        float PositionAt(const Played::Run& run, float clock, float length, bool looping) {
            const float position = run.position + run.speed * (clock - run.at);
            if (looping && length > 0) return position - length * std::floor(position / length);
            return std::clamp(position, 0.0f, length);
        }
    } // namespace

    Vector Curve::At(float time, const Vector& otherwise) const {
        if (keys.empty()) return otherwise;
        if (time <= keys.front().in) return keys.front().out;
        if (time >= keys.back().in) return keys.back().out;
        const auto next = std::upper_bound(keys.begin(), keys.end(), time, [](float value, const Key& key) { return value < key.in; });
        const Key& a = *(next - 1);
        const Key& b = *next;
        const float span = b.in - a.in, s = span > 0 ? (time - a.in) / span : 0;
        Vector out{};
        for (std::size_t axis = 0; axis < 3; ++axis) {
            if (a.mode == Mode::Constant) {
                out[axis] = a.out[axis];
            } else if (a.mode == Mode::Linear) {
                out[axis] = a.out[axis] + (b.out[axis] - a.out[axis]) * s;
            } else {
                const float s2 = s * s, s3 = s2 * s;
                out[axis] = (2 * s3 - 3 * s2 + 1) * a.out[axis] + (s3 - 2 * s2 + s) * a.leave[axis] * span + (-2 * s3 + 3 * s2) * b.out[axis] + (s3 - s2) * b.arrive[axis] * span;
            }
        }
        return out;
    }

    Script Read(const std::string& map) {
        auto levels = OpenLevels(map);
        if (levels.empty()) return {};
        return Reader(levels).Read();
    }

    void Request(const std::string& map) {
        {
            std::scoped_lock lock(mutex);
            if (!scripts.try_emplace(map).second) return;
        }

        GameFiles::RunAside([map] {
            auto read = std::make_shared<const Script>(Read(map));
            std::scoped_lock lock(mutex);
            scripts[map] = std::move(read);
        });
    }

    std::shared_ptr<const Script> Get(const std::string& map) {
        std::scoped_lock lock(mutex);
        const auto found = scripts.find(map);
        return found == scripts.end() ? nullptr : found->second;
    }

    Played Play(const Script& script, const Facts& facts) {
        if (script.Empty()) return {};
        return Player(script, facts).Play();
    }

    bool StandsAt(const Played& played, std::size_t wall, float clock) {
        return SwitchedOn(played.stands[wall], clock, true);
    }

    void PosesAt(const Script& script, const Played& played, float clock, std::vector<Pose>& out) {
        out.clear();
        if (played.hidden.size() != script.actors.size() || played.runs.size() != script.ops.size()) return;
        for (std::size_t index = 0; index < script.actors.size(); ++index) {
            const Actor& actor = script.actors[index];
            Pose pose;
            pose.actor = static_cast<int>(index);
            pose.hidden = SwitchedOn(played.hidden[index], clock, actor.hidden);

            // The interp that last set it going has it, where that interp's latest course takes it.
            const Played::Run* holding = nullptr;
            float since = -std::numeric_limits<float>::infinity();
            std::pair<int, int> by{-1, -1};
            for (const auto& [op, group] : actor.moves) {
                const auto& runs = played.runs[static_cast<std::size_t>(op)];
                const auto after = std::upper_bound(runs.begin(), runs.end(), clock, [](float at, const Played::Run& run) { return at < run.at; });
                if (after == runs.begin()) continue;
                auto moved = after;
                while (moved != runs.begin() && (moved - 1)->speed == 0)
                    --moved;
                const float started = moved == runs.begin() ? runs.front().at : (moved - 1)->at;
                if (started < since) continue;
                since = started;
                holding = &*(after - 1);
                by = {op, group};
            }

            Matrix moved{{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
            if (holding) {
                const Op& op = script.ops[static_cast<std::size_t>(by.first)];
                const Matinee& matinee = script.matinees[static_cast<std::size_t>(op.matinee)];
                const Move& move = matinee.groups[static_cast<std::size_t>(by.second)].second;
                const float position = PositionAt(*holding, clock, matinee.length, op.looping);
                const Matrix rest = RestOf(actor);
                const Vector restTurn{static_cast<float>(actor.rotation[2] * 360.0 / 65536), static_cast<float>(actor.rotation[0] * 360.0 / 65536), static_cast<float>(actor.rotation[1] * 360.0 / 65536)};
                const Vector at = move.position.At(position, move.relative ? Vector{} : actor.location);
                const Vector turn = move.rotation.At(position, move.relative ? Vector{} : restTurn);
                const Matrix key = Placed(at, turn[1] * RadiansPerDegree, turn[2] * RadiansPerDegree, turn[0] * RadiansPerDegree);
                moved = move.relative ? Times(Times(rest, key), Inverse(rest)) : Times(key, Inverse(rest));
            }
            for (std::size_t row = 0; row < 3; ++row)
                for (std::size_t column = 0; column < 4; ++column)
                    pose.moved[row * 4 + column] = static_cast<float>(moved[row][column]);
            out.push_back(pose);
        }
    }
} // namespace MatchLedger::MapScript
