#include "Hud/MatchLedgerTitles.h"

#include <exception>
#include <map>
#include <mutex>
#include <string_view>
#include <utility>
#include "Assets/MatchLedgerGameFiles.h"
#include "Support/MatchLedgerUpkQuery.h"

namespace MatchLedger::Titles {
    namespace {

        using Json = nlohmann::json;

        // DATA_SET_VALID_VALUES IDs for item type Title and title qualities.
        constexpr int TitleType = 15494;
        constexpr int UncommonValue = 16728;
        constexpr int RareValue = 16729;
        constexpr int EpicValue = 16730;
        constexpr int LegendaryValue = 15280;

        std::mutex mutex;
        std::map<int, std::optional<Title>> read;

        // Unwraps the [rowIndex, fields] tuple from UpkQuery::RowWhere into the fields object.
        Json RowFields(const GameFiles::Call& call, const char* table, const char* key, int value, const char* doc = nullptr) {
            const Json row = UpkQuery::RowWhere(call, table, key, value, doc);
            if (row.is_array() && row.size() >= 2 && row[1].is_object()) return row[1];
            return row;
        }

        // Some titles are written as HTML: got the <font color="#99ff02">Mojo</font>.
        std::string WithoutTags(std::string_view text) {
            std::string plain;
            bool inTag = false;
            for (const char c : text) {
                if (c == '<') inTag = true;
                if (!inTag) plain += c;
                if (c == '>') inTag = false;
            }
            return plain;
        }

        std::optional<Title> Read(const GameFiles::Call& call, int item) {
            try {
                UpkQuery::OpenTables(call);

                const Json row = RowFields(call, "DATA_SET_ITEMS", "ITEM_ID", item);
                if (!row.is_object() || UpkQuery::IntOf(row, "ITEM_TYPE_VALUE_ID") != TitleType) return std::nullopt;

                const Json text = RowFields(call, "DATA_SET", "MSG_ID", UpkQuery::IntOf(row, "NAME_MSG_ID"), "INT");
                if (!text.is_object() || !text.contains("MESSAGE") || !text["MESSAGE"].is_string()) return std::nullopt;

                Title title{WithoutTags(text["MESSAGE"].get<std::string>())};
                switch (UpkQuery::IntOf(row, "QUALITY_VALUE_ID")) {
                    case UncommonValue:
                        title.quality = Quality::Uncommon;
                        break;
                    case RareValue:
                        title.quality = Quality::Rare;
                        break;
                    case EpicValue:
                        title.quality = Quality::Epic;
                        break;
                    case LegendaryValue:
                        title.quality = Quality::Legendary;
                        break;
                    default:
                        break;
                }
                return title;
            } catch (const std::exception&) {
                return std::nullopt;
            }
        }

    } // namespace

    void Request(int item) {
        if (item <= 0) return;
        {
            std::scoped_lock lock(mutex);
            if (!read.try_emplace(item).second) return;
        }

        GameFiles::Run([item](const GameFiles::Call& call) {
            auto title = Read(call, item);
            std::scoped_lock lock(mutex);
            read[item] = std::move(title);
        });
    }

    std::optional<Title> Get(int item) {
        std::scoped_lock lock(mutex);
        const auto found = read.find(item);
        return found == read.end() ? std::nullopt : found->second;
    }

} // namespace MatchLedger::Titles
