#include "Audio/MatchLedgerSoundBanks.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <fstream>
#include <map>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include "Audio/MatchLedgerSoundNames.h"
#include "Support/MatchLedgerText.h"
#include "Support/MatchLedgerUpkQuery.h"

namespace fs = std::filesystem;

namespace MatchLedger::SoundBanks {

    namespace {

        constexpr std::uint32_t Tag(const char (&text)[5]) {
            return static_cast<std::uint32_t>(text[0]) | (static_cast<std::uint32_t>(text[1]) << 8) | (static_cast<std::uint32_t>(text[2]) << 16) | (static_cast<std::uint32_t>(text[3]) << 24);
        }

        constexpr std::uint32_t HircEvent = 4;
        constexpr std::uint32_t LargestHierarchy = 64u << 20;

        template<class T>
        bool Get(std::span<const char> bytes, std::size_t at, T& out) {
            if (at > bytes.size() || bytes.size() - at < sizeof(T)) return false;
            std::memcpy(&out, bytes.data() + at, sizeof(T));
            return true;
        }

        bool ReadAt(std::ifstream& file, std::uint64_t at, char* to, std::size_t bytes) {
            file.clear();
            file.seekg(static_cast<std::streamoff>(at));
            return file.read(to, static_cast<std::streamsize>(bytes)) && file.gcount() == static_cast<std::streamsize>(bytes);
        }

        struct Header {
            char magic[4];
            std::uint32_t bytes;
        };

        struct BankEntry {
            std::uint32_t id;
            std::uint32_t blockSize;
            std::uint32_t fileSize;
            std::uint32_t startBlock;
            std::uint32_t language;
        };

        struct Chunk {
            std::uint32_t tag;
            std::uint32_t bytes;
        };

        static_assert(sizeof(Header) == 8 && sizeof(BankEntry) == 20 && sizeof(Chunk) == 8);

        void ReadEvents(std::ifstream& file, const BankEntry& bank, std::vector<std::uint32_t>& events) {
            const std::uint64_t start = std::uint64_t{bank.startBlock} * bank.blockSize;
            std::uint64_t at = 0;
            std::vector<char> hierarchy;

            while (at + sizeof(Chunk) <= bank.fileSize) {
                Chunk chunk{};
                if (!ReadAt(file, start + at, reinterpret_cast<char*>(&chunk), sizeof(chunk))) return;
                at += sizeof(chunk);
                if (chunk.tag != Tag("HIRC")) {
                    at += chunk.bytes;
                    continue;
                }

                if (chunk.bytes > LargestHierarchy || at + chunk.bytes > bank.fileSize) return;
                hierarchy.resize(chunk.bytes);
                if (!ReadAt(file, start + at, hierarchy.data(), hierarchy.size())) return;

                const std::span<const char> bytes(hierarchy);
                std::uint32_t count = 0;
                std::size_t object = sizeof(count);
                if (!Get(bytes, 0, count)) return;

                for (std::uint32_t i = 0; i < count; ++i) {
                    std::uint8_t type = 0;
                    std::uint32_t size = 0;
                    std::uint32_t id = 0;
                    if (!Get(bytes, object, type) || !Get(bytes, object + 1, size) || !Get(bytes, object + 5, id)) return;
                    if (type == HircEvent) events.push_back(id);
                    object += 5 + std::size_t{size};
                }
                return;
            }
        }

        void ReadPackage(const fs::path& path, std::vector<Bank>& banks, std::unordered_map<std::uint32_t, std::uint32_t>& byId, std::vector<std::pair<std::uint32_t, std::uint32_t>>& events) {
            std::ifstream file(path, std::ios::binary);
            Header header{};
            if (!file.read(reinterpret_cast<char*>(&header), sizeof(header)) || std::memcmp(header.magic, "AKPK", 4) != 0 || header.bytes > (1u << 20)) return;

            std::vector<char> tables(header.bytes);
            if (!file.read(tables.data(), static_cast<std::streamsize>(tables.size()))) return;

            const std::span<const char> bytes(tables);
            std::uint32_t version = 0;
            std::uint32_t languages = 0;
            std::uint32_t bankTable = 0;
            std::uint32_t streamTable = 0;
            std::uint32_t externalTable = 0;
            if (!Get(bytes, 0, version) || !Get(bytes, 4, languages) || !Get(bytes, 8, bankTable) || !Get(bytes, 12, streamTable)) return;

            // Packagers from 2016 onward include a fourth size field for the external-sources table.
            const bool fourTables = Get(bytes, 16, externalTable) && std::uint64_t{20} + languages + bankTable + streamTable + externalTable == header.bytes;
            const std::size_t sizes = fourTables ? 20 : 16;
            const std::size_t bankAt = sizes + languages;
            std::uint32_t count = 0;
            if (!Get(bytes, bankAt, count) || std::uint64_t{count} * sizeof(BankEntry) + sizeof(count) > bankTable) return;

            const std::wstring name = path.stem().wstring();
            std::vector<std::uint32_t> defined;
            for (std::uint32_t i = 0; i < count; ++i) {
                BankEntry entry{};
                if (!Get(bytes, bankAt + sizeof(count) + i * sizeof(BankEntry), entry)) return;
                // Only index banks loadable by the package's stem name.
                if (byId.contains(entry.id) || SoundCapture::NameId(name.c_str()) != entry.id) continue;

                defined.clear();
                ReadEvents(file, entry, defined);
                if (defined.empty()) continue;

                const auto index = static_cast<std::uint32_t>(banks.size());
                banks.push_back({name});
                byId.emplace(entry.id, index);
                for (const auto event : defined)
                    events.emplace_back(event, index);
            }
        }

        bool IsPackage(const fs::directory_entry& entry) {
            std::error_code error;
#ifdef _WIN32
            return entry.is_regular_file(error) && _wcsicmp(entry.path().extension().c_str(), L".pck") == 0;
#else
            return entry.is_regular_file(error) && Text::Lower(entry.path().extension().string()) == ".pck";
#endif
        }

        // Collects .pck files in the cooked folder and its immediate language subfolders.
        std::vector<fs::path> PackagesIn(const fs::path& cooked) {
            std::vector<fs::path> files;
            std::error_code error;
            for (fs::directory_iterator it(cooked, fs::directory_options::skip_permission_denied, error), end; !error && it != end; it.increment(error)) {
                if (IsPackage(*it)) {
                    files.push_back(it->path());
                    continue;
                }

                std::error_code inner;
                if (!it->is_directory(inner)) continue;
                for (fs::directory_iterator language(it->path(), fs::directory_options::skip_permission_denied, inner), last; !inner && language != last; language.increment(inner)) {
                    if (IsPackage(*language)) files.push_back(language->path());
                }
            }

            std::sort(files.begin(), files.end());
            return files;
        }

        // Each expands to "announcer_<voice>_<line>_play".
        constexpr const wchar_t* AnnouncerLines[] = {
            L"count_01",
            L"count_02",
            L"count_03",
            L"count_04",
            L"count_05",
            L"count_06",
            L"count_07",
            L"count_08",
            L"count_09",
            L"count_10",
            L"match_begin_a",
            L"match_begin_b",
            L"match_begin_c",
            L"match_begin_d",
            L"match_begin_e",
            L"match_begin_f",
            L"match_destroyed_enemygate",
            L"match_destroyed_gate",
            L"match_destroyed_teamgate",
            L"match_end_defeat",
            L"match_end_victory",
            L"match_objective",
            L"match_overtime",
            L"match_payload_arrived",
            L"match_payload_checkpoint",
            L"match_payload_enemy_arrived",
            L"match_payload_enemy_failed",
            L"match_payload_enemy_successful",
            L"match_payload_failed",
            L"match_payload_successful",
            L"match_point_spawn_a",
            L"match_point_spawn_b",
            L"match_point_spawn_c",
            L"match_point_spawn_d",
            L"match_point_spawn_spawned",
            L"match_role_attack",
            L"match_role_defend",
            L"match_siege_arrived",
            L"match_siege_destroyed",
            L"match_siege_enemy_arrived",
            L"match_siege_enemy_destroyed",
            L"match_start",
            L"match_start_prepare",
            L"match_underattack_base",
            L"match_underattack_base_enemyattacking",
            L"match_underattack_gate",
            L"match_underattack_gate_first",
            L"match_underattack_gate_second",
            L"match_underattack_vault",
            L"match_underattack_vault_nearlydestroyed",
            L"round_lost",
            L"round_won",
            L"success_defendpush",
            L"success_payloadpush",
            L"time_remaining_a",
            L"time_remaining_b",
            L"time_remaining_c",
            L"time_remaining_d",
        };

        constexpr const wchar_t* ObjectiveStings[] = {
            L"ui_ingame_alert_point_captured_1p_play", L"ui_ingame_alert_point_getting_captured_1p_play", L"ui_ingame_alert_roundend_1p_play", L"ui_ingame_alert_siege_destroyed_1p_play", L"ui_ingame_alert_gate_destroyed_1p_play", L"ui_ingame_alert_onslaught_matchalmostover_play",
        };

    } // namespace

    std::vector<std::uint32_t> EveryonesEvents(const fs::path& cooked) {
        std::vector<std::uint32_t> events;
        for (const wchar_t* sting : ObjectiveStings)
            events.push_back(SoundCapture::NameId(sting));

        constexpr std::wstring_view Marker = L"vox_announcer_";
        for (const auto& file : PackagesIn(cooked)) {
            std::wstring stem = file.stem().wstring();
            std::transform(stem.begin(), stem.end(), stem.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
            const auto at = stem.find(Marker);
            if (at == std::wstring::npos || at + Marker.size() >= stem.size()) continue;

            const std::wstring voice = stem.substr(at + Marker.size());
            for (const wchar_t* line : AnnouncerLines)
                events.push_back(SoundCapture::NameId((L"announcer_" + voice + L"_" + line + L"_play").c_str()));
        }

        std::sort(events.begin(), events.end());
        events.erase(std::unique(events.begin(), events.end()), events.end());
        return events;
    }

    namespace {

        // Script packages use compression flags GamePackage does not decode, so read defaults via UpkTool.
        nlohmann::json PropertiesOf(const GameFiles::Call& call, const std::string& object, const char* objectClass) {
            const auto found = UpkQuery::FindObjectSoft(call, object, objectClass);
            if (!found) return nlohmann::json::array();
            const auto reply = call("object.get", {{"path", found->package}, {"index", found->index}});
            call("package.close", {{"path", found->package}});
            return reply.error.empty() && reply.result.is_object() ? reply.result.value("properties", nlohmann::json::array()) : nlohmann::json::array();
        }

        // Object properties reference the AkEvent as "<Package>.<EventName>".
        std::uint32_t EventOf(const nlohmann::json& property) {
            const auto value = property.find("value");
            if (value == property.end() || !value->is_object()) return 0;
            const auto object = value->find("v");
            if (object == value->end() || !object->is_object()) return 0;
            const std::string name = Text::LastName(UpkQuery::TextOf(*object, "path"));
            return name.empty() ? 0 : SoundCapture::NameId(std::wstring(name.begin(), name.end()).c_str());
        }

        // The damage class of a device's first fire mode that names one, on the mode or else on its effect groups.
        int DamageClassOf(const GameFiles::Call& call, int device) {
            const auto row = UpkQuery::RowOf(call, "DATA_SET_DEVICES", "DEVICE_ID", device);
            if (!row.is_object()) return 0;
            for (const auto& mode : row.value("DATA_SET_DEVICE_MODES", nlohmann::json::array())) {
                if (const int own = UpkQuery::IntOf(mode, "DAMAGE_CLASS_RES_ID")) return own;
                for (const auto& entry : mode.value("DATA_SET_DEVICE_MODE_EFFECT_GROUPS", nlohmann::json::array())) {
                    const auto group = UpkQuery::RowOf(call, "DATA_SET_EFFECT_GROUPS", "EFFECT_GROUP_ID", UpkQuery::IntOf(entry, "EFFECT_GROUP_ID"));
                    if (const int named = group.is_object() ? UpkQuery::IntOf(group, "DAMAGE_CLASS_RES_ID") : 0) return named;
                }
            }
            return 0;
        }

    } // namespace

    ScreenSounds ReadScreenSounds(const GameFiles::Call& call) {
        ScreenSounds sounds;
        try {
            const std::array<std::uint32_t*, 4> markers{&sounds.hit, &sounds.damageOverTime, &sounds.shield, &sounds.headshot};
            for (const auto& property : PropertiesOf(call, "Default__UIHudCenter", "UIHudCenter")) {
                if (!property.is_object()) continue;
                const int index = UpkQuery::IntOf(property, "index", -1);
                if (index >= 0 && index < static_cast<int>(markers.size()) && UpkQuery::TextOf(property, "name") == "m_scHitMarker") *markers[static_cast<std::size_t>(index)] = EventOf(property);
            }

            for (const auto& property : PropertiesOf(call, "Default__UIHudCredits", "UIHudCredits")) {
                if (property.is_object() && UpkQuery::TextOf(property, "name") == "m_scKill") sounds.kill = EventOf(property);
            }
        } catch (const std::exception&) {
        }

        return sounds;
    }

    std::map<int, TakeHitSounds> ReadTakeHitSounds(const GameFiles::Call& call, std::span<const int> devices) {
        std::map<int, TakeHitSounds> byDevice;
        std::map<int, TakeHitSounds> byClass;
        try {
            UpkQuery::OpenTables(call);
            for (const int device : devices) {
                const int damageClass = DamageClassOf(call, device);
                auto known = byClass.find(damageClass);
                if (known == byClass.end()) {
                    TakeHitSounds sounds;
                    const std::string name = damageClass ? Text::LastName(UpkQuery::TextOf(UpkQuery::RowOf(call, "DATA_SET_RESOURCES", "RES_ID", damageClass), "NAME")) : std::string();
                    if (!name.empty()) {
                        for (const auto& property : PropertiesOf(call, "Default__" + name, name.c_str())) {
                            if (!property.is_object()) continue;
                            const std::string field = Text::Lower(UpkQuery::TextOf(property, "name"));
                            if (field == "m_takehitakevent") sounds.hit = EventOf(property);
                            if (field == "m_takeheadshotakevent") sounds.headshot = EventOf(property);
                        }
                    }
                    known = byClass.emplace(damageClass, sounds).first;
                }
                byDevice[device] = known->second;
            }
        } catch (const std::exception&) {
        }
        return byDevice;
    }

    std::uint32_t ReadTopPlayVoiceEvent(const GameFiles::Call& call, int profile, int skin, int voicePref) {
        using Json = nlohmann::json;

        // Matches ATgRepInfo_Player::r_eVoicePref (DATA_SET_VALID_VALUES group 1063) and
        // UIDataChampions::m_BotIdToVoicePackId (DATA_SET_LOOT_TABLES LOOT_TABLE_ID = 508).
        constexpr int VoicePrefSkin = 10815;
        constexpr int ChampionVoicePacksLootTable = 508;

        const auto voicePrefix = [&call](int resourceId) -> std::string {
            if (resourceId <= 0) return {};
            const Json resource = UpkQuery::RowWhere(call, "DATA_SET_RESOURCES", "RES_ID", resourceId);
            if (!resource.is_object()) return {};

            const std::string name = UpkQuery::TextOf(resource, "NAME");
            constexpr std::string_view Prefix = "ww_vgs_";
            if (name.size() <= Prefix.size() || !Text::Lower(name).starts_with(Prefix)) return {};
            return name.substr(Prefix.size());
        };

        const auto eventId = [](const std::string& voicePack) -> std::uint32_t {
            if (voicePack.empty()) return 0;
            std::wstring event(voicePack.begin(), voicePack.end());
            event += L"_TR_TopPlay_Play";
            return SoundCapture::NameId(event.c_str());
        };

        const auto baseVoiceEvent = [&](int botId) -> std::uint32_t {
            static std::mutex cacheLock;
            static bool loaded = false;
            static std::unordered_map<int, std::uint32_t> byProfile;

            {
                std::scoped_lock lock(cacheLock);
                if (loaded) {
                    const auto found = byProfile.find(botId);
                    return found == byProfile.end() ? 0 : found->second;
                }
            }

            std::unordered_map<int, std::uint32_t> built;
            const Json table = UpkQuery::RowOf(call, "DATA_SET_LOOT_TABLES", "LOOT_TABLE_ID", ChampionVoicePacksLootTable);
            if (table.is_object() && table.contains("DATA_SET_LOOT_TABLE_ITEMS") && table.at("DATA_SET_LOOT_TABLE_ITEMS").is_array()) {
                for (const auto& entry : table.at("DATA_SET_LOOT_TABLE_ITEMS")) {
                    const int itemId = UpkQuery::IntOf(entry, "ITEM_ID");
                    if (itemId <= 0) continue;

                    const Json item = UpkQuery::RowWhere(call, "DATA_SET_ITEMS", "ITEM_ID", itemId);
                    if (!item.is_object()) continue;

                    const int bot = UpkQuery::IntOf(item, "REF_BOT_ID");
                    const std::uint32_t id = eventId(voicePrefix(UpkQuery::IntOf(item, "PACKAGE_REF_RES_ID")));
                    if (bot > 0 && id) built[bot] = id;
                }
            }

            if (built.empty()) return 0;

            std::scoped_lock lock(cacheLock);
            if (!loaded) {
                byProfile = std::move(built);
                loaded = true;
            }
            const auto found = byProfile.find(botId);
            return found == byProfile.end() ? 0 : found->second;
        };

        try {
            UpkQuery::OpenTables(call);

            // Recordings from before voicePref was captured store 0 and default to Skin (the game's default).
            if (skin > 0 && (voicePref == 0 || voicePref == VoicePrefSkin)) {
                const Json skinRow = UpkQuery::RowWhere(call, "DATA_SET_SKINS", "ITEM_ID", skin);
                if (skinRow.is_object()) {
                    const std::uint32_t skinEvent = eventId(voicePrefix(UpkQuery::IntOf(skinRow, "PACKAGE_REF_RES_ID")));
                    if (skinEvent) return skinEvent;
                }
            }

            return profile > 0 ? baseVoiceEvent(profile) : 0;
        } catch (const std::exception&) {
            return 0;
        }
    }

    Index Index::Read(const fs::path& cooked) {
        Index index;
        const auto files = PackagesIn(cooked);
        std::unordered_map<std::uint32_t, std::uint32_t> byId;
        for (const auto& file : files)
            ReadPackage(file, index.banks_, byId, index.events_);

        std::sort(index.events_.begin(), index.events_.end());
        index.events_.erase(std::unique(index.events_.begin(), index.events_.end()), index.events_.end());
        return index;
    }

    std::vector<const Bank*> Index::BanksFor(std::span<const std::uint32_t> events) const {
        using Range = std::pair<std::vector<std::pair<std::uint32_t, std::uint32_t>>::const_iterator, std::vector<std::pair<std::uint32_t, std::uint32_t>>::const_iterator>;

        std::vector<std::uint32_t> wanted(events.begin(), events.end());
        std::sort(wanted.begin(), wanted.end());
        wanted.erase(std::unique(wanted.begin(), wanted.end()), wanted.end());

        std::vector<Range> holders;
        std::vector<std::uint32_t> cover(banks_.size());
        for (const auto event : wanted) {
            const auto range = std::equal_range(events_.begin(), events_.end(), std::pair<std::uint32_t, std::uint32_t>{event, 0}, [](const auto& a, const auto& b) { return a.first < b.first; });
            if (range.first == range.second) continue;
            holders.push_back(range);
            for (auto it = range.first; it != range.second; ++it)
                ++cover[it->second];
        }

        // Resolve events with fewer candidate banks first so shared banks are chosen once.
        std::stable_sort(holders.begin(), holders.end(), [](const Range& a, const Range& b) { return a.second - a.first < b.second - b.first; });

        std::vector<bool> chosen(banks_.size());
        std::vector<const Bank*> banks;
        for (const auto& [first, last] : holders) {
            if (std::any_of(first, last, [&chosen](const auto& holder) { return chosen[holder.second]; })) continue;
            const auto best = std::max_element(first, last, [&](const auto& a, const auto& b) {
                if (cover[a.second] != cover[b.second]) return cover[a.second] < cover[b.second];
                return banks_[a.second].name.size() > banks_[b.second].name.size();
            });
            chosen[best->second] = true;
            banks.push_back(&banks_[best->second]);
        }

        return banks;
    }

} // namespace MatchLedger::SoundBanks
