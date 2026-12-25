#include "Storage/MatchLedgerStorage.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <array>
#include <cfloat>
#include <charconv>
#include <climits>
#include <cmath>
#include <ctime>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "Model/MatchLedgerCombat.h"
#include "Model/MatchLedgerDeviceLinks.h"
#include "Storage/MatchLedgerStreamFile.h"
#include "Support/MatchLedgerFileUtil.h"
#include "ext/json.hpp"

namespace MatchLedger::Storage {
    namespace {
        namespace fs = std::filesystem;
        using Json = nlohmann::json;

        // Format 3 moved aim from your shots alone onto every player pair.
        // Format 4 stopped counting what a respawn flashes on ability devices as uses.
        constexpr int Format = 4;

        // Raised when heals resolve to their sources differently: saves from an earlier round recount from their
        // recording.
        constexpr int HealingBySourceRound = 2;

        // Keeps a stray huge file from being read at all. Older files hold their recording as text and
        // reach about 11.5 MB. Builds from before the whole match was recorded stop at 4 MiB.
        constexpr std::uintmax_t MaximumFileSize = 16 * 1024 * 1024;

        // Reading a summary stops at this key. Older files hold their recording as text behind it, and
        // files without it are read to their end. A quote in a name is always escaped, so this and
        // the two keys below can only match the real ones, and their text holds no quotes.
        constexpr std::string_view WholeMatchKey = "\"wholeMatch\": true";
        constexpr std::string_view TracksKey = "\"tracks\": \"";
        constexpr std::string_view ShotsKey = "\"shots\": \"";

        // Far past what a match holds: a few dozen shots a second, a couple of hundred kills. Each flash is weighed
        // against the shots around it and each kill against the kills around it, so a file with more could take hours.
        constexpr std::size_t MostShotsInRead = 256;
        constexpr std::size_t MostKills = 1024;
        // As many as a match is recorded with. A save can be a stranger's, and pages walk these lists every frame.
        constexpr std::size_t MostPoints = 64;
        constexpr std::size_t MostTimelinePoints = 2000;
        constexpr std::size_t MostUltimates = 512;
        constexpr std::size_t MostLives = 256;
        constexpr std::size_t MostWalkedCells = 8192;
        constexpr double MostSeconds = 6 * 3600;

        // --- JSON value helpers -----------------------------------------------------

        double Amount(const Json& object, const char* key) {
            const auto it = object.find(key);
            if (it == object.end() || !it->is_number()) return 0;
            const double value = it->get<double>();
            return std::isfinite(value) && value > 0 ? value : 0;
        }

        std::uint64_t Count(const Json& object, const char* key) {
            const auto it = object.find(key);
            if (it == object.end() || !it->is_number()) return 0;
            if (it->is_number_unsigned()) return it->get<std::uint64_t>();
            if (it->is_number_integer()) return static_cast<std::uint64_t>((std::max)(std::int64_t{0}, it->get<std::int64_t>()));
            const double value = it->get<double>();
            return std::isfinite(value) && value > 0 && value < static_cast<double>((std::numeric_limits<std::uint64_t>::max)()) ? static_cast<std::uint64_t>(value) : 0;
        }

        int Integer(const Json& object, const char* key, int fallback = 0) {
            const auto it = object.find(key);
            return it != object.end() && it->is_number_integer() ? static_cast<int>(std::clamp<std::int64_t>(it->get<std::int64_t>(), INT_MIN, INT_MAX)) : fallback;
        }

        std::string Text(const Json& object, const char* key) {
            const auto it = object.find(key);
            if (it == object.end() || !it->is_string()) return {};
            auto text = it->get<std::string>();
            if (text.size() > 256) text.resize(256);
            return text;
        }

        bool Flag(const Json& object, const char* key) {
            const auto it = object.find(key);
            return it != object.end() && it->is_boolean() && it->get<bool>();
        }

        bool Tuple(const Json& item, std::size_t size) {
            if (!item.is_array() || item.size() != size) return false;
            return std::all_of(item.begin(), item.end(), [](const Json& value) { return value.is_number(); });
        }

        double AmountAt(const Json& tuple, std::size_t index) {
            const double value = tuple[index].get<double>();
            return std::isfinite(value) && value > 0 ? value : 0;
        }

        int IntegerAt(const Json& tuple, std::size_t index) {
            return tuple[index].is_number_integer() ? static_cast<int>(std::clamp<std::int64_t>(tuple[index].get<std::int64_t>(), INT_MIN, INT_MAX)) : 0;
        }

        void ReadSlotAmounts(const Json& item, const char* key, std::array<double, EquipSlots>& amounts) {
            const auto found = item.find(key);
            if (found == item.end() || !found->is_array()) return;
            for (const auto& entry : *found) {
                if (!Tuple(entry, 2)) continue;
                const int slot = IntegerAt(entry, 0);
                if (slot > 0 && slot < EquipSlots) amounts[static_cast<std::size_t>(slot)] += AmountAt(entry, 1);
            }
        }

        double NumberAt(const Json& tuple, std::size_t index) {
            const double value = tuple[index].get<double>();
            return std::isfinite(value) ? value : 0;
        }

        AimCounts ReadAim(const Json& item) {
            AimCounts aim;
            aim.shots = Count(item, "shots");
            aim.hits = (std::min)(Count(item, "hits"), aim.shots);
            aim.headshots = (std::min)(Count(item, "headshots"), aim.hits);
            return aim;
        }

        std::vector<WalkedCell> ParseWalked(const std::string& text) {
            std::vector<WalkedCell> cells;
            const char* at = text.data();
            const char* const end = at + text.size();

            while (at < end && cells.size() < MostWalkedCells) {
                WalkedCell cell{};
                const auto x = std::from_chars(at, end, cell.x);
                if (x.ec != std::errc{} || x.ptr == end || *x.ptr != ',') break;
                const auto y = std::from_chars(x.ptr + 1, end, cell.y);
                if (y.ec != std::errc{} || y.ptr == end || *y.ptr != ';') break;
                cells.push_back(cell);
                at = y.ptr + 1;
            }
            return cells;
        }

        // A save nests seven deep. The parser builds every level it is given, and a file of nothing but brackets takes
        // minutes and gigabytes.
        bool ShallowEnough(std::string_view text) {
            constexpr int MostDepth = 32;
            int depth = 0;
            bool quoted = false;
            for (std::size_t at = 0; at < text.size(); ++at) {
                const char c = text[at];
                if (quoted) {
                    if (c == '\\')
                        ++at;
                    else if (c == '"')
                        quoted = false;
                } else if (c == '"') {
                    quoted = true;
                } else if (c == '[' || c == '{') {
                    if (++depth > MostDepth) return false;
                } else if (c == ']' || c == '}') {
                    --depth;
                }
            }
            return true;
        }

        // Takes a list's text out of the file's and leaves it empty there, which spares the parser megabytes.
        std::string TakeList(std::string& text, std::string_view key) {
            const auto at = text.find(key);
            if (at == std::string::npos) return {};
            const auto from = at + key.size();
            const auto to = text.find('"', from);
            if (to == std::string::npos) return {};
            auto list = text.substr(from, to - from);
            text.erase(from, to - from);
            return list;
        }

        // A saved file is the user's to edit, and a name from it must not reach outside the folder.
        std::string StreamsFileOf(const Json& root) {
            auto name = Text(root, "streams");
            return name.find_first_of("/\\:") == std::string::npos && fs::path(name).extension() == L".wls" ? name : std::string{};
        }

        // --- Legacy format & recording migrations -----------------------------------

        // "centiseconds,player,x,y,z,yaw,pitch,flags;" in whole engine units and
        // degrees. Older saves end each point after y.
        std::vector<TrackPoint> ParseTracks(const std::string& text) {
            std::vector<TrackPoint> points;
            points.reserve(static_cast<std::size_t>(std::count(text.begin(), text.end(), ';')));
            const char* at = text.data();
            const char* const end = at + text.size();

            while (at < end) {
                std::array<int, 8> fields{};
                std::size_t count = 0;
                bool closed = false;
                while (!closed && count < fields.size()) {
                    const auto read = std::from_chars(at, end, fields[count]);
                    if (read.ec != std::errc{} || read.ptr == end || (*read.ptr != ',' && *read.ptr != ';')) return points;
                    closed = *read.ptr == ';';
                    at = read.ptr + 1;
                    ++count;
                }
                if (!closed || (count != 4 && count != fields.size())) return points;
                points.push_back({static_cast<float>(fields[0]) / 100.0f, fields[1], static_cast<float>(fields[2]), static_cast<float>(fields[3]), static_cast<float>(fields[4]), static_cast<std::int16_t>(fields[5]), static_cast<std::int16_t>(fields[6]), static_cast<std::uint32_t>(fields[7])});
            }
            return points;
        }

        // "centiseconds,player,x,y,z,device,mode;" in whole engine units.
        std::vector<ShotEvent> ParseShots(const std::string& text) {
            std::vector<ShotEvent> shots;
            shots.reserve(static_cast<std::size_t>(std::count(text.begin(), text.end(), ';')));
            const char* at = text.data();
            const char* const end = at + text.size();

            while (at < end) {
                std::array<int, 7> fields{};
                for (std::size_t i = 0; i < fields.size(); ++i) {
                    const auto read = std::from_chars(at, end, fields[i]);
                    if (read.ec != std::errc{} || read.ptr == end || *read.ptr != (i + 1 < fields.size() ? ',' : ';')) return shots;
                    at = read.ptr + 1;
                }
                shots.push_back({static_cast<float>(fields[0]) / 100.0f, fields[1], static_cast<float>(fields[2]), static_cast<float>(fields[3]), static_cast<float>(fields[4]), fields[5], fields[6]});
            }
            return shots;
        }

        // Older recordings hold both of the server's flashes of a twice-flashed shot (ShotFlag). With no reads in the file,
        // two events closer than half their refire stand for one read. A read spreads its shots on their own, so the
        // pair's shots are the slot's two of that read.
        void MarkRepeatedShots(Streams& streams) {
            const auto flash = streams.Flash().View();
            const auto players = streams.PlayerIds().size();
            // Per player and equip slot: its newest event, and whether the slot's Start came right before that.
            std::vector<std::array<const FlashRecord*, 256>> before(players);
            std::vector<std::array<bool, 256>> opens(players);

            for (const auto& event : flash) {
                if (event.player >= players) continue;

                const FlashRecord* earlier = std::exchange(before[event.player][event.slot], &event);
                const bool earlierOpens = std::exchange(opens[event.player][event.slot], earlier && earlier->code == static_cast<std::uint8_t>(EventCode::Start));
                if (!earlier || event.code != static_cast<std::uint8_t>(EventCode::Fire) || earlier->packed != event.packed || earlier->value != event.value) continue;
                if (!(event.at - earlier->at < earlier->value / 2) || (!earlierOpens && !(earlier->value > LongestFlashRead))) continue;

                const auto shots = streams.Of(event.player).shots.Records();
                if (shots.empty() || (shots.front().flags & ShotRepeatsLeftOut)) continue;

                const auto ofSlot = [&event](const ShotRecord& shot) { return shot.slot == event.slot || (shot.slot == 0 && event.slot == 1); };
                const auto nearby = Window(std::span<const ShotRecord>(shots), earlier->at - LongestFlashRead, event.at + LongestFlashRead);
                const auto window = nearby.first((std::min)(nearby.size(), MostShotsInRead));
                ShotRecord* repeat = nullptr;
                float nearest = FLT_MAX;
                const ShotRecord* previous = nullptr;

                for (const auto& shot : window) {
                    if (!ofSlot(shot)) continue;
                    if (previous && !(shot.flags & ShotRepeat) && shot.device == previous->device && shot.mode == previous->mode && shot.at - previous->at < earlier->value / 2) {
                        const float off = std::abs(previous->at - earlier->at) + std::abs(shot.at - event.at);
                        if (off < nearest) {
                            nearest = off;
                            repeat = &shots[static_cast<std::size_t>(&shot - shots.data())];
                        }
                    }
                    previous = &shot;
                }
                if (repeat) repeat->flags |= ShotRepeat;
            }
        }

        // Recorders before 2026-11-14 kept a twice-flashed shot whose second flash came a read after the first, and the file can't
        // tell those flashes from a burst's: Maeve throws two daggers a click, Azaan one hammer. Per player and fire mode refiring
        // no faster than SlowestRefire, a throw is that mode's shots closer than half its refire, and most of its throws hold as
        // many as it really makes: any more in a throw are repeats.
        void MarkLateRepeats(Streams& streams) {
            constexpr float SlowestRefire = 0.5f;
            constexpr auto Fire = static_cast<std::uint8_t>(EventCode::Fire);
            const auto players = streams.PlayerIds().size();

            // The newest refire each player's slot and mode flashed with a shot.
            std::map<std::tuple<std::uint8_t, std::uint8_t, std::uint8_t>, float> refires;
            for (const auto& event : streams.Flash().View()) {
                if (event.player < players && event.code == Fire && event.value > 0) refires[{event.player, event.slot, event.mode}] = event.value;
            }

            for (std::size_t player = 0; player < players; ++player) {
                const auto shots = streams.Of(static_cast<std::uint8_t>(player)).shots.Records();
                if (shots.empty() || (shots.front().flags & ShotRepeatsLeftOut) == 0) continue;

                std::map<std::pair<std::int32_t, std::uint8_t>, std::vector<std::vector<std::size_t>>> throws;
                for (std::size_t index = 0; index < shots.size(); ++index) {
                    const ShotRecord& shot = shots[index];
                    const auto refire = refires.find({static_cast<std::uint8_t>(player), shot.slot ? shot.slot : std::uint8_t{1}, shot.mode});
                    if ((shot.flags & ShotRepeat) || refire == refires.end() || refire->second < SlowestRefire) continue;

                    auto& ofMode = throws[{shot.device, shot.mode}];
                    if (!ofMode.empty() && shot.at - shots[ofMode.back().back()].at < refire->second / 2)
                        ofMode.back().push_back(index);
                    else
                        ofMode.push_back({index});
                }

                for (const auto& [mode, list] : throws) {
                    std::map<std::size_t, std::size_t> sizes;
                    for (const auto& one : list)
                        ++sizes[one.size()];

                    const auto usual = std::max_element(sizes.begin(), sizes.end(), [](const auto& a, const auto& b) { return a.second < b.second; })->first;
                    for (const auto& one : list) {
                        for (std::size_t extra = usual; extra < one.size(); ++extra)
                            shots[one[extra]].flags |= ShotRepeat;
                    }
                }
            }
        }

        // Recorders from 2026-11-24 to 2026-11-27 kept only the low byte of each track point's flags, so no point holds a
        // posture, physics or ability bit. The ability bits come back from the ability streams, and the postures as TgPawn
        // pushes them: from the state stream a normal stun, stasis or fear over the mount, and over those, the posture a
        // device holds while it is active (Fernando's raised shield).
        void RestoreAnimationState(Streams& streams) {
            constexpr std::uint8_t StunNormal = 6;
            constexpr std::uint8_t StunStasis = 4;
            constexpr std::uint8_t StunFeared = 9;
            constexpr std::uint8_t Mounted = 2;
            constexpr std::array<std::pair<unsigned, std::uint32_t>, 4> ActiveBits = {{{2, TrackActiveUltimate}, {3, TrackActiveQ}, {4, TrackActiveF}, {16, TrackActiveAlt}}};
            // Set natively, so measured on recordings that kept them: devices whose active points were 98% or more in one.
            // Fernando's shield, Androxus's and Makoa's ultimates, Evie's F, Zhin's Q; Makoa's and Ruckus's Q.
            constexpr std::array<std::pair<std::int32_t, std::uint32_t>, 7> DevicePostures = {{{11059, TrackPostureGenericFire1}, {13254, TrackPostureGenericFire1}, {14602, TrackPostureGenericFire1}, {12822, TrackPostureGenericFire1}, {18235, TrackPostureGenericFire1}, {14844, TrackPostureGenericFire2}, {11434, TrackPostureGenericFire2}}};
            const auto players = streams.PlayerIds().size();
            for (std::size_t player = 0; player < players; ++player) {
                for (const auto& point : streams.Of(static_cast<int>(player)).tracks.View())
                    if (point.flags > 0xff) return;
            }

            const auto postureOf = [](const PlayerStateRecord& state) -> std::uint32_t {
                switch (state.stun) {
                    case StunNormal:
                        return TrackPostureStunned;
                    case StunStasis:
                        return TrackPostureStasis;
                    case StunFeared:
                        return TrackPostureScared;
                    default:
                        return state.mount == Mounted ? TrackPostureMounted : 0;
                }
            };
            for (std::size_t player = 0; player < players; ++player) {
                auto& own = streams.Of(static_cast<int>(player));
                const auto states = own.state.View();
                std::size_t next = 0;
                std::uint32_t posture = 0;
                for (auto& point : own.tracks.Records()) {
                    for (; next < states.size() && states[next].at <= point.at; ++next)
                        posture = postureOf(states[next]);
                    point.flags |= posture << TrackPostureShift;
                }

                for (const auto& [equip, bit] : ActiveBits) {
                    const auto records = own.abilities[static_cast<std::size_t>(AbilityIndex(equip))].View();
                    std::size_t following = 0;
                    const AbilityRecord* current = nullptr;
                    for (auto& point : own.tracks.Records()) {
                        for (; following < records.size() && records[following].at <= point.at; ++following)
                            current = &records[following];
                        if (!current || !(current->flags & AbilityActive)) continue;
                        point.flags |= bit;
                        const auto held = std::find_if(DevicePostures.begin(), DevicePostures.end(), [current](const auto& each) { return each.first == current->device; });
                        if (held != DevicePostures.end() && !((point.flags >> TrackPostureShift) & TrackPostureMask)) point.flags |= held->second << TrackPostureShift;
                    }
                }
            }
        }

        // Counts each player's damage by ability again from the recording, as the model does, in all and on each
        // opponent: older saves kept it by the equip slot that dealt it and none of it by opponent, and the recording's
        // flashes give each hit's slot and mode. A player whose hits don't all pair with their flashes keeps what was
        // saved.
        void CountDamageByAbility(Snapshot& s, const Streams& streams) {
            constexpr auto Hit = static_cast<std::uint8_t>(EventCode::Hit);
            const auto ids = streams.PlayerIds();
            const std::size_t players = ids.size();

            struct HitFlash {
                float at;
                std::uint8_t slot;
                std::uint8_t mode;
            };

            std::vector<std::vector<HitFlash>> flashes(players);
            for (const auto& event : streams.Flash().View()) {
                if (event.code == Hit && event.player < players) flashes[event.player].push_back({event.at, event.slot, event.mode});
            }

            std::vector<std::array<double, EquipSlots>> counted(players);
            std::vector<std::array<double, EquipSlots>> countedOn(players * players);
            std::vector<std::size_t> next(players);
            std::vector<bool> paired(players, true);

            for (const auto& record : streams.Combat().View()) {
                if (record.code != Hit || record.source >= players || !paired[record.source]) continue;

                const auto source = record.source;
                const int summon = SummonOf(record);
                int ability = summon ? DeviceLinks::SummonAbilitySlot(summon) : 0;

                if (!summon) {
                    auto& list = flashes[source];
                    auto& at = next[source];
                    while (at < list.size() && list[at].at < record.at)
                        ++at;
                    if (at == list.size() || list[at].at != record.at) {
                        paired[source] = false;
                        continue;
                    }
                    ability = DeviceLinks::AbilitySlot(record.device, list[at].mode, list[at].slot);
                    ++at;
                }

                if (record.target == NoStreamPlayer || record.target == source || !(record.amount > 0) || ability <= 0 || ability >= EquipSlots) continue;
                counted[source][static_cast<std::size_t>(ability)] += record.amount;
                if (record.target < players) countedOn[std::size_t{source} * players + record.target][static_cast<std::size_t>(ability)] += record.amount;
            }

            for (std::size_t slot = 0; slot < players; ++slot) {
                const auto player = s.players.find(ids[slot]);
                if (!paired[slot] || player == s.players.end()) continue;

                auto& saved = player->second.damageByAbility;
                double before = 0;
                double after = 0;
                for (std::size_t ability = 0; ability < EquipSlots; ++ability) {
                    before += saved[ability];
                    after += counted[slot][ability];
                }
                // Damage to a player past the recording's slots is in the save but not in the recording.
                constexpr double Rounding = 1;
                if (std::abs(before - after) > Rounding) continue;
                saved = counted[slot];
                for (std::size_t target = 0; target < players; ++target) {
                    const auto pair = s.pairs.find({ids[slot], ids[target]});
                    if (pair != s.pairs.end()) pair->second.damageByAbility = countedOn[slot * players + target];
                }
            }
        }

        // Saves from before healing by source put each heal of the recording to its source as the model does, from the
        // healers' flashed uses, kills and assists, the devices the recording shows them with, and the items they had
        // bought by then.
        void CountHealingBySource(Snapshot& s, const Streams& streams) {
            for (const auto& [id, player] : s.players)
                for (const double healing : player.healingBySource.likeliest)
                    if (healing > 0) return;

            const auto ids = streams.PlayerIds();
            std::vector<std::vector<int>> held(ids.size());
            for (std::size_t slot = 0; slot < ids.size(); ++slot) {
                const auto& own = streams.Of(static_cast<int>(slot));
                auto& devices = held[slot];
                for (const auto& ability : own.abilities)
                    for (const auto& record : ability.View())
                        devices.push_back(record.device);
                for (const auto& shot : own.shots.View())
                    devices.push_back(shot.device);
                for (const auto& loadout : own.loadout.View())
                    devices.push_back(loadout.talent);
                std::sort(devices.begin(), devices.end());
                devices.erase(std::unique(devices.begin(), devices.end()), devices.end());
            }
            auto equipped = held;

            enum class Kind : std::uint8_t {
                Loadout,
                Use,
                Kill,
                Healed,
                Heal
            };
            struct Timed {
                double key;
                Kind kind;
                std::uint8_t player;
                std::uint32_t index;
            };

            const auto flash = streams.Flash().View();
            const auto kills = streams.Kills().View();
            const auto combat = streams.Combat().View();
            std::vector<Timed> timeline;
            for (std::size_t slot = 0; slot < ids.size(); ++slot) {
                const auto loadouts = streams.Of(static_cast<int>(slot)).loadout.View();
                for (std::uint32_t i = 0; i < loadouts.size(); ++i)
                    timeline.push_back({loadouts[i].at, Kind::Loadout, static_cast<std::uint8_t>(slot), i});
            }
            for (std::uint32_t i = 0; i < flash.size(); ++i) {
                const auto code = static_cast<EventCode>(flash[i].code);
                const bool use = code == EventCode::Fire || code == EventCode::FireNoSim || code == EventCode::FireMulti || code == EventCode::Cooldown || code == EventCode::Start;
                if (use && flash[i].player < ids.size()) timeline.push_back({flash[i].at, Kind::Use, flash[i].player, i});
            }
            for (std::uint32_t i = 0; i < kills.size(); ++i)
                if (kills[i].killer < ids.size()) timeline.push_back({kills[i].at, Kind::Kill, kills[i].killer, i});
            for (std::uint32_t i = 0; i < combat.size(); ++i) {
                const auto& record = combat[i];
                if (record.code != static_cast<std::uint8_t>(EventCode::Healed) || record.source >= ids.size() || record.target >= ids.size() || !(record.amount > 0)) continue;
                timeline.push_back({record.at, Kind::Healed, record.source, i});
                if (record.source != record.target) timeline.push_back({record.at + HealSources::LateUse, Kind::Heal, record.source, i});
            }
            std::stable_sort(timeline.begin(), timeline.end(), [](const Timed& a, const Timed& b) { return a.key != b.key ? a.key < b.key : a.kind < b.kind; });

            HealSources sources;
            std::vector<HealingBySource> counted(ids.size());
            std::vector<int> groups;
            for (const auto& event : timeline) {
                const int id = ids[event.player];
                if (event.kind == Kind::Loadout) {
                    const auto& items = streams.Of(event.player).loadout.View()[event.index].items;
                    equipped[event.player] = held[event.player];
                    equipped[event.player].insert(equipped[event.player].end(), std::begin(items), std::end(items));
                } else if (event.kind == Kind::Use) {
                    sources.Use(id, flash[event.index].slot, flash[event.index].at);
                } else if (event.kind == Kind::Kill) {
                    sources.KillOrAssist(id, kills[event.index].at);
                } else if (event.kind == Kind::Healed) {
                    const auto& heal = combat[event.index];
                    sources.Healed(id, ids[heal.target], heal.at, heal.requested);
                } else {
                    const auto& heal = combat[event.index];
                    HealSources::Heal resolving{id, ids[heal.target], heal.at, heal.requested, heal.device};
                    // The recipient's effects at the heal; not known before their first recorded list.
                    const auto& recipient = streams.Of(heal.target);
                    if (LastAt(recipient.effectIndex.View(), heal.at)) {
                        groups.clear();
                        for (const auto& effect : ListAt(recipient.effectIndex.View(), recipient.effects.View(), heal.at))
                            groups.push_back(effect.group);
                        resolving.recipientEffects = std::span<const int>(groups);
                    }
                    counted[event.player].Add(sources.Resolve(resolving, equipped[event.player]), heal.amount);
                }
            }

            for (std::size_t slot = 0; slot < ids.size(); ++slot)
                if (const auto player = s.players.find(ids[slot]); player != s.players.end()) player->second.healingBySource = counted[slot];
        }

        // Older saves hold a false use from a respawn. Only ultimates and track
        // points have a time to find it by, so other slots' totals stay as saved.
        void DropRespawnUses(Snapshot& s, std::vector<TrackPoint>& tracks) {
            constexpr double RespawnWindow = 0.5;
            constexpr unsigned AbilityFlags = TrackUltimate | TrackAbilityQ | TrackAbilityF | TrackAltFire;

            std::map<int, std::vector<double>> starts;
            for (const auto& [id, player] : s.players) {
                auto& list = starts[id];
                for (const auto& life : player.lives)
                    list.push_back(life.start);
                std::sort(list.begin(), list.end());
            }

            const auto atRespawn = [&starts](int id, double at) {
                const auto player = starts.find(id);
                if (player == starts.end()) return false;
                const auto& list = player->second;
                const auto next = std::lower_bound(list.begin(), list.end(), at - RespawnWindow);
                return next != list.end() && *next <= at + RespawnWindow;
            };

            std::erase_if(s.ultimates, [&](const UltimateUse& use) {
                if (!atRespawn(use.player, use.at)) return false;
                auto& player = s.players.at(use.player);
                if (player.abilityUses[2]) --player.abilityUses[2];
                if (player.abilities) --player.abilities;
                return true;
            });

            for (auto& point : tracks) {
                if ((point.flags & AbilityFlags) && atRespawn(point.player, point.at)) point.flags &= ~AbilityFlags;
            }
        }

        // --- JSON serialization -----------------------------------------------------

        class JsonBuilder {
        public:
            explicit JsonBuilder(std::size_t reserveBytes) {
                out_.reserve(reserveBytes);
            }

            void Raw(std::string_view s) {
                out_.append(s);
            }

            void Char(char c) {
                out_.push_back(c);
            }

            void Bool(bool v) {
                out_.append(v ? "true" : "false");
            }

            template<typename Int>
                requires(std::is_integral_v<Int> && !std::is_same_v<Int, bool>)
            void IntVal(Int v) {
                char buf[32];
                const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v);
                if (ec == std::errc{})
                    out_.append(buf, ptr);
                else
                    out_.push_back('0');
            }

            void Num(double v) {
                if (!std::isfinite(v)) {
                    out_.push_back('0');
                    return;
                }
                char buf[32];
                const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v);
                if (ec == std::errc{})
                    out_.append(buf, ptr);
                else
                    out_.push_back('0');
            }

            void Str(std::string_view text) {
                out_.push_back('"');
                const auto* bytes = reinterpret_cast<const unsigned char*>(text.data());
                const std::size_t n = text.size();

                for (std::size_t i = 0; i < n;) {
                    const unsigned char b0 = bytes[i];
                    if (b0 < 0x80u) {
                        switch (b0) {
                            case '"':
                                out_.append("\\\"");
                                break;
                            case '\\':
                                out_.append("\\\\");
                                break;
                            case '\b':
                                out_.append("\\b");
                                break;
                            case '\f':
                                out_.append("\\f");
                                break;
                            case '\n':
                                out_.append("\\n");
                                break;
                            case '\r':
                                out_.append("\\r");
                                break;
                            case '\t':
                                out_.append("\\t");
                                break;
                            default:
                                if (b0 < 0x20u) {
                                    constexpr char Hex[] = "0123456789abcdef";
                                    const char esc[6] = {'\\', 'u', '0', '0', Hex[b0 >> 4], Hex[b0 & 0x0fu]};
                                    out_.append(esc, 6);
                                } else {
                                    out_.push_back(static_cast<char>(b0));
                                }
                                break;
                        }
                        ++i;
                        continue;
                    }

                    if (b0 >= 0xC2u && b0 <= 0xDFu && i + 1 < n && (bytes[i + 1] & 0xC0u) == 0x80u) {
                        out_.append(text.data() + i, 2);
                        i += 2;
                    } else if (b0 >= 0xE0u && b0 <= 0xEFu && i + 2 < n && (bytes[i + 1] & 0xC0u) == 0x80u && (bytes[i + 2] & 0xC0u) == 0x80u && !(b0 == 0xE0u && bytes[i + 1] < 0xA0u) && !(b0 == 0xEDu && bytes[i + 1] >= 0xA0u)) {
                        out_.append(text.data() + i, 3);
                        i += 3;
                    } else if (b0 >= 0xF0u && b0 <= 0xF4u && i + 3 < n && (bytes[i + 1] & 0xC0u) == 0x80u && (bytes[i + 2] & 0xC0u) == 0x80u && (bytes[i + 3] & 0xC0u) == 0x80u && !(b0 == 0xF0u && bytes[i + 1] < 0x90u) && !(b0 == 0xF4u && bytes[i + 1] >= 0x90u)) {
                        out_.append(text.data() + i, 4);
                        i += 4;
                    } else {
                        out_.append("\xEF\xBF\xBD", 3);
                        ++i;
                    }
                }
                out_.push_back('"');
            }

            std::string Finish() {
                return std::move(out_);
            }

        private:
            std::string out_;
        };

        void WriteTeamScores(JsonBuilder& b, const Snapshot& s) {
            b.Raw(",\n \"teamScores\":[");
            bool first = true;
            for (const auto& [team, score] : s.teamScores) {
                if (!first) b.Char(',');
                first = false;
                b.Raw("{\"team\":");
                b.IntVal(team);
                b.Raw(",\"score\":");
                b.IntVal(score);
                b.Char('}');
            }
            b.Char(']');
        }

        void WritePoints(JsonBuilder& b, const Snapshot& s) {
            b.Raw(",\n \"points\":[");
            bool first = true;
            for (const auto& point : s.points) {
                if (!first) b.Char(',');
                first = false;
                b.Char('[');
                b.Num(point.at);
                b.Char(',');
                b.IntVal(point.team);
                b.Char(']');
            }
            b.Char(']');
        }

        void WriteTimeline(JsonBuilder& b, const Snapshot& s) {
            b.Raw(",\n \"timelineTeams\":[");
            b.IntVal(s.timelineTeams[0]);
            b.Char(',');
            b.IntVal(s.timelineTeams[1]);
            b.Raw("],\n \"timeline\":[");

            bool first = true;
            for (const auto& point : s.timeline) {
                if (!first) b.Char(',');
                first = false;
                b.Char('[');
                b.Num(point.at);
                b.Char(',');
                b.IntVal(point.damage[0]);
                b.Char(',');
                b.IntVal(point.damage[1]);
                b.Char(',');
                b.IntVal(point.kills[0]);
                b.Char(',');
                b.IntVal(point.kills[1]);
                b.Char(']');
            }
            b.Char(']');
        }

        void WriteKillLog(JsonBuilder& b, const Snapshot& s) {
            b.Raw(",\n \"killLog\":[");
            bool first = true;
            for (const auto& kill : s.killLog) {
                if (!first) b.Char(',');
                first = false;
                b.Char('[');
                b.Num(kill.at);
                b.Char(',');
                b.IntVal(kill.killer);
                b.Char(',');
                b.IntVal(kill.victim);
                b.Char(',');
                b.Num(kill.where.x);
                b.Char(',');
                b.Num(kill.where.y);
                b.Char(',');
                b.Num(kill.where.z);
                b.Char(']');
            }
            b.Char(']');
        }

        void WriteUltimates(JsonBuilder& b, const Snapshot& s) {
            b.Raw(",\n \"ultimates\":[");
            bool first = true;
            for (const auto& use : s.ultimates) {
                if (!first) b.Char(',');
                first = false;
                b.Char('[');
                b.Num(use.at);
                b.Char(',');
                b.IntVal(use.player);
                b.Char(']');
            }
            b.Char(']');
        }

        void WriteWalked(JsonBuilder& b, const Snapshot& s) {
            b.Raw(",\n \"walked\":\"");
            for (const auto& cell : s.walked) {
                b.IntVal(cell.x);
                b.Char(',');
                b.IntVal(cell.y);
                b.Char(';');
            }
            b.Char('"');
        }

        void WritePlayerHeader(JsonBuilder& b, int id, const Player& p) {
            b.Raw("\"id\":");
            b.IntVal(id);
            b.Raw(",\"team\":");
            b.IntVal(p.team);
            if (p.teamPlace > 0) {
                b.Raw(",\"teamPlace\":");
                b.IntVal(p.teamPlace);
            }
            if (p.queueGroup > 0) {
                b.Raw(",\"queueGroup\":");
                b.IntVal(p.queueGroup);
            }
            b.Raw(",\"name\":");
            b.Str(p.name);
            b.Raw(",\"champion\":");
            b.Str(p.champion);
            if (!p.loadoutName.empty()) {
                b.Raw(",\"loadoutName\":");
                b.Str(p.loadoutName);
            }
            b.Raw(",\"local\":");
            b.Bool(p.local);
            b.Raw(",\"eyeHeight\":");
            b.Num(p.eyeHeight);
            b.Raw(",\"profile\":");
            b.IntVal(p.profile);
            b.Raw(",\"skin\":");
            b.IntVal(p.skin);
            b.Raw(",\"weaponSkin\":");
            b.IntVal(p.weaponSkin);
            b.Raw(",\"mountSkin\":");
            b.IntVal(p.mountSkin);
            if (p.deathStamp > 0) {
                b.Raw(",\"deathStamp\":");
                b.IntVal(p.deathStamp);
            }
            if (p.deathCard > 0) {
                b.Raw(",\"deathCard\":");
                b.IntVal(p.deathCard);
            }
            if (p.voicePref > 0) {
                b.Raw(",\"voicePref\":");
                b.IntVal(p.voicePref);
            }
        }

        void WriteSlotAmounts(JsonBuilder& b, const std::array<double, EquipSlots>& amounts) {
            b.Char('[');
            bool first = true;
            for (std::size_t slot = 0; slot < amounts.size(); ++slot) {
                if (amounts[slot] <= 0) continue;
                if (!first) b.Char(',');
                first = false;
                b.Char('[');
                b.IntVal(slot);
                b.Char(',');
                b.Num(amounts[slot]);
                b.Char(']');
            }
            b.Char(']');
        }

        void WritePlayerScores(JsonBuilder& b, const Player& p) {
            b.Raw(",\"scores\":{\"damage\":");
            b.IntVal(p.scores.damage);
            b.Raw(",\"healing\":");
            b.IntVal(p.scores.healing);
            b.Raw(",\"shielding\":");
            b.IntVal(p.scores.shielding);
            b.Raw(",\"kills\":");
            b.IntVal(p.scores.kills);
            b.Raw(",\"deaths\":");
            b.IntVal(p.scores.deaths);
            b.Raw(",\"assists\":");
            b.IntVal(p.scores.assists);
            b.Raw(",\"damageTakenPerLife\":");
            b.IntVal(p.scores.damageTakenPerLife);
            b.Raw(",\"objective\":");
            b.IntVal(p.scores.objective);
            b.Raw(",\"soloKills\":");
            b.IntVal(p.scores.soloKills);
            b.Raw("},\"rawScores\":[");
            for (std::size_t i = 0; i < p.rawScores.size(); ++i) {
                if (i) b.Char(',');
                b.IntVal(p.rawScores[i]);
            }
            b.Char(']');
        }

        void WritePlayerCombat(JsonBuilder& b, const Player& p) {
            b.Raw(",\"aimHabits\":{\"hits\":");
            b.IntVal(p.habits.hits);
            b.Raw(",\"away\":");
            b.IntVal(p.habits.away);
            b.Raw(",\"flicks\":");
            b.IntVal(p.habits.flicks);
            b.Raw(",\"snaps\":");
            b.IntVal(p.habits.snaps);
            b.Raw(",\"switches\":");
            b.IntVal(p.habits.switches);
            b.Raw("},\"earlyRespawns\":");
            b.IntVal(p.earlyRespawns);
            b.Raw(",\"combat\":{\"detection\":");
            b.IntVal(static_cast<int>(p.combat.detection));
            b.Raw(",\"findings\":[");
            for (std::size_t i = 0; i < p.combat.findings.size(); ++i) {
                if (i) b.Char(',');
                const auto& finding = p.combat.findings[i];
                b.Raw("{\"kind\":");
                b.IntVal(static_cast<int>(finding.kind));
                b.Raw(",\"level\":");
                b.IntVal(static_cast<int>(finding.level));
                b.Raw(",\"device\":");
                b.IntVal(finding.device);
                b.Char('}');
            }
            b.Raw("]}");
        }

        // From the recording where the snapshot has it, else as an earlier save held them.
        ShopSlots ShopAtEnd(const Snapshot& s, int id, const Player& p) {
            const PlayerStreams* own = s.StreamsOf(id);
            if (!own || own->loadout.View().empty()) return p.shop;
            return ShopSlots::Of(HeldLoadouts(own->loadout.View()).back());
        }

        void WriteShop(JsonBuilder& b, const ShopSlots& shop) {
            if (shop.Empty()) return;
            b.Raw(",\"items\":[");
            for (std::size_t slot = 0; slot < shop.items.size(); ++slot) {
                if (slot) b.Char(',');
                b.Char('[');
                b.IntVal(shop.items[slot]);
                b.Char(',');
                b.IntVal(shop.levels[slot]);
                b.Char(']');
            }
            b.Char(']');
        }

        void WritePlayer(JsonBuilder& b, const Snapshot& s, int id, const Player& p) {
            b.Raw("\n  {");
            WritePlayerHeader(b, id, p);
            b.Raw(",\"title\":");
            b.IntVal(p.title);
            b.Raw(",\"level\":");
            b.IntVal(p.level);
            WriteShop(b, ShopAtEnd(s, id, p));

            WritePlayerScores(b, p);

            b.Raw(",\"observedSeconds\":");
            b.Num(p.observedSeconds);
            b.Raw(",\"aliveSeconds\":");
            b.Num(p.aliveSeconds);
            b.Raw(",\"distance\":");
            b.Num(p.distance);
            b.Raw(",\"horizontalDistance\":");
            b.Num(p.horizontalDistance);
            b.Raw(",\"damageDealt\":");
            b.Num(p.damageDealt);
            b.Raw(",\"damageReceived\":");
            b.Num(p.damageReceived);
            b.Raw(",\"healingDone\":");
            b.Num(p.healingDone);
            b.Raw(",\"healingReceived\":");
            b.Num(p.healingReceived);
            b.Raw(",\"selfHealing\":");
            b.Num(p.selfHealing);
            b.Raw(",\"overhealing\":");
            b.Num(p.overhealing);
            b.Raw(",\"damageToShields\":");
            b.Num(p.damageToShields);

            b.Raw(",\"damageByAbility\":");
            WriteSlotAmounts(b, p.damageByAbility);
            b.Raw(",\"healingBySource\":");
            WriteSlotAmounts(b, p.healingBySource.likeliest);
            b.Raw(",\"healingBySourceUnsure\":");
            WriteSlotAmounts(b, p.healingBySource.unsure);
            b.Raw(",\"healingBySourceCouldAdd\":");
            WriteSlotAmounts(b, p.healingBySource.couldAdd);

            b.Raw(",\"lives\":[");
            for (std::size_t i = 0; i < p.lives.size(); ++i) {
                if (i) b.Char(',');
                const auto& life = p.lives[i];
                b.Char('[');
                b.Num(life.start);
                b.Char(',');
                b.Num(life.end);
                b.Char(',');
                b.IntVal(life.kills);
                b.Char(',');
                b.IntVal(life.killer);
                b.Char(']');
            }

            b.Raw("],\"primaryShots\":");
            b.IntVal(p.primaryShots);
            b.Raw(",\"instantShots\":");
            b.IntVal(p.instantShots);
            b.Raw(",\"projectileShots\":");
            b.IntVal(p.projectileShots);
            b.Raw(",\"primaryHits\":");
            b.IntVal(p.primaryHits);
            b.Raw(",\"hookThrows\":");
            b.IntVal(p.hookThrows);
            b.Raw(",\"hookHits\":");
            b.IntVal(p.hookHits);
            b.Raw(",\"abilities\":");
            b.IntVal(p.abilities);
            b.Raw(",\"abilityAttempts\":");
            b.IntVal(p.abilityAttempts);
            b.Raw(",\"reloads\":");
            b.IntVal(p.reloads);

            b.Raw(",\"abilityUses\":[");
            for (std::size_t i = 0; i < p.abilityUses.size(); ++i) {
                if (i) b.Char(',');
                b.IntVal(p.abilityUses[i]);
            }

            b.Raw("],\"events\":");
            b.IntVal(p.events);
            b.Raw(",\"dropped\":");
            b.IntVal(p.dropped);
            b.Raw(",\"unresolved\":");
            b.IntVal(p.unresolved);
            b.Raw(",\"discontinuities\":");
            b.IntVal(p.discontinuities);
            b.Raw(",\"invalid\":");
            b.IntVal(p.invalid);
            b.Raw(",\"baselines\":");
            b.IntVal(p.baselines);

            WritePlayerCombat(b, p);
            b.Char('}');
        }

        void WritePair(JsonBuilder& b, std::pair<int, int> key, const Pair& pair) {
            b.Raw("{\"source\":");
            b.IntVal(key.first);
            b.Raw(",\"target\":");
            b.IntVal(key.second);
            b.Raw(",\"damage\":");
            b.Num(pair.damage);
            b.Raw(",\"healing\":");
            b.Num(pair.healing);
            b.Raw(",\"kills\":");
            b.IntVal(pair.kills);
            b.Raw(",\"assists\":");
            b.IntVal(pair.assists);
            b.Raw(",\"shots\":");
            b.IntVal(pair.aim.shots);
            b.Raw(",\"hits\":");
            b.IntVal(pair.aim.hits);
            b.Raw(",\"headshots\":");
            b.IntVal(pair.aim.headshots);
            if (pair.damage > 0) {
                b.Raw(",\"damageByAbility\":");
                WriteSlotAmounts(b, pair.damageByAbility);
            }
            b.Char('}');
        }

        // --- JSON deserialization ---------------------------------------------------

        void ReadTeamScores(const Json& root, Snapshot& s) {
            const auto scores = root.find("teamScores");
            if (scores == root.end() || !scores->is_array()) return;

            for (const auto& item : *scores) {
                const int team = item.is_object() ? Integer(item, "team", -1) : -1;
                if (team >= 0 && team < 16) s.teamScores[team] = (std::max)(0, Integer(item, "score"));
            }
        }

        void ReadPoints(const Json& root, Snapshot& s) {
            const auto points = root.find("points");
            if (points == root.end() || !points->is_array()) return;

            for (const auto& item : *points) {
                if (s.points.size() == MostPoints) break;
                if (Tuple(item, 2)) s.points.push_back({AmountAt(item, 0), IntegerAt(item, 1)});
            }
        }

        void ReadTimeline(const Json& root, Snapshot& s) {
            if (const auto teams = root.find("timelineTeams"); teams != root.end() && Tuple(*teams, 2)) s.timelineTeams = {IntegerAt(*teams, 0), IntegerAt(*teams, 1)};

            const auto timeline = root.find("timeline");
            if (timeline == root.end() || !timeline->is_array()) return;

            for (const auto& item : *timeline) {
                if (s.timeline.size() == MostTimelinePoints) break;
                if (Tuple(item, 5)) s.timeline.push_back({AmountAt(item, 0), {IntegerAt(item, 1), IntegerAt(item, 2)}, {IntegerAt(item, 3), IntegerAt(item, 4)}});
            }
        }

        void ReadKillLog(const Json& root, Snapshot& s) {
            const auto killLog = root.find("killLog");
            if (killLog == root.end() || !killLog->is_array()) return;

            for (const auto& item : *killLog) {
                if (s.killLog.size() == MostKills) break;
                if (Tuple(item, 6)) s.killLog.push_back({AmountAt(item, 0), IntegerAt(item, 1), IntegerAt(item, 2), {NumberAt(item, 3), NumberAt(item, 4), NumberAt(item, 5)}});
            }
        }

        void ReadUltimates(const Json& root, Snapshot& s) {
            const auto ultimates = root.find("ultimates");
            if (ultimates == root.end() || !ultimates->is_array()) return;

            // Matches saved before channelled ultimates were told apart list every pulse of one, a moment apart.
            constexpr double PulseGap = 1;
            std::map<int, double> lastPulse;
            for (const auto& item : *ultimates) {
                if (s.ultimates.size() == MostUltimates) break;
                if (!Tuple(item, 2)) continue;
                const double at = AmountAt(item, 0);
                const int player = IntegerAt(item, 1);
                const auto last = lastPulse.find(player);
                const bool samePulse = last != lastPulse.end() && at - last->second < PulseGap;
                lastPulse[player] = at;
                if (!samePulse) s.ultimates.push_back({at, player});
            }
        }

        void ReadPlayerCombat(const Json& item, Player& p) {
            if (const auto habits = item.find("aimHabits"); habits != item.end() && habits->is_object()) {
                const auto count = [&](const char* key) { return static_cast<std::uint32_t>((std::min)(Count(*habits, key), std::uint64_t{UINT32_MAX})); };
                p.habits = {count("hits"), count("away"), count("flicks"), count("snaps"), count("switches")};
            }

            p.earlyRespawns = static_cast<std::uint32_t>((std::min)(Count(item, "earlyRespawns"), std::uint64_t{UINT32_MAX}));

            const auto combat = item.find("combat");
            if (combat == item.end() || !combat->is_object()) return;

            const int detection = Integer(*combat, "detection");
            p.combat.detection = detection >= 0 && detection <= 3 ? static_cast<Detection>(detection) : Detection::Unavailable;

            if (const auto findings = combat->find("findings"); findings != combat->end() && findings->is_array() && findings->size() <= CheatKinds) {
                std::vector<CheatFinding> saved;
                for (const auto& finding : *findings) {
                    const int kind = Integer(finding, "kind", -1);
                    const int level = Integer(finding, "level");
                    if (kind < 0 || kind >= CheatKinds || level < static_cast<int>(Detection::Suspicious) || level > static_cast<int>(Detection::Cheater)) continue;
                    saved.push_back({static_cast<CheatKind>(kind), static_cast<Detection>(level), Integer(finding, "device")});
                }
                Combat::Restore(p, saved);
            } else if (p.combat.detection >= Detection::Suspicious) {
                // Older saves name the flagged card as "Card 2: Bowling Ball".
                std::string card = Text(*combat, "card");
                if (const auto separator = card.find(": "); separator != std::string::npos) card.erase(0, separator + 2);
                Combat::RestoreCard(p, card);
            }
        }

        bool ReadPlayer(const Json& item, Snapshot& s) {
            if (!item.is_object()) return false;
            const int id = Integer(item, "id");
            if (id == 0 || s.players.contains(id)) return false;

            auto& p = s.players[id];
            p.id = id;
            p.team = Integer(item, "team", -1);
            p.teamPlace = Integer(item, "teamPlace");
            p.queueGroup = Integer(item, "queueGroup");
            p.name = Text(item, "name");
            p.champion = Text(item, "champion");
            p.loadoutName = Text(item, "loadoutName");
            p.local = Flag(item, "local");
            p.eyeHeight = Amount(item, "eyeHeight");
            p.profile = Integer(item, "profile");
            p.skin = Integer(item, "skin");
            p.weaponSkin = Integer(item, "weaponSkin");
            p.mountSkin = Integer(item, "mountSkin");
            p.deathStamp = Integer(item, "deathStamp");
            p.deathCard = Integer(item, "deathCard");
            p.voicePref = Integer(item, "voicePref");
            p.title = Integer(item, "title");
            p.level = Integer(item, "level");

            if (const auto items = item.find("items"); items != item.end() && items->is_array() && items->size() == p.shop.items.size()) {
                for (std::size_t slot = 0; slot < p.shop.items.size(); ++slot) {
                    const auto& entry = (*items)[slot];
                    if (!Tuple(entry, 2)) continue;
                    p.shop.items[slot] = (std::max)(0, IntegerAt(entry, 0));
                    p.shop.levels[slot] = (std::max)(0, IntegerAt(entry, 1));
                }
            }

            if (const auto scores = item.find("scores"); scores != item.end() && scores->is_object()) {
                const auto score = [&](const char* key) { return (std::max)(0, Integer(*scores, key)); };
                p.scores = {score("damage"), score("healing"), score("shielding"), score("kills"), score("deaths"), score("assists"), score("damageTakenPerLife"), score("objective"), score("soloKills")};
            }

            if (const auto raw = item.find("rawScores"); raw != item.end() && Tuple(*raw, p.rawScores.size())) {
                for (std::size_t slot = 0; slot < p.rawScores.size(); ++slot)
                    p.rawScores[slot] = IntegerAt(*raw, slot);
            }

            // Older saves hold damage by the equip slot that dealt it; their champion says where its support slots count.
            const auto byAbility = item.find("damageByAbility");
            const bool linked = byAbility != item.end();
            if (const auto slots = linked ? byAbility : item.find("damageFromSlots"); slots != item.end() && slots->is_array()) {
                for (const auto& entry : *slots) {
                    if (!Tuple(entry, 2)) continue;
                    const int slot = IntegerAt(entry, 0);
                    const int ability = linked ? slot : DeviceLinks::ChampionAbilitySlot(p.champion, slot);
                    if (ability >= 0 && ability < EquipSlots) p.damageByAbility[static_cast<std::size_t>(ability)] += AmountAt(entry, 1);
                }
            }

            ReadSlotAmounts(item, "healingBySource", p.healingBySource.likeliest);
            ReadSlotAmounts(item, "healingBySourceUnsure", p.healingBySource.unsure);
            ReadSlotAmounts(item, "healingBySourceCouldAdd", p.healingBySource.couldAdd);

            p.damageToShields = Amount(item, "damageToShields");

            if (const auto lives = item.find("lives"); lives != item.end() && lives->is_array()) {
                for (const auto& life : *lives) {
                    if (p.lives.size() == MostLives) break;
                    if (Tuple(life, 4)) p.lives.push_back({AmountAt(life, 0), AmountAt(life, 1), IntegerAt(life, 2), IntegerAt(life, 3)});
                }
            }

            p.overhealing = Amount(item, "overhealing");
            p.observedSeconds = Amount(item, "observedSeconds");
            p.aliveSeconds = Amount(item, "aliveSeconds");
            p.distance = Amount(item, "distance");
            p.horizontalDistance = Amount(item, "horizontalDistance");
            p.damageDealt = Amount(item, "damageDealt");
            p.damageReceived = Amount(item, "damageReceived");
            p.healingDone = Amount(item, "healingDone");
            p.healingReceived = Amount(item, "healingReceived");
            p.selfHealing = Amount(item, "selfHealing");
            p.primaryShots = Count(item, "primaryShots");
            p.instantShots = Count(item, "instantShots");
            p.projectileShots = Count(item, "projectileShots");
            p.primaryHits = Count(item, "primaryHits");
            p.hookThrows = Count(item, "hookThrows");
            p.hookHits = Count(item, "hookHits");
            p.abilities = Count(item, "abilities");
            p.abilityAttempts = Count(item, "abilityAttempts");
            p.reloads = Count(item, "reloads");

            if (const auto uses = item.find("abilityUses"); uses != item.end() && uses->is_array()) {
                for (std::size_t slot = 0; slot < (std::min)(uses->size(), p.abilityUses.size()); ++slot) {
                    if ((*uses)[slot].is_number_unsigned()) p.abilityUses[slot] = (*uses)[slot].get<std::uint64_t>();
                }
            }

            p.events = Count(item, "events");
            p.dropped = Count(item, "dropped");
            p.unresolved = Count(item, "unresolved");
            p.discontinuities = Count(item, "discontinuities");
            p.invalid = Count(item, "invalid");
            p.baselines = Count(item, "baselines");

            ReadPlayerCombat(item, p);
            return true;
        }

        void ReadPairs(const Json& root, Snapshot& s, int format) {
            if (const auto pairs = root.find("pairs"); pairs != root.end() && pairs->is_array()) {
                for (const auto& item : *pairs) {
                    if (!item.is_object()) continue;
                    const int source = Integer(item, "source");
                    const int target = Integer(item, "target");
                    // Every pair must name two known players; CSV export relies on it.
                    if (!s.players.contains(source) || !s.players.contains(target) || s.pairs.size() >= MaximumPlayers * MaximumPlayers) continue;
                    auto& pair = s.pairs[{source, target}];
                    pair = {Amount(item, "damage"), Amount(item, "healing"), Count(item, "kills"), Count(item, "assists"), ReadAim(item)};
                    ReadSlotAmounts(item, "damageByAbility", pair.damageByAbility);
                }
            }

            // Older formats kept only your own aim, per enemy.
            const auto local = std::find_if(s.players.begin(), s.players.end(), [](const auto& entry) { return entry.second.local; });
            const auto aim = root.find("aim");
            if (format < 3 && local != s.players.end() && aim != root.end() && aim->is_object()) {
                if (const auto targets = aim->find("targets"); targets != aim->end() && targets->is_array() && targets->size() <= MaximumPlayers) {
                    for (const auto& target : *targets) {
                        const int id = target.is_object() ? Integer(target, "player") : 0;
                        if (s.players.contains(id) && id != local->first) s.pairs[{local->first, id}].aim = ReadAim(target);
                    }
                }
            }

            for (const auto& [key, pair] : s.pairs)
                s.players[key.first].aim += pair.aim;
        }

        bool FromJson(std::string text, Snapshot& result, Contents contents) {
            try {
                // Last in the file comes first here, so erasing it moves as little as can be.
                const auto tracks = TakeList(text, TracksKey);
                const auto shots = TakeList(text, ShotsKey);
                if (!ShallowEnough(text)) return false;
                const auto root = Json::parse(text, nullptr, false);
                const int format = root.is_object() ? Integer(root, "format") : 0;
                if (format < 1 || format > Format) return false;

                const auto players = root.find("players");
                if (players == root.end() || !players->is_array() || players->size() > MaximumPlayers) return false;

                Snapshot s;
                s.session = Count(root, "session");
                s.matchId = static_cast<std::uint32_t>((std::min<std::uint64_t>)(Count(root, "matchId"), UINT32_MAX));
                s.map = Text(root, "map");
                s.finishedAt = static_cast<std::int64_t>(Count(root, "finishedAt"));
                s.seconds = (std::min)(Amount(root, "seconds"), MostSeconds);
                s.gameSeconds = Integer(root, "gameSeconds");
                s.lateStart = Flag(root, "lateStart");
                s.replay = Flag(root, "replay");
                s.byServer = Flag(root, "server");
                s.completed = Flag(root, "completed");
                s.winningTeam = (std::max)(-1, Integer(root, "winningTeam", -1));
                s.wholeMatch = Flag(root, "wholeMatch");
                s.streamsFile = StreamsFileOf(root);

                ReadTeamScores(root, s);
                // Formats below these fields leave the lists empty and the pages built on them hidden.
                ReadPoints(root, s);
                ReadTimeline(root, s);
                ReadKillLog(root, s);
                ReadUltimates(root, s);
                if (const auto walked = root.find("walked"); walked != root.end() && walked->is_string()) s.walked = ParseWalked(walked->get_ref<const std::string&>());

                for (const auto& item : *players) {
                    if (!ReadPlayer(item, s)) return false;
                }
                if (Integer(root, "healingBySourceRound") < HealingBySourceRound)
                    for (auto& [id, player] : s.players)
                        player.healingBySource = {};
                ReadPairs(root, s, format);

                std::vector<TrackPoint> trackPoints;
                std::vector<ShotEvent> shotEvents;
                if (contents == Contents::Everything) {
                    trackPoints = ParseTracks(tracks);
                    shotEvents = ParseShots(shots);
                }
                if (format < 4) DropRespawnUses(s, trackPoints);

                s.streams = StreamsFromLists(trackPoints, shotEvents);
                result = std::move(s);
                return true;
            } catch (...) {
                return false;
            }
        }

        // --- File & directory helpers -----------------------------------------------

        std::wstring Stamp(std::int64_t seconds) {
            const std::time_t time = static_cast<std::time_t>(seconds);
            std::tm local{};
            wchar_t stamp[32] = L"match";
#ifdef _WIN32
            const bool known = localtime_s(&local, &time) == 0;
#else
            const bool known = localtime_r(&time, &local) != nullptr;
#endif
            if (known) std::wcsftime(stamp, std::size(stamp), L"%Y-%m-%d_%H-%M-%S", &local);
            return stamp;
        }

        bool HoldsStream(const fs::path& path) {
            return path.extension() == L".wls";
        }

        bool ReadBeforeRecording(const fs::path& path, std::string& text) {
            text.clear();
            FileUtil::FileHandle file = FileUtil::OpenForReading(path);
            if (!file) return false;

            std::uint64_t size = 0;
            if (!FileUtil::SizeOf(file.Get(), size) || size > MaximumFileSize) return false;

            constexpr std::size_t Step = 128 * 1024;
            while (text.size() < MaximumFileSize) {
                const auto had = text.size();
                const auto want = (std::min<std::size_t>)(Step, static_cast<std::size_t>(MaximumFileSize) - had);
                text.resize(had + want);

                std::size_t got = 0;
                if (!FileUtil::ReadSome(file.Get(), text.data() + had, want, got)) {
                    text.clear();
                    return false;
                }

                text.resize(had + got);
                const auto at = text.find(WholeMatchKey, had >= WholeMatchKey.size() ? had - WholeMatchKey.size() : 0);
                if (at != std::string::npos) {
                    text.resize(at + WholeMatchKey.size());
                    text += "\n}";
                    return true;
                }
                if (got == 0) return true;
            }
            return true;
        }

        template<class Predicate>
        std::vector<fs::path> ListMatchingFiles(const fs::path& directory, Predicate&& match) {
            std::vector<fs::path> result;
            try {
                std::error_code error;
                if (directory.empty() || !fs::is_directory(directory, error)) return result;

                for (fs::directory_iterator it(directory, error), end; !error && it != end; it.increment(error)) {
                    if (match(*it, error)) result.push_back(it->path());
                }
            } catch (...) {
                result.clear();
            }
            return result;
        }
        // Empty where the text names none. By text, as parsing every save to list them would take seconds.
        std::string StreamFileIn(std::string_view json) {
            for (const std::string_view key : {"\"streams\": \"", "\"streams\":\""}) {
                const auto at = json.find(key);
                if (at == std::string_view::npos) continue;
                const auto from = at + key.size();
                return std::string(json.substr(from, json.find('"', from) - from));
            }
            return {};
        }

        // The stream file an older build's JSON names, which never changes once written.
        std::string NamedStreamFile(const fs::path& path) {
            static std::mutex mutex;
            static std::map<fs::path, std::string> known;
            {
                std::scoped_lock lock(mutex);
                if (const auto found = known.find(path); found != known.end()) return found->second;
            }

            std::array<char, 2048> start{};
            std::size_t got = 0;
            {
                FileUtil::FileHandle file = FileUtil::OpenForReading(path);
                if (!file || !FileUtil::ReadSome(file.Get(), start.data(), start.size(), got)) return {};
            }
            std::string name = StreamFileIn({start.data(), got});
            // The browser viewer sorted a save's keys, which puts it near the end.
            if (std::string text; name.empty() && ReadBeforeRecording(path, text)) name = StreamFileIn(text);

            std::scoped_lock lock(mutex);
            return known.emplace(path, std::move(name)).first->second;
        }

        // By name, as a folder can be reached by more than one path.
        std::set<fs::path> NamedStreamFiles(const std::vector<fs::path>& saves) {
            std::set<fs::path> named;
            for (const auto& save : saves) {
                if (const std::string name = NamedStreamFile(save); !name.empty()) named.insert(fs::path(name));
            }
            return named;
        }

        std::vector<fs::path> ListJsonSaves(const fs::path& directory) {
            return ListMatchingFiles(directory, [](const fs::directory_entry& entry, std::error_code& error) { return entry.is_regular_file(error) && entry.path().extension() == L".json"; });
        }

        std::vector<fs::path> ListSaves(const fs::path& directory) {
            return ListMatchingFiles(directory, [](const fs::directory_entry& entry, std::error_code& error) { return entry.is_regular_file(error) && HoldsStream(entry.path()); });
        }

        void TakeStreams(Snapshot& snapshot, const StreamFile::Contents& file) {
            auto streams = StreamFile::ToStreams(file);
            MarkRepeatedShots(*streams);
            MarkLateRepeats(*streams);
            CountDamageByAbility(snapshot, *streams);
            CountHealingBySource(snapshot, *streams);
            RestoreAnimationState(*streams);
            snapshot.streams = std::move(streams);
        }

        // The stats in a stream file, which are only as far as they had got where the match was never finished.
        bool FromStreamFile(const fs::path& path, std::string json, std::int64_t writtenAt, float clock, bool recorded, Snapshot& snapshot) {
            if (json.empty() || !FromSummary(std::move(json), snapshot)) return false;
            if (!snapshot.finishedAt) {
                snapshot.finishedAt = writtenAt;
                snapshot.seconds = (std::max)(snapshot.seconds, static_cast<double>(clock));
            }
            snapshot.saveFile = path.filename().string();
            snapshot.streamsFile = recorded ? snapshot.saveFile : std::string{};
            return true;
        }

        bool LoadStreamFile(const fs::path& path, Snapshot& snapshot, Contents contents) {
            if (contents == Contents::Summary) {
                StreamFile::Outline outline;
                return StreamFile::ReadOutline(path, outline) && FromStreamFile(path, std::move(outline.summary), outline.summaryWrittenAt, outline.clock, outline.recordBytes > 0, snapshot);
            }
            StreamFile::Contents file;
            if (!StreamFile::Read(path, file) || !file.valid) return false;
            if (!FromStreamFile(path, file.summary, file.summaryWrittenAt, file.clock, !file.pieces.empty(), snapshot)) return false;
            if (!file.pieces.empty()) TakeStreams(snapshot, file);
            return true;
        }

        Saved SaveStatsAlone(const Snapshot& snapshot, const fs::path& directory) {
            std::error_code error;
            fs::create_directories(directory, error);

            Snapshot stats = snapshot;
            stats.streamsFile.clear();
            StreamFile::Contents file;
            file.header.session = snapshot.session;
            file.header.startedAt = snapshot.finishedAt - static_cast<std::int64_t>(snapshot.seconds);
            file.roster = RosterJson(stats);
            file.summary = ToJson(stats);
            file.summaryWrittenAt = static_cast<std::int64_t>(std::time(nullptr));
            file.ended = true;
            file.endedAt = snapshot.finishedAt;
            return StreamFile::WriteCompactFile(directory / snapshot.saveFile, file, false) ? Saved::Done : Saved::Failed;
        }
    } // namespace

    fs::path Directory() {
#ifdef _WIN32
        const DWORD required = GetEnvironmentVariableW(L"APPDATA", nullptr, 0);
        if (!required) return {};

        std::wstring appData(required, L'\0');
        const DWORD length = GetEnvironmentVariableW(L"APPDATA", appData.data(), required);
        if (!length || length >= required) return {};

        appData.resize(length);
        return fs::path(appData) / L"Wolper" / L"match-ledger" / L"matches";
#else
        // The browser keeps the matches it was given in the page's own storage (Web::MountPageStorage).
        return "/cache/match-ledger/matches";
#endif
    }

    bool WorthSaving(const Snapshot& s) {
        return WorthRecording(s) && s.seconds >= 30;
    }

    bool WorthRecording(const Snapshot& s) {
        return !s.replay && !s.practice && !s.players.empty();
    }

    std::string SaveFileName(std::uint64_t session, std::int64_t startedAt) {
        return fs::path(Stamp(startedAt) + L"_" + std::to_wstring(session) + L".wls").string();
    }

    std::string ToJson(const Snapshot& s) {
        JsonBuilder b(8192 + s.players.size() * 1024 + s.pairs.size() * 128 + s.walked.size() * 10 + s.timeline.size() * 32 + s.killLog.size() * 48);
        b.Raw("{\n \"format\":");
        b.IntVal(Format);
        b.Raw(",\n \"healingBySourceRound\":");
        b.IntVal(HealingBySourceRound);
        b.Raw(",\n \"session\":");
        b.IntVal(s.session);
        b.Raw(",\n \"matchId\":");
        b.IntVal(s.matchId);
        b.Raw(",\n \"map\":");
        b.Str(s.map);
        b.Raw(",\n \"finishedAt\":");
        b.IntVal(s.finishedAt);
        b.Raw(",\n \"seconds\":");
        b.Num(s.seconds);
        b.Raw(",\n \"gameSeconds\":");
        b.IntVal(s.gameSeconds);
        b.Raw(",\n \"lateStart\":");
        b.Bool(s.lateStart);
        b.Raw(",\n \"replay\":");
        b.Bool(s.replay);
        if (s.byServer) b.Raw(",\n \"server\":true");
        b.Raw(",\n \"completed\":");
        b.Bool(s.completed);
        b.Raw(",\n \"winningTeam\":");
        b.IntVal(s.winningTeam);

        if (!s.streamsFile.empty()) {
            b.Raw(",\n \"streams\":");
            b.Str(s.streamsFile);
        }

        WriteTeamScores(b, s);
        WritePoints(b, s);
        WriteTimeline(b, s);
        WriteKillLog(b, s);
        WriteUltimates(b, s);
        WriteWalked(b, s);

        b.Raw(",\n \"players\":[");
        bool first = true;
        for (const auto& [id, p] : s.players) {
            if (!first) b.Char(',');
            first = false;
            WritePlayer(b, s, id, p);
        }

        b.Raw("],\n \"pairs\":[");
        first = true;
        for (const auto& [key, pair] : s.pairs) {
            if (!first) b.Char(',');
            first = false;
            WritePair(b, key, pair);
        }

        b.Char(']');

        if (s.wholeMatch) {
            b.Raw(",\n ");
            b.Raw(WholeMatchKey);
        }

        b.Raw("\n}");
        return b.Finish();
    }

    std::string RosterJson(const Snapshot& s) {
        JsonBuilder b(256 + s.players.size() * 192);
        b.Raw("{\"session\":");
        b.IntVal(s.session);
        b.Raw(",\"map\":");
        b.Str(s.map);
        b.Raw(",\"gameSeconds\":");
        b.IntVal(s.gameSeconds);
        b.Raw(",\"lateStart\":");
        b.Bool(s.lateStart);
        b.Raw(",\"players\":[");

        bool first = true;
        for (const auto& [id, p] : s.players) {
            if (!first) b.Char(',');
            first = false;
            b.Char('{');
            WritePlayerHeader(b, id, p);
            b.Char('}');
        }

        b.Raw("]}");
        return b.Finish();
    }

    Saved Save(const Snapshot& snapshot, const fs::path& directory, bool lastTry) {
        try {
            if (directory.empty() || snapshot.saveFile.empty()) return Saved::Failed;
            if (snapshot.streamsFile.empty()) return SaveStatsAlone(snapshot, directory);

            // The recorder put the stats in as the match ended, so this only adds a result or a finding that came later.
            const auto state = StreamFile::PutSummary(directory / snapshot.streamsFile, ToJson(snapshot), static_cast<std::int64_t>(std::time(nullptr)));
            if (state == StreamFile::FileState::Live || state == StreamFile::FileState::Compact) return Saved::Done;
            if (state == StreamFile::FileState::Busy) return Saved::Later;
            if (state == StreamFile::FileState::Missing && !lastTry) return Saved::Later;
            return SaveStatsAlone(snapshot, directory);
        } catch (...) {
            return Saved::Failed;
        }
    }

    bool Load(const fs::path& path, Snapshot& snapshot, Contents contents) {
        try {
            if (HoldsStream(path)) return LoadStreamFile(path, snapshot, contents);

            std::string text;
            const bool read = contents == Contents::Summary ? ReadBeforeRecording(path, text) : FileUtil::ReadWholeText(path, text, MaximumFileSize);
            if (!read || !FromJson(std::move(text), snapshot, contents)) return false;

            if (contents == Contents::Everything && !snapshot.streamsFile.empty()) {
                StreamFile::Contents file;
                // Missing or cut short, the match still opens with whatever movement can be read.
                if (StreamFile::Read(path.parent_path() / snapshot.streamsFile, file) && file.valid) TakeStreams(snapshot, file);
            }
            return true;
        } catch (...) {
            return false;
        }
    }

    bool Remove(const fs::path& path, const std::string& streamsFile) {
        std::error_code error;
        fs::remove(path, error);
        if (error) return false;
        if (!streamsFile.empty()) fs::remove(path.parent_path() / streamsFile, error);
        return true;
    }

    bool FromSummary(std::string json, Snapshot& snapshot) {
        return json.size() <= MaximumFileSize && FromJson(std::move(json), snapshot, Contents::Summary);
    }

    std::vector<fs::path> List(const fs::path& directory) {
        try {
            auto result = ListJsonSaves(directory);
            const auto named = NamedStreamFiles(result);
            for (auto& path : ListSaves(directory)) {
                if (!named.contains(path.filename())) result.push_back(std::move(path));
            }
            // File names start with a local time, of the match's start or in a JSON's of its end, so name order is time order.
            std::sort(result.begin(), result.end(), [](const fs::path& a, const fs::path& b) { return a.filename().native() > b.filename().native(); });
            return result;
        } catch (...) {
            return {};
        }
    }

    std::vector<fs::path> ListStreamFiles(const fs::path& directory) {
        return ListMatchingFiles(directory, [](const fs::directory_entry& entry, std::error_code&) {
            const auto path = entry.path();
            const auto name = path.filename().wstring();
            return HoldsStream(path) || name.ends_with(L".wls.tmp") || name.find(L".wls.tmp.") != std::wstring::npos;
        });
    }

    Kept Measure(const fs::path& directory) {
        Kept kept;
        std::error_code error;
        const auto sizeOf = [&error](const fs::path& path) -> std::uint64_t {
            const auto size = fs::file_size(path, error);
            return error ? 0 : size;
        };

        const auto saves = ListJsonSaves(directory);
        const auto named = NamedStreamFiles(saves);
        for (const auto& path : saves) {
            ++kept.matches;
            kept.statsBytes += sizeOf(path);
        }
        for (const auto& path : ListStreamFiles(directory)) {
            const std::uint64_t size = sizeOf(path);
            StreamFile::Outline outline;
            const bool alone = HoldsStream(path) && !named.contains(path.filename());
            const auto state = StreamFile::Peek(path);
            if (alone && state == StreamFile::FileState::Newer) {
                ++kept.matches;
                kept.statsBytes += size;
                continue;
            }
            if (!alone || !StreamFile::ReadOutline(path, outline) || outline.summary.empty()) {
                ++kept.recordings;
                kept.recordingBytes += size;
                continue;
            }
            if (state == StreamFile::FileState::Busy) continue;

            ++kept.matches;
            kept.recordings += outline.recordBytes > 0;
            kept.recordingBytes += outline.recordBytes;
            kept.statsBytes += size - (std::min)(size, outline.recordBytes);
        }
        return kept;
    }

    std::size_t RemoveRecordings(const fs::path& directory) {
        const auto named = NamedStreamFiles(ListJsonSaves(directory));
        std::size_t left = 0;
        for (const auto& path : ListStreamFiles(directory)) {
            const auto state = StreamFile::Peek(path);
            const bool alone = HoldsStream(path) && !named.contains(path.filename());
            // A later build's file holds its match's stats too, and only that build can take them apart.
            if (state == StreamFile::FileState::Busy || (alone && state == StreamFile::FileState::Newer)) continue;

            StreamFile::Outline outline;
            if (alone && StreamFile::ReadOutline(path, outline) && !outline.summary.empty()) {
                if (outline.recordBytes && !StreamFile::DropRecords(path)) ++left;
                continue;
            }
            std::error_code error;
            fs::remove(path, error);
            if (error) ++left;
        }
        return left;
    }

    std::size_t RemoveMatches(const fs::path& directory) {
        std::size_t left = 0;
        auto files = ListJsonSaves(directory);
        for (auto& path : ListStreamFiles(directory)) {
            if (StreamFile::Peek(path) != StreamFile::FileState::Busy) files.push_back(std::move(path));
        }
        for (const auto& path : files) {
            std::error_code error;
            fs::remove(path, error);
            if (error) ++left;
        }
        return left;
    }
} // namespace MatchLedger::Storage
