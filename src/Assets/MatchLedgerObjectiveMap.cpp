#include "Assets/MatchLedgerObjectiveMap.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include "Assets/MatchLedgerGameFiles.h"
#include "Assets/MatchLedgerMaterialUtil.h"
#include "Assets/MatchLedgerPackageObjects.h"
#include "Product/MatchLedgerRuntime.h"
#include "Support/MatchLedgerFileUtil.h"
#include "Support/MatchLedgerText.h"
#include "Support/MatchLedgerUpkQuery.h"

namespace fs = std::filesystem;

namespace MatchLedger::ObjectiveMap {
    namespace {
        using PackageObjects::Property;
        // Between two entries of a spline's reparam table, of which the engine keeps ten a curve.
        constexpr int StepsPerEntry = 4;
        // Far past the longest chain in any map, against a chain that loops.
        constexpr std::size_t MostSplineActors = 256;
        constexpr double DegreesPerRadian = 57.29577951308232;

        using Vector = std::array<float, 3>;

        template<class T>
        bool ValueOf(const Property& property, T& out) {
            if (const auto value = MaterialUtil::PropertyValue<T>(property); value && property.value.size() == sizeof(T)) {
                out = *value;
                return true;
            }
            return false;
        }

        struct CurvePoint {
            float in = 0;
            Vector out{};
            Vector arrive{};
            Vector leave{};
        };

        using Json = nlohmann::json;

        Json FullRow(const GameFiles::Call& call, const char* table, const char* key, int value) {
            try {
                const Json row = UpkQuery::RowOf(call, table, key, value);
                return row.is_object() ? row : Json();
            } catch (...) {
                return {};
            }
        }

        int SpawnedBot(const GameFiles::Call& call, int table) {
            if (table <= 0) return 0;
            try {
                UpkQuery::OpenTables(call);
            } catch (...) {
            }
            const auto hits = call("mcts.find", {{"table", "DATA_SET_BOT_SPAWN_TABLES"}, {"key", "BOT_SPAWN_TABLE_ID"}, {"value", table}});
            if (!hits.error.empty() || !hits.result.is_array()) return 0;
            for (const auto& hit : hits.result) {
                const auto row = call("mcts.rowFull", {{"path", Json::array({Json::array({"DATA_SET_BOT_SPAWN_TABLES", hit})})}});
                if (!row.error.empty() || !row.result.is_object()) continue;
                const int bot = UpkQuery::IntOf(row.result, "ENEMY_BOT_ID");
                if (bot > 0) return bot;
            }
            return 0;
        }

        bool IsPayload(const GameFiles::Call& call, int bot) {
            const Json row = FullRow(call, "DATA_SET_BOTS", "BOT_ID", bot);
            const int pawnClass = row.is_object() ? UpkQuery::IntOf(row, "PAWN_CLASS_RES_ID", -1) : -1;
            if (pawnClass < 0) return false;
            const Json resource = FullRow(call, "DATA_SET_RESOURCES", "RES_ID", pawnClass);
            if (!resource.is_object()) return false;
            return Text::Lower(UpkQuery::TextOf(resource, "NAME")).find("payload") != std::string::npos;
        }

        // The game's texts of one section by their keys in small letters. None where its files are not at hand.
        std::map<std::string, std::string> TextsOf(std::string_view section) {
            std::map<std::string, std::string> texts;
            std::vector<std::uint8_t> file;
            if (!FileUtil::ReadWholeFile(Runtime::CookedFolder().parent_path() / L"Localization" / L"INT" / L"TgClient.int", file)) return texts;
            const auto trimmed = [](std::wstring_view text) {
                constexpr std::wstring_view Blank = L" \t\r\"\xFEFF";
                const std::size_t first = text.find_first_not_of(Blank);
                return first == std::wstring_view::npos ? std::string() : Text::Utf8FromWide(text.substr(first, text.find_last_not_of(Blank) + 1 - first));
            };

            bool within = false;
            std::wstring line;
            for (std::size_t at = 0; at + 1 < file.size(); at += 2) {
                const auto letter = static_cast<wchar_t>(file[at] | file[at + 1] << 8);
                if (letter != L'\n') {
                    line += letter;
                    continue;
                }
                if (const std::size_t equals = line.find(L'='); within && equals != std::wstring::npos) {
                    const std::wstring_view whole = line;
                    texts.emplace(Text::Lower(trimmed(whole.substr(0, equals))), trimmed(whole.substr(equals + 1)));
                } else if (const std::string head = trimmed(line); head.starts_with('[')) {
                    within = Text::SameName(head, section);
                }
                line.clear();
            }
            return texts;
        }

        class Reader {
        public:
            Reader(GamePackage::Package& package, const GameFiles::Call& call) : package_(package), call_(call) {}

            std::vector<CapturePoint> Points() {
                std::vector<CapturePoint> points;
                for (std::size_t index = 0; index < package_.exports.size(); ++index)
                    if (package_.ClassName(package_.exports[index]) == "tgchaoscapturepoint") points.push_back(PointAt(index));
                return points;
            }

            std::optional<Stage> PlayOfTheGameStage() {
                for (std::size_t index = 0; index < package_.exports.size(); ++index) {
                    if (package_.ClassName(package_.exports[index]) != "tgplayofthegamecamera") continue;
                    int target = -1;
                    Actor(static_cast<int>(index), [&](const Property& property) {
                        if (property.name == "m_viewtarget") target = ExportOf(property);
                    });
                    Stage stage;
                    std::array<std::int32_t, 3> rotation{}; // Pitch, yaw and roll, 65536 to a turn.
                    bool placed = false;
                    Actor(target, [&](const Property& property) {
                        if (property.name == "location") placed = ValueOf(property, stage.at);
                        if (property.name == "rotation") ValueOf(property, rotation);
                    });
                    if (!placed) continue;
                    stage.yaw = static_cast<float>(std::fmod(rotation[1] * 360.0 / 65536, 360.0));
                    return stage;
                }
                return std::nullopt;
            }

            std::vector<Area> Areas() {
                std::vector<Area> areas;
                std::map<std::string, std::string> names;
                for (std::size_t index = 0; index < package_.exports.size(); ++index) {
                    if (package_.ClassName(package_.exports[index]) != "tgmapcalloutvolume") continue;
                    if (names.empty()) names = TextsOf("[MapCallout]");
                    if (names.empty()) break;
                    Vector at{}, pivot{};
                    int brush = -1;
                    Area area;
                    Actor(static_cast<int>(index), [&](const Property& property) {
                        if (property.name == "location") ValueOf(property, at);
                        if (property.name == "prepivot") ValueOf(property, pivot);
                        if (property.name == "brushcomponent") brush = ExportOf(property);
                        if (property.name != "m_smsg") return;
                        GamePackage::Reader text(property.value);
                        if (const auto name = names.find(Text::LastName(text.ReadString())); name != names.end()) area.name = name->second;
                    });
                    if (area.name.empty()) continue;
                    for (int axis = 0; axis < 3; ++axis)
                        at[axis] -= pivot[axis];
                    Component(brush, [&](const Property& property) {
                        if (property.name != "brushagggeom") return;
                        GamePackage::Reader members(property.value);
                        PackageObjects::ReadProperties(package_, members, [&](const Property& list) {
                            if (list.name != "convexelems") return;
                            Area::Hull hull;
                            PackageObjects::ReadList(
                                package_, list, [&](const Property& member) { TakeHullPart(member, at, hull); },
                                [&] {
                                    if (!hull.sides.empty()) area.hulls.push_back(std::move(hull));
                                    hull = {};
                                });
                        });
                    });
                    areas.push_back(std::move(area));
                }
                return areas;
            }

        private:
            static void TakeHullPart(const Property& part, const Vector& at, Area::Hull& hull) {
                GamePackage::Reader reader(part.value);
                if (part.name == "elembox") {
                    for (Vector* corner : {&hull.low, &hull.high})
                        for (int axis = 0; axis < 3; ++axis)
                            (*corner)[axis] = reader.Read<float>() + at[axis];
                } else if (part.name == "faceplanedata") {
                    const std::size_t count = reader.ReadSize();
                    for (std::size_t each = 0; each < count && !reader.Failed(); ++each) {
                        const float reach = reader.Read<float>(), x = reader.Read<float>(), y = reader.Read<float>(), z = reader.Read<float>();
                        hull.sides.push_back({x, y, z, reach + x * at[0] + y * at[1] + z * at[2]});
                    }
                }
            }

            // Export index of an object reference, or -1 for none or one in another package.
            int ExportOf(const Property& property) const {
                std::int32_t reference = 0;
                ValueOf(property, reference);
                return reference > 0 && static_cast<std::size_t>(reference) <= package_.exports.size() ? reference - 1 : -1;
            }

            // Export indexes of an array of references, leaving out empty ones and those in another package.
            std::vector<int> ExportsOf(const Property& property) const {
                std::vector<int> found;
                std::int32_t count = 0;
                if (property.value.size() < sizeof(count)) return found;
                std::memcpy(&count, property.value.data(), sizeof(count));
                for (std::int32_t each = 0; each < count && sizeof(count) + (static_cast<std::size_t>(each) + 1) * sizeof(std::int32_t) <= property.value.size(); ++each) {
                    std::int32_t reference = 0;
                    std::memcpy(&reference, property.value.data() + sizeof(count) + static_cast<std::size_t>(each) * sizeof(reference), sizeof(reference));
                    if (reference > 0 && static_cast<std::size_t>(reference) <= package_.exports.size()) found.push_back(reference - 1);
                }
                return found;
            }

            template<class Visit>
            bool Actor(int index, Visit&& visit) {
                if (index < 0) return false;
                const auto data = package_.ExportData(static_cast<std::size_t>(index));
                return data && PackageObjects::ReadActorProperties(package_, package_.exports[static_cast<std::size_t>(index)], *data, visit);
            }

            template<class Visit>
            bool Component(int index, Visit&& visit) {
                if (index < 0) return false;
                const auto data = package_.ExportData(static_cast<std::size_t>(index));
                return data && PackageObjects::ReadComponentProperties(package_, package_.exports[static_cast<std::size_t>(index)], *data, visit);
            }

            CapturePoint PointAt(std::size_t index) {
                CapturePoint point;
                std::array<int, 2> starts{-1, -1};
                std::array<std::vector<int>, 2> factories;
                Actor(static_cast<int>(index), [&](const Property& property) {
                    if (property.name == "location") ValueOf(property, point.at);
                    if (property.name == "m_taskforce1pathstart") starts[0] = ExportOf(property);
                    if (property.name == "m_taskforce2pathstart") starts[1] = ExportOf(property);
                    if (property.name == "m_taskforce1factories") factories[0] = ExportsOf(property);
                    if (property.name == "m_taskforce2factories") factories[1] = ExportsOf(property);
                });
                for (std::size_t team = 0; team < starts.size(); ++team) {
                    point.routes[team] = RouteFrom(starts[team]);
                    // Older maps keep a factory for the old siege engine ahead of the payload's.
                    for (const int factory : factories[team]) {
                        std::int32_t table = 0;
                        Actor(factory, [&](const Property& property) {
                            if (property.name == "nspawntableid") ValueOf(property, table);
                        });
                        const int bot = SpawnedBot(call_, table);
                        if (!bot) continue;
                        if (!point.payloadBots[team]) point.payloadBots[team] = bot;
                        if (IsPayload(call_, bot)) {
                            point.payloadBots[team] = bot;
                            break;
                        }
                    }
                }
                return point;
            }

            // Each spline actor's first connection holds the curve to the next.
            Route RouteFrom(int actor) {
                Route route;
                std::set<int> seen;
                while (actor >= 0 && seen.insert(actor).second && seen.size() <= MostSplineActors) {
                    int component = -1, next = -1;
                    Actor(actor, [&](const Property& property) {
                        if (property.name != "connections") return;
                        bool first = true;
                        PackageObjects::ReadList(
                            package_, property,
                            [&](const Property& member) {
                                if (!first) return;
                                if (member.name == "splinecomponent") component = ExportOf(member);
                                if (member.name == "connectto") next = ExportOf(member);
                            },
                            [&] { first = false; });
                    });
                    Walk(component, route);
                    actor = next;
                }
                if (route.points.size() < 2) route = {};
                return route;
            }

            // The engine goes a distance along a spline by its reparam table, from distance to curve parameter in straight
            // steps, and then to the curve at that parameter, and the payload's progress is that distance's share of the chain.
            void Walk(int component, Route& route) {
                std::vector<CurvePoint> curve;
                std::vector<std::pair<float, float>> table; // Distance, parameter.
                Component(component, [&](const Property& property) {
                    if (property.name != "splineinfo" && property.name != "splinereparamtable") return;
                    const bool info = property.name == "splineinfo";
                    GamePackage::Reader members(property.value);
                    PackageObjects::ReadProperties(package_, members, [&](const Property& list) {
                        if (list.name != "points") return;
                        CurvePoint point;
                        PackageObjects::ReadList(
                            package_, list,
                            [&](const Property& member) {
                                if (member.name == "inval") ValueOf(member, point.in);
                                if (member.name == "outval") info ? ValueOf(member, point.out) : ValueOf(member, point.out[0]);
                                if (member.name == "arrivetangent" && info) ValueOf(member, point.arrive);
                                if (member.name == "leavetangent" && info) ValueOf(member, point.leave);
                            },
                            [&] {
                                if (info)
                                    curve.push_back(point);
                                else
                                    table.emplace_back(point.in, point.out[0]);
                                point = {};
                            });
                    });
                });
                if (curve.size() < 2 || table.size() < 2) return;
                const auto at = [&curve](float parameter) {
                    const auto next = std::upper_bound(curve.begin(), curve.end(), parameter, [](float value, const CurvePoint& point) { return value < point.in; });
                    const std::size_t i = std::clamp<std::size_t>(static_cast<std::size_t>(next - curve.begin()), 1, curve.size() - 1) - 1;
                    const auto& a = curve[i];
                    const auto& b = curve[i + 1];
                    const float span = b.in - a.in, s = span > 0 ? std::clamp((parameter - a.in) / span, 0.0f, 1.0f) : 0, s2 = s * s, s3 = s2 * s;
                    const float h00 = 2 * s3 - 3 * s2 + 1, h10 = s3 - 2 * s2 + s, h01 = -2 * s3 + 3 * s2, h11 = s3 - s2;
                    Vector p{};
                    for (int axis = 0; axis < 3; ++axis)
                        p[axis] = h00 * a.out[axis] + h10 * a.leave[axis] * span + h01 * b.out[axis] + h11 * b.arrive[axis] * span;
                    return p;
                };
                const float before = route.along.empty() ? 0 : route.along.back();
                // Each curve starts where the one before ended.
                const bool skipFirst = !route.points.empty();
                for (std::size_t j = 0; j + 1 < table.size(); ++j) {
                    const auto [fromDistance, fromParameter] = table[j];
                    const auto [toDistance, toParameter] = table[j + 1];
                    for (int step = 0; step < StepsPerEntry; ++step) {
                        if (skipFirst && j == 0 && step == 0) continue;
                        const float mix = static_cast<float>(step) / StepsPerEntry;
                        route.points.push_back(at(fromParameter + (toParameter - fromParameter) * mix));
                        route.along.push_back(before + fromDistance + (toDistance - fromDistance) * mix);
                    }
                }
                route.points.push_back(at(table.back().second));
                route.along.push_back(before + table.back().first);
            }
            GamePackage::Package& package_;
            const GameFiles::Call& call_;
        };

        std::mutex mutex;
        std::map<std::string, std::shared_ptr<const Map>> maps; // Null while being read.
    } // namespace

    Route::Place Route::At(float distance) const {
        distance = std::clamp(distance, 0.0f, Length());
        const auto next = std::upper_bound(along.begin(), along.end(), distance);
        const std::size_t i = std::clamp<std::size_t>(static_cast<std::size_t>(next - along.begin()), 1, points.size() - 1) - 1;
        const auto& a = points[i];
        const auto& b = points[i + 1];
        const float step = along[i + 1] - along[i], mix = step > 0 ? (distance - along[i]) / step : 0;
        Place place;
        for (int axis = 0; axis < 3; ++axis)
            place.at[axis] = a[axis] + (b[axis] - a[axis]) * mix;
        const double dx = b[0] - a[0], dy = b[1] - a[1], dz = b[2] - a[2];
        place.yaw = static_cast<float>(std::atan2(dy, dx) * DegreesPerRadian);
        place.pitch = static_cast<float>(std::atan2(dz, std::hypot(dx, dy)) * DegreesPerRadian);
        return place;
    }

    bool Area::Touches(const std::array<float, 3>& middle, const std::array<float, 3>& half) const {
        return std::any_of(hulls.begin(), hulls.end(), [&](const Hull& hull) {
            for (int axis = 0; axis < 3; ++axis)
                if (middle[axis] - half[axis] > hull.high[axis] || middle[axis] + half[axis] < hull.low[axis]) return false;
            return std::all_of(hull.sides.begin(), hull.sides.end(), [&](const std::array<float, 4>& side) {
                float nearest = -side[3];
                for (int axis = 0; axis < 3; ++axis)
                    nearest += side[axis] * middle[axis] - std::abs(side[axis]) * half[axis];
                return nearest <= 0;
            });
        });
    }

    Map Read(const std::string& map) {
        Map read;
        if (map.empty() || map.find_first_of("\\/:") != std::string::npos) return read;
        GamePackage::Package package;
        if (!package.Open(Runtime::CookedFolder() / (fs::path(map).wstring() + L".upk"))) return read;
        const GameFiles::Call call = GameFiles::CallFromAside();
        Reader reader(package, call);
        read.points = reader.Points();
        read.playOfTheGame = reader.PlayOfTheGameStage();
        read.areas = reader.Areas();
        return read;
    }

    void Request(const std::string& map) {
        {
            std::scoped_lock lock(mutex);
            if (!maps.try_emplace(map).second) return;
        }

        GameFiles::RunAside([map] {
            auto read = std::make_shared<const Map>(Read(map));
            std::scoped_lock lock(mutex);
            maps[map] = std::move(read);
        });
    }

    std::shared_ptr<const Map> Get(const std::string& map) {
        std::scoped_lock lock(mutex);
        const auto found = maps.find(map);
        return found == maps.end() ? nullptr : found->second;
    }
} // namespace MatchLedger::ObjectiveMap
