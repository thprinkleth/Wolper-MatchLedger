#include "Ui/MatchLedgerUiCommon.h"

#ifdef _WIN32
#include <windows.h>

#include <shellapi.h>
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "FightView/MatchLedgerFightView.h"
#include "Hud/MatchLedgerHudArt.h"
#include "Product/MatchLedgerRuntime.h"
#include "Storage/MatchLedgerStorage.h"
#include "Support/MatchLedgerText.h"
#include "src/Game/LoadoutCatalogue.h"
#include "src/State/StreamerMode.h"

namespace MatchLedger::Ui::Detail {

    namespace {
        constexpr std::size_t NoRow = static_cast<std::size_t>(-1);
        constexpr float DeleteHoldSeconds = 0.5f;

        // One line of History's list: a saved match, or the day the matches under it were played.
        struct ListedItem {
            std::size_t row = NoRow;
            std::string day;
            float top = 0;
            float height = 0;
            // The other player the filter or the search found in this match, as an index into its players.
            std::size_t player = NoRow;
            // A day's wins and losses among the matches listed under it.
            int wins = 0;
            int losses = 0;
            // The map's picture (HudArt::MapPictureOf), or -1.
            int picture = -1;
        };

        // What Your record narrows History to when one of its rows is clicked: the matches you played as a
        // champion, on a map or with a player.
        enum class FilterKind {
            None,
            Champion,
            Map,
            Player,
        };

        struct MatchFilter {
            FilterKind kind = FilterKind::None;
            std::string name; // The champion, the map as shown, or the player's name.
            int playerId = 0;

            bool operator==(const MatchFilter&) const = default;
        };

        MatchFilter matchFilter;

        // Your numbers in a match, as the columns History's rows end in and sort by.
        struct MatchFigure {
            const char* title;
            const char* help;
            float fonts; // Its width in font sizes.
            double (*value)(const Archive::MatchRow&);
        };

        // The scoreboard's figures in its order. A narrow list drops them from the end, down to FiguresKept.
        constexpr MatchFigure MatchFigures[] = {
            {"K / D / A", "Sorts by kills and assists per death", 5.5f, [](const Archive::MatchRow& row) { return static_cast<double>(row.kills + row.assists) / (std::max)(1, row.deaths); }},
            {"Damage", nullptr, 5, [](const Archive::MatchRow& row) { return static_cast<double>(row.damage); }},
            {"Taken", "Damage taken", 5, [](const Archive::MatchRow& row) { return static_cast<double>(row.damageTaken); }},
            {"Healing", nullptr, 5, [](const Archive::MatchRow& row) { return static_cast<double>(row.healing); }},
            {"Shielding", nullptr, 5, [](const Archive::MatchRow& row) { return static_cast<double>(row.shielding); }},
            {"Objective", "Objective time", 5, [](const Archive::MatchRow& row) { return static_cast<double>(row.objective); }},
        };
        constexpr std::size_t MatchFigureCount = std::size(MatchFigures);
        constexpr std::size_t FiguresKept = 2;

        // The figure the matches are sorted by, or null while they are listed by date.
        const MatchFigure* SortedFigure(int sort) {
            return sort > 0 && sort <= static_cast<int>(MatchFigureCount) ? &MatchFigures[static_cast<std::size_t>(sort - 1)] : nullptr;
        }

        // The saved matches that pass the filter and the search in the order asked for, kept until any of those or the
        // saved matches change.
        struct MatchList {
            std::shared_ptr<const Archive::Summary> from;
            MatchFilter filter;
            std::string needle;
            bool unfinished = false;
            int sort = 0;
            bool ascending = false;
            std::size_t deleted = 0;
            float rowHeight = 0;
            std::vector<ListedItem> items;
            std::size_t matches = 0;
            float height = 0;
            // A new search or order starts at the top of what it found.
            bool atTop = false;
        };

        MatchList matchList;
        // A deleted match leaves the list at once; the summary follows a moment later.
        std::vector<fs::path> deletedMatches;

        bool LocalDay(std::int64_t unix, std::tm& day) {
            const auto time = static_cast<std::time_t>(unix);
            if (unix <= 0) return false;
#ifdef _WIN32
            return localtime_s(&day, &time) == 0;
#else
            return localtime_r(&time, &day) != nullptr;
#endif
        }

        std::string DayLabel(std::int64_t unix) {
            std::tm day{};
            if (!LocalDay(unix, day)) return "Date unknown";
            const auto now = static_cast<std::int64_t>(std::time(nullptr));
            std::tm today{};
            std::tm yesterday{};
            if (LocalDay(now, today) && today.tm_year == day.tm_year && today.tm_yday == day.tm_yday) return "Today";
            if (LocalDay(now - 86400, yesterday) && yesterday.tm_year == day.tm_year && yesterday.tm_yday == day.tm_yday) return "Yesterday";
            char buffer[64];
            return std::strftime(buffer, sizeof(buffer), today.tm_year == day.tm_year ? "%A, %d %B" : "%A, %d %B %Y", &day) ? buffer : "Date unknown";
        }

        // The day as a row has room for it, or empty where it is unknown.
        std::string ShortDay(std::int64_t unix) {
            std::tm day{};
            if (!LocalDay(unix, day)) return {};
            std::tm today{};
            const bool thisYear = LocalDay(static_cast<std::int64_t>(std::time(nullptr)), today) && today.tm_year == day.tm_year;
            char buffer[32];
            return std::strftime(buffer, sizeof(buffer), thisYear ? "%d %b" : "%d %b %Y", &day) ? buffer : std::string{};
        }

        std::string ClockTime(std::int64_t unix) {
            std::tm day{};
            char buffer[16];
            return LocalDay(unix, day) && std::strftime(buffer, sizeof(buffer), "%H:%M", &day) ? buffer : std::string{};
        }

        // Whether the match is one the filter keeps; a player filter also gives where that player is in it.
        bool PassesFilter(const Archive::MatchRow& row, std::size_t& player) {
            switch (matchFilter.kind) {
                case FilterKind::Champion:
                    return row.champion == matchFilter.name;
                case FilterKind::Map:
                    return DisplayMapName(row.map) == matchFilter.name;
                case FilterKind::Player: {
                    const auto found = std::find_if(row.players.begin(), row.players.end(), [](const Archive::RowPlayer& other) { return other.id == matchFilter.playerId; });
                    if (found == row.players.end()) return false;
                    player = static_cast<std::size_t>(found - row.players.begin());
                    return true;
                }
                case FilterKind::None:
                    break;
            }
            return true;
        }

        std::string FilterLabel() {
            switch (matchFilter.kind) {
                case FilterKind::Champion:
                    return "As " + matchFilter.name;
                case FilterKind::Map:
                    return "On " + matchFilter.name;
                case FilterKind::Player:
                    return "With " + StreamerMode::PlayerName(matchFilter.name);
                case FilterKind::None:
                    break;
            }
            return {};
        }

        // Every word of the search must be in the match's map, date, champion, result or ID, or in the name or
        // ID of someone who played in it. `player` becomes the first such player where it names none yet.
        bool Matches(const Archive::MatchRow& row, const std::string& needle, std::size_t& player) {
            if (needle.empty()) return true;
            std::string text = Text::Lower(DisplayMapName(row.map) + " " + Date(row.finishedAt) + " " + row.champion + " " + ResultLabel(row.result));
            if (row.matchId) text += " " + std::to_string(row.matchId);
            std::size_t from = 0;
            while (from < needle.size()) {
                const std::size_t end = (std::min)(needle.find(' ', from), needle.size());
                const std::string word = needle.substr(from, end - from);
                from = end + 1;
                if (word.empty() || text.find(word) != std::string::npos) continue;

                const auto found = std::find_if(row.players.begin(), row.players.end(), [&word](const Archive::RowPlayer& other) { return other.search.find(word) != std::string::npos; });
                if (found == row.players.end()) return false;
                if (player == NoRow) player = static_cast<std::size_t>(found - row.players.begin());
            }
            return true;
        }

        void BuildMatchList(float rowHeight, float dayHeight) {
            const std::string needle = Text::Lower(std::string_view(matchSearch));
            if (matchList.from == archive && matchList.filter == matchFilter && matchList.needle == needle && matchList.unfinished == showUnfinished && matchList.sort == historySort && matchList.ascending == historyAscending && matchList.deleted == deletedMatches.size() && matchList.rowHeight == rowHeight) return;

            const auto& rows = archive->matches;
            if (matchList.from != archive) {
                std::erase_if(deletedMatches, [&rows](const fs::path& path) { return std::none_of(rows.begin(), rows.end(), [&path](const Archive::MatchRow& row) { return row.path == path; }); });
            }
            const bool searched = matchList.filter != matchFilter || matchList.needle != needle || matchList.unfinished != showUnfinished || matchList.sort != historySort || matchList.ascending != historyAscending;
            matchList = {archive, matchFilter, needle, showUnfinished, historySort, historyAscending, deletedMatches.size(), rowHeight, {}, 0, 0, searched};

            struct Found {
                std::size_t row;
                std::size_t player;
            };
            std::vector<Found> found;
            for (std::size_t index = 0; index < rows.size(); ++index) {
                const auto& row = rows[index];
                if (!showUnfinished && row.result == Result::Unknown) continue;
                if (std::find(deletedMatches.begin(), deletedMatches.end(), row.path) != deletedMatches.end()) continue;
                std::size_t player = NoRow;
                if (PassesFilter(row, player) && Matches(row, needle, player)) found.push_back({index, player});
            }

            // The saved matches come newest first, and those level on a figure stay so. A match watched without
            // playing has no figures and goes last.
            const MatchFigure* figure = SortedFigure(historySort);
            if (figure) {
                std::stable_sort(found.begin(), found.end(), [&rows, figure](const Found& a, const Found& b) {
                    const Archive::MatchRow& left = rows[a.row];
                    const Archive::MatchRow& right = rows[b.row];
                    if (left.champion.empty() || right.champion.empty()) return !left.champion.empty() && right.champion.empty();
                    const double leftValue = figure->value(left);
                    const double rightValue = figure->value(right);
                    return historyAscending ? leftValue < rightValue : leftValue > rightValue;
                });
            } else if (historyAscending) {
                std::reverse(found.begin(), found.end());
            }

            std::string day;
            std::size_t dayItem = NoRow;
            std::vector<int> pictures;
            for (const Found& match : found) {
                const auto& row = rows[match.row];
                // Days head the matches only while they are in the order they were played.
                if (!figure) {
                    if (std::string label = DayLabel(row.finishedAt); label != day) {
                        day = label;
                        dayItem = matchList.items.size();
                        matchList.items.push_back({NoRow, std::move(label), matchList.height, dayHeight});
                        matchList.height += dayHeight;
                    }
                    matchList.items[dayItem].wins += row.result == Result::Win;
                    matchList.items[dayItem].losses += row.result == Result::Loss;
                }
                const int picture = HudArt::MapPictureOf(row.map);
                if (picture >= 0 && std::find(pictures.begin(), pictures.end(), picture) == pictures.end()) pictures.push_back(picture);
                matchList.items.push_back({match.row, {}, matchList.height, rowHeight, match.player, 0, 0, picture});
                matchList.height += rowHeight;
                ++matchList.matches;
            }
            HudArt::RequestMapPictures(pictures);
        }

        // Shows a saved match from its summary; its movement follows once the worker has read it. A followed match has no
        // path: it comes whole and is replaced as it grows.
        void ShowSaved(const fs::path& path, std::shared_ptr<const Snapshot> summary, Page target) {
            FightView::ReleaseMatch();
            StopWatching();
            fightCameraFor = {-1, 0};
            if (!path.empty()) Archive::Open(path);
            archived = std::move(summary);
            archivedPath = path;
            shownMatch = archived.get();
            fightPlaying = false;
            wholeMatchOpenedFor.reset();
            SelectDefault(*archived);
            page = target;
        }

        void OpenSaved(const Archive::MatchRow& row, Page target) {
            if (archived && archivedPath == row.path) {
                page = target;
                return;
            }
            auto summary = std::make_shared<Snapshot>();
            if (Storage::Load(row.path, *summary, Storage::Contents::Summary)) ShowSaved(row.path, std::move(summary), target);
        }

    } // namespace

    void ShowLive(const std::shared_ptr<const Snapshot>& live) {
        if (archived) FightView::ReleaseMatch();
        StopWatching();
        fightCameraFor = {-1, 0};
        archived.reset();
        archivedPath.clear();
        fightPlaying = false;
        wholeMatchOpenedFor.reset();
        const Snapshot* s = live && !live->players.empty() ? live.get() : nullptr;
        shownMatch = s;
        if (s) SelectDefault(*s);
    }

    void TakeOpenedMatch() {
        const auto opened = Archive::TakeOpened();
        if (opened && opened->snapshot && archived && archivedPath == opened->path) archived = opened->snapshot;
    }

    const Archive::MatchRow* NeighbourMatch(int step) {
        if (!archive || !archive->loaded) return nullptr;
        const auto& rows = archive->matches;
        const Snapshot* shown = archived ? archived.get() : liveMatch.get();
        const auto current = std::find_if(rows.begin(), rows.end(), [shown](const Archive::MatchRow& row) {
            if (archived) return !archivedPath.empty() && row.path == archivedPath;
            return shown && shown->matchId != 0 && row.matchId == shown->matchId;
        });
        // A match not saved yet is newer than every saved one.
        const std::ptrdiff_t index = current != rows.end() ? current - rows.begin() + step : step > 0 ? step - 1 : -1;
        if (archived && current == rows.end()) return nullptr;
        return index >= 0 && index < static_cast<std::ptrdiff_t>(rows.size()) ? &rows[static_cast<std::size_t>(index)] : nullptr;
    }

    void OpenNeighbourMatch(int step) {
        if (const Archive::MatchRow* row = NeighbourMatch(step)) OpenSaved(*row, static_cast<Page>(page));
    }

    namespace {
        void DeleteMatch(const Archive::MatchRow& row) {
            if (!Storage::Remove(row.path, row.streamsFile)) return;
            if (archived && archivedPath == row.path) ShowLive(liveMatch);
            deletedMatches.push_back(row.path);
            Archive::Refresh();
        }

        void OpenFolder() {
            const auto directory = Storage::Directory();
            if (directory.empty()) return;
            std::error_code error;
            fs::create_directories(directory, error);
#ifdef _WIN32
            if (!error) ShellExecuteW(nullptr, L"open", directory.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#endif
        }

        constexpr std::size_t TrendMatches = 25;

        void EmptyLine(float width, const char* text) {
            TextAt(ImGui::GetCursorScreenPos(), width, text, Palette::TextMuted, false, 0.88f);
            ImGui::Dummy({width, ImGui::GetTextLineHeight()});
        }

        void RecordCard() {
            const auto& summary = *archive;
            const int played = summary.wins + summary.losses;
            const float font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight(), height = std::round(font * 4.6f);
            // The card keeps its height whether or not there is a record yet, so
            // the lists below never move.
            if (UiWidgets::BeginCard("record", {0, height + Metrics::CardPadding * 2}, 0, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
                const float inner = ImGui::GetContentRegionAvail().x;
                if (!played) {
                    EmptyLine(inner, "Your record and your damage per minute show once a match has a result.");
                    UiWidgets::EndCard();
                    return;
                }
                const auto at = ImGui::GetCursorScreenPos();
                auto* draw = ImGui::GetWindowDrawList();
                const float alpha = ImGui::GetStyle().Alpha;
                const std::string record = std::to_string(summary.wins) + " : " + std::to_string(summary.losses);
                const float leftWidth = (std::max)(TextWidth(record, true, 2) + 4, font * 11.5f);
                TextAt({at.x, at.y}, leftWidth, record, Palette::Text, true, 2);
                const float winRatio = static_cast<float>(summary.wins) / static_cast<float>(played);
                const float barY = at.y + font * 2.55f, winBarW = (std::min)(leftWidth - font * 1.2f, font * 9.5f);
                draw->AddRectFilled({at.x, barY}, {at.x + winBarW, barY + 4}, UiColor::ScaleAlpha(EnemyColor, alpha * 0.75f), 2);
                if (winRatio > 0) draw->AddRectFilled({at.x, barY}, {at.x + winBarW * winRatio, barY + 4}, UiColor::ScaleAlpha(AllyColor, alpha), 2);
                TextAt({at.x, at.y + font * 3.1f}, leftWidth, Percent(100.0 * winRatio) + " of " + Counted(static_cast<std::uint64_t>(played), "match", "matches") + " won", Palette::TextMuted, false, 0.88f);

                const float chartX = at.x + leftWidth + font * 1.5f, chartWidth = at.x + inner - chartX;
                TextAt({chartX, at.y}, chartWidth * 0.7f, "Your damage per minute, last " + std::to_string(summary.trend.size()) + " matches", Palette::TextMuted, false, 0.85f);
                float legendX = chartX + chartWidth;
                for (const auto& [name, color] : {std::pair{"Loss", EnemyColor}, std::pair{"Win", AllyColor}}) {
                    const float nameWidth = TextWidth(name, false, 0.85f) + 2;
                    legendX -= nameWidth;
                    TextAt({legendX, at.y}, nameWidth, name, Palette::TextMuted, false, 0.85f);
                    legendX -= 11;
                    draw->AddCircleFilled({legendX + 3, at.y + line * 0.5f}, 3.5f, UiColor::ScaleAlpha(color, alpha));
                    legendX -= 10;
                }
                double top = 1, sumDpm = 0;
                for (const auto& bar : summary.trend) {
                    top = (std::max)(top, bar.damagePerMinute);
                    sumDpm += bar.damagePerMinute;
                }
                const double avgDpm = summary.trend.empty() ? 0 : sumDpm / static_cast<double>(summary.trend.size());
                const float chartTop = at.y + line + 5, chartHeight = height - line - 5;
                const float padX = 8.0f, padY = 6.0f;
                draw->AddRectFilled({chartX, chartTop}, {chartX + chartWidth, chartTop + chartHeight}, UiColor::ScaleAlpha(Palette::WindowBg, alpha), Metrics::ControlRounding);
                draw->AddLine({chartX + padX, chartTop + chartHeight * 0.5f}, {chartX + chartWidth - padX, chartTop + chartHeight * 0.5f}, UiColor::ScaleAlpha(Palette::Divider, alpha * 0.6f));
                const float innerW = (std::max)(1.0f, chartWidth - padX * 2), innerH = (std::max)(4.0f, chartHeight - padY * 2);
                const float gap = 4, barWidth = (innerW - gap * static_cast<float>(TrendMatches - 1)) / static_cast<float>(TrendMatches);
                const auto& io = ImGui::GetIO();
                const bool cardHovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
                for (std::size_t i = 0; i < summary.trend.size(); ++i) {
                    const auto& bar = summary.trend[i];
                    const float x = chartX + padX + static_cast<float>(i) * (barWidth + gap);
                    const bool hovered = cardHovered && io.MousePos.x >= x - 1 && io.MousePos.x <= x + barWidth + 1 && io.MousePos.y >= chartTop && io.MousePos.y <= chartTop + chartHeight;
                    if (hovered) draw->AddRectFilled({x - 1, chartTop + 2}, {x + barWidth + 1, chartTop + chartHeight - 2}, UiColor::ScaleAlpha(Palette::Fill, alpha), 3);
                    const float barHeight = (std::max)(3.0f, innerH * static_cast<float>(bar.damagePerMinute / top));
                    draw->AddRectFilled({x, chartTop + chartHeight - padY - barHeight}, {x + barWidth, chartTop + chartHeight - padY}, UiColor::ScaleAlpha(bar.won ? AllyColor : EnemyColor, alpha * (hovered ? 1.0f : 0.85f)), 2);
                    HoverTooltip({x - 1, chartTop}, {barWidth + 2, chartHeight}, Number(bar.damagePerMinute) + " per minute, " + (bar.won ? "win" : "loss"));
                }
                if (avgDpm > 0) {
                    const float avgY = chartTop + chartHeight - padY - innerH * static_cast<float>(avgDpm / top);
                    draw->AddLine({chartX + padX, avgY}, {chartX + chartWidth - padX, avgY}, UiColor::ScaleAlpha(Palette::TextFaint, alpha * 0.75f));
                    const std::string avgLabel = "Avg " + Number(avgDpm);
                    RightText(chartX + chartWidth - padX, (std::max)(chartTop + 2, avgY - line * 0.78f - 1), avgLabel, Palette::TextMuted, false, 0.76f);
                }
                ImGui::Dummy({inner, height});
            }
            UiWidgets::EndCard();
        }

        // Your record's three lists side by side, each sortable by any of its columns but the damage bars.
        enum RecordKind : int {
            ChampionRecords,
            PlayerRecords,
            MapRecords,
            RecordKinds,
        };

        constexpr const char* RecordTitles[] = {"Champions", "Players", "Maps"};
        constexpr const char* RecordCardIds[] = {"recordChampions", "recordPlayers", "recordMaps"};

        struct RecordColumn {
            const char* title;
            float fonts; // Its width in font sizes; 0 takes the room the others leave.
            bool sortable = true;
            const char* help = nullptr;
            // When the lists are too narrow for their names, columns leave in this order; 0 always stays. Only a
            // list's last column may leave, as the rows draw their cells by position.
            int leaves = 0;
        };

        constexpr int RecordDropLevels = 2;
        // The room each list's names want, portrait included: champion names are short, players' and maps' long.
        constexpr std::array<float, RecordKinds> NameColumnFonts{7.5f, 9, 8.5f};

        constexpr RecordColumn ChampionColumns[] = {
            {"Champion", 0}, {"Games", 3.5f}, {"Win rate", 6}, {"KDA", 3.5f, true, "Kills and assists per death"}, {"Damage / min", 7, true, "Damage per minute"}, {"Damage by ability", 8, false, nullptr, 1},
        };
        constexpr RecordColumn PlayerColumns[] = {
            {"Player", 0}, {"Games", 3.5f}, {"With", 6, true, "Your wins and losses on their team"}, {"Against", 6, true, "Your wins and losses against them"}, {"K : D", 4, true, "Your kills on them and your deaths to them"}, {"Flagged", 5, true, "Matches the cheat check flagged them in", 2},
        };
        constexpr RecordColumn MapColumns[] = {{"Map", 0}, {"Games", 3.5f}, {"Win rate", 6}};

        std::vector<RecordColumn> RecordColumns(int kind, int dropped) {
            const std::span<const RecordColumn> all = kind == PlayerRecords ? std::span<const RecordColumn>(PlayerColumns) : kind == MapRecords ? std::span<const RecordColumn>(MapColumns) : std::span<const RecordColumn>(ChampionColumns);
            std::vector<RecordColumn> columns;
            for (const RecordColumn& column : all)
                if (column.leaves == 0 || column.leaves > dropped) columns.push_back(column);
            return columns;
        }

        // The width a list's figures take, the names left out.
        float RecordFiguresWidth(int kind, int dropped, float gap) {
            float width = 0;
            for (const RecordColumn& column : RecordColumns(kind, dropped))
                width += column.fonts > 0 ? column.fonts * ImGui::GetFontSize() + gap : 0.0f;
            return width;
        }

        double Share(int wins, int losses) {
            return wins + losses > 0 ? static_cast<double>(wins) / (wins + losses) : -1.0;
        }

        double Kda(const Archive::ChampionRecord& record) {
            return static_cast<double>(record.kills + record.assists) / static_cast<double>((std::max)(std::int64_t{1}, record.deaths));
        }

        double PerMinute(const Archive::ChampionRecord& record) {
            return record.seconds > 0 ? static_cast<double>(record.damage) * 60.0 / record.seconds : 0.0;
        }

        // Ties by games, then by name, so equal rows keep a steady order.
        template<typename Row>
        bool Before(double a, double b, bool ascending, const Row& left, const Row& right, const std::string& leftName, const std::string& rightName) {
            if (a != b) return ascending ? a < b : a > b;
            if (left.games != right.games) return left.games > right.games;
            return Text::Lower(leftName) < Text::Lower(rightName);
        }

        bool NameBefore(const std::string& a, const std::string& b, bool ascending) {
            return ascending ? Text::Lower(a) < Text::Lower(b) : Text::Lower(a) > Text::Lower(b);
        }

        // The lists as sorted, kept until the saved matches or a sort change.
        struct RecordRows {
            const Archive::Summary* from = nullptr;
            std::array<int, RecordKinds> sort{-1, -1, -1};
            std::array<bool, RecordKinds> ascending{};
            std::vector<const Archive::ChampionRecord*> champions;
            std::vector<const Archive::MetPlayer*> players;
            std::vector<Archive::WinRecord> maps;
        };

        RecordRows recordRows;

        void SortRecordRows() {
            if (recordRows.from == archive.get() && recordRows.sort == recordSort && recordRows.ascending == recordAscending) return;
            recordRows = {archive.get(), recordSort, recordAscending, {}, {}, {}};

            for (const auto& record : archive->champions)
                recordRows.champions.push_back(&record);
            const int championSort = recordSort[ChampionRecords];
            const bool championsUp = recordAscending[ChampionRecords];
            std::stable_sort(recordRows.champions.begin(), recordRows.champions.end(), [&](const Archive::ChampionRecord* a, const Archive::ChampionRecord* b) {
                if (championSort == 0) return NameBefore(a->champion, b->champion, championsUp);
                const auto value = [championSort](const Archive::ChampionRecord& r) { return championSort == 1 ? r.games : championSort == 2 ? Share(r.wins, r.losses) : championSort == 3 ? Kda(r) : PerMinute(r); };
                return Before(value(*a), value(*b), championsUp, *a, *b, a->champion, b->champion);
            });

            for (const auto& [id, person] : archive->met)
                if (person.games > 1) recordRows.players.push_back(&person);
            const int playerSort = recordSort[PlayerRecords];
            const bool playersUp = recordAscending[PlayerRecords];
            std::stable_sort(recordRows.players.begin(), recordRows.players.end(), [&](const Archive::MetPlayer* a, const Archive::MetPlayer* b) {
                if (playerSort == 0) return NameBefore(a->name, b->name, playersUp);
                const auto value = [playerSort](const Archive::MetPlayer& m) {
                    if (playerSort == 1) return static_cast<double>(m.games);
                    if (playerSort == 2) return Share(m.winsWith, m.lossesWith);
                    if (playerSort == 3) return Share(m.winsAgainst, m.lossesAgainst);
                    if (playerSort == 4) return static_cast<double>(m.killsOn) / static_cast<double>((std::max)(std::uint64_t{1}, m.deathsTo));
                    return static_cast<double>(m.flagged);
                };
                return Before(value(*a), value(*b), playersUp, *a, *b, a->name, b->name);
            });

            // A reworked map has its own internal name but reads as the same place.
            for (const auto& record : archive->maps) {
                const std::string name = DisplayMapName(record.name);
                const auto same = std::find_if(recordRows.maps.begin(), recordRows.maps.end(), [&name](const Archive::WinRecord& entry) { return entry.name == name; });
                if (same == recordRows.maps.end()) {
                    recordRows.maps.push_back({name, record.wins, record.losses});
                } else {
                    same->wins += record.wins;
                    same->losses += record.losses;
                }
            }
            const int mapSort = recordSort[MapRecords];
            const bool mapsUp = recordAscending[MapRecords];
            std::stable_sort(recordRows.maps.begin(), recordRows.maps.end(), [&](const Archive::WinRecord& a, const Archive::WinRecord& b) {
                if (mapSort == 0) return NameBefore(a.name, b.name, mapsUp);
                const double left = mapSort == 1 ? a.wins + a.losses : Share(a.wins, a.losses);
                const double right = mapSort == 1 ? b.wins + b.losses : Share(b.wins, b.losses);
                if (left != right) return mapsUp ? left < right : left > right;
                return a.wins + a.losses > b.wins + b.losses;
            });
        }

        // Where each column starts, from the list's left edge. On a wide list the figures spread out rather than
        // leave a gap after the names, and the first column takes what they leave; on a narrow one the names give
        // way before the figures.
        std::vector<float> ColumnLefts(std::span<const RecordColumn> columns, float width, float gap) {
            const float font = ImGui::GetFontSize();
            float fixed = 0;
            for (const RecordColumn& column : columns)
                fixed += column.fonts > 0 ? column.fonts * font + gap : 0.0f;
            const float stretch = fixed > 0 ? std::clamp((width - font * 16) / fixed, 1.0f, 1.8f) : 1.0f;
            const float first = (std::max)(font * 4, width - fixed * stretch);
            std::vector<float> lefts;
            float x = 0;
            for (const RecordColumn& column : columns) {
                lefts.push_back(x);
                x += column.fonts > 0 ? (column.fonts * font + gap) * stretch : first;
            }
            lefts.push_back(width + gap);
            return lefts;
        }

        void RecordHeader(int kind, std::span<const RecordColumn> columns, const std::vector<float>& lefts, float gap) {
            int& sorted = recordSort[static_cast<std::size_t>(kind)];
            bool& ascending = recordAscending[static_cast<std::size_t>(kind)];
            const auto at = ImGui::GetCursorScreenPos();
            const float height = ImGui::GetTextLineHeight() + Px(10);
            for (std::size_t index = 0; index < columns.size(); ++index) {
                const RecordColumn& column = columns[index];
                const float left = at.x + lefts[index];
                const float width = lefts[index + 1] - lefts[index] - gap;
                const bool right = index > 0 && column.sortable;
                if (!column.sortable) {
                    TextAt({left, at.y + height - ImGui::GetTextLineHeight() * 0.89f - Px(6)}, width, column.title, Palette::TextMuted, true, 0.89f);
                    continue;
                }
                const int sort = static_cast<int>(index);
                ImGui::PushID(sort);
                if (SortHeader("##sort", {left, at.y}, {width, height}, column.title, sorted == sort, ascending, right, column.help)) {
                    // Names read A to Z first, figures largest first; the same column again turns it round.
                    ascending = sorted == sort ? !ascending : sort == 0;
                    sorted = sort;
                }
                ImGui::PopID();
            }
            ImGui::SetCursorScreenPos({at.x, at.y + height});
        }

        void WinRateCell(float left, float right, float y, float rowHeight, int wins, int losses) {
            const int played = wins + losses;
            const float textWidth = ImGui::GetFontSize() * 3;
            Bar({left, y + (rowHeight - 6) * 0.5f}, (std::max)(0.0f, right - left - textWidth - Px(8)), wins, played, Palette::Success, 6);
            RightText(right, y + (rowHeight - ImGui::GetTextLineHeight()) * 0.5f, played ? Percent(100.0 * wins / played) : "--", played ? Palette::Text : Palette::TextFaint);
        }

        void AbilityBar(const Archive::ChampionRecord& record, float left, float width, float y, float rowHeight) {
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            double total = 0;
            for (const double damage : record.damageByAbility)
                total += damage;
            if (total <= 0) {
                TextAt({left, y + (rowHeight - ImGui::GetTextLineHeight()) * 0.5f}, width, "--", Palette::TextFaint);
                return;
            }
            const float barHeight = 10, gap = 2, barY = y + (rowHeight - barHeight) * 0.5f, usable = width - gap * static_cast<float>(DamageSourceSlots.size());
            float x = left;
            double named = 0;
            for (const auto& source : DamageSourceSlots) {
                const double damage = record.damageByAbility[static_cast<std::size_t>(source.slot)];
                named += damage;
                if (damage <= 0) continue;
                const float part = usable * static_cast<float>(damage / total);
                draw->AddRectFilled({x, barY}, {x + part, barY + barHeight}, UiColor::ScaleAlpha(source.color, alpha), 2);
                HoverTooltip({x, barY}, {part, barHeight}, std::string(source.name) + ": " + Percent(100.0 * damage / total));
                x += part + gap;
            }
            if (total > named) draw->AddRectFilled({x, barY}, {x + usable * static_cast<float>((total - named) / total), barY + barHeight}, UiColor::ScaleAlpha(Palette::TextFaint, alpha), 2);
        }

        void ChampionRow(const Archive::ChampionRecord& record, ImVec2 at, const std::vector<float>& lefts, float gap, float rowHeight) {
            const float textY = at.y + (rowHeight - ImGui::GetTextLineHeight()) * 0.5f;
            const auto right = [&](std::size_t column) { return at.x + lefts[column + 1] - gap; };
            ChampionCell(record.champion, record.champion, at, lefts[1] - gap, rowHeight);
            RightText(right(1), textY, std::to_string(record.games), Palette::Text);
            WinRateCell(at.x + lefts[2], right(2), at.y, rowHeight, record.wins, record.losses);
            char kda[32];
            std::snprintf(kda, sizeof(kda), "%.2f", Kda(record));
            RightText(right(3), textY, kda, Palette::Text);
            RightText(right(4), textY, record.seconds > 0 ? Number(PerMinute(record)) : "--", Palette::Text);
            // Each column has a left edge and the list's end follows them, so a seventh edge means the bars stayed.
            if (lefts.size() > 6) AbilityBar(record, at.x + lefts[5], right(5) - at.x - lefts[5], at.y, rowHeight);
        }

        void PlayerRow(const Archive::MetPlayer& person, ImVec2 at, const std::vector<float>& lefts, float gap, float rowHeight) {
            const float textY = at.y + (rowHeight - ImGui::GetTextLineHeight()) * 0.5f;
            const auto right = [&](std::size_t column) { return at.x + lefts[column + 1] - gap; };
            ChampionCell(person.champion, StreamerMode::PlayerName(person.name), at, lefts[1] - gap, rowHeight);
            RightText(right(1), textY, std::to_string(person.games), Palette::Text);
            // The share first, then the wins and losses it comes from.
            const auto record = [&](std::size_t column, int wins, int losses) {
                if (wins + losses == 0) {
                    RightText(right(column), textY, "-", Palette::TextFaint);
                    return;
                }
                const std::string counts = std::to_string(wins) + " : " + std::to_string(losses);
                const float countsWidth = ImGui::GetFontSize() * 3.4f;
                RightText(right(column), textY, counts, Palette::TextMuted);
                RightText(right(column) - countsWidth, textY, Percent(100.0 * wins / (wins + losses)), Palette::Text);
            };
            record(2, person.winsWith, person.lossesWith);
            record(3, person.winsAgainst, person.lossesAgainst);
            RightText(right(4), textY, std::to_string(person.killsOn) + " : " + std::to_string(person.deathsTo), Palette::Text);
            if (lefts.size() > 6) RightText(right(5), textY, person.flagged ? std::to_string(person.flagged) : "-", person.flagged ? Palette::Warning : Palette::TextFaint, person.flagged > 0);
        }

        void MapRow(const Archive::WinRecord& map, ImVec2 at, const std::vector<float>& lefts, float gap, float rowHeight) {
            const float textY = at.y + (rowHeight - ImGui::GetTextLineHeight()) * 0.5f;
            TextAt({at.x, textY}, lefts[1] - gap, map.name, Palette::Text, true);
            RightText(at.x + lefts[2] - gap, textY, std::to_string(map.wins + map.losses), Palette::Text);
            WinRateCell(at.x + lefts[2], at.x + lefts[3] - gap, at.y, rowHeight, map.wins, map.losses);
        }

        float RecordGap() {
            return ImGui::GetFontSize();
        }

        // The list's title with its count, and for players (only those met more than once) how many were met in all.
        void RecordTitle(int kind, std::size_t count, float width) {
            const auto at = ImGui::GetCursorScreenPos();
            const char* title = RecordTitles[kind];
            const float titleWidth = TextWidth(title, true) + 2;
            TextAt(at, titleWidth, title, Palette::Text, true);
            const std::string counted = Number(static_cast<double>(count));
            const float countWidth = TextWidth(counted, true, 0.89f) + 2;
            TextAt({at.x + titleWidth + Px(8), at.y + Px(1)}, countWidth, counted, Palette::TextFaint, true, 0.89f);
            if (kind == PlayerRecords && !archive->met.empty()) {
                const std::string note = "met more than once, of " + Number(static_cast<double>(archive->met.size()));
                const float left = at.x + titleWidth + Px(8) + countWidth + Px(4);
                TextAt({left, at.y + Px(1)}, at.x + width - left, note, Palette::TextFaint, false, 0.89f);
            }
            ImGui::Dummy({width, ImGui::GetTextLineHeight() + Px(4)});
        }

        void RecordList(int kind, ImVec2 size, int dropped) {
            if (!UiWidgets::BeginCard(RecordCardIds[kind], size, 0, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
                UiWidgets::EndCard();
                return;
            }
            const auto columns = RecordColumns(kind, dropped);
            int& sorted = recordSort[static_cast<std::size_t>(kind)];
            if (sorted >= static_cast<int>(columns.size())) {
                sorted = 1;
                recordAscending[static_cast<std::size_t>(kind)] = false;
            }
            SortRecordRows();
            const float font = ImGui::GetFontSize();
            const float inner = ImGui::GetContentRegionAvail().x - ScrollGutter();
            const float gap = RecordGap();
            const auto lefts = ColumnLefts(columns, inner, gap);
            const std::size_t count = kind == ChampionRecords ? recordRows.champions.size() : kind == PlayerRecords ? recordRows.players.size() : recordRows.maps.size();
            RecordTitle(kind, count, inner);
            if (count == 0) {
                const char* empty = kind == ChampionRecords ? "Your champions show up here once a match has a result." : kind == PlayerRecords ? "Players you meet in more than one match show up here." : "Your maps show up here once a match has a result.";
                EmptyLine(inner, empty);
                UiWidgets::EndCard();
                return;
            }
            RecordHeader(kind, columns, lefts, gap);
            const float rowHeight = std::round(font * 2.3f);
            if (BeginScrollList("rows")) {
                const ImVec2 origin = ImGui::GetCursorScreenPos();
                // Only the rows in view are drawn, however many players there are.
                const float viewTop = ImGui::GetWindowPos().y - origin.y;
                const auto first = static_cast<std::size_t>((std::max)(0.0f, std::floor(viewTop / rowHeight)));
                const auto last = (std::min)(count, static_cast<std::size_t>((std::max)(0.0f, std::ceil((viewTop + ImGui::GetWindowHeight()) / rowHeight))));
                const bool listHovered = ImGui::IsWindowHovered();
                for (std::size_t index = first; index < last; ++index) {
                    const ImVec2 at(origin.x, origin.y + rowHeight * static_cast<float>(index));
                    if (listHovered && ImGui::IsMouseHoveringRect(at, {at.x + inner, at.y + rowHeight})) ImGui::GetWindowDrawList()->AddRectFilled(at, {at.x + inner, at.y + rowHeight}, UiColor::ScaleAlpha(Palette::BoxHover, ImGui::GetStyle().Alpha), Metrics::ControlRounding);
                    Hairline(at, inner);
                    MatchFilter filter;
                    if (kind == ChampionRecords) {
                        ChampionRow(*recordRows.champions[index], at, lefts, gap, rowHeight);
                        filter = {FilterKind::Champion, recordRows.champions[index]->champion};
                    } else if (kind == PlayerRecords) {
                        PlayerRow(*recordRows.players[index], at, lefts, gap, rowHeight);
                        filter = {FilterKind::Player, recordRows.players[index]->name, recordRows.players[index]->id};
                    } else {
                        MapRow(recordRows.maps[index], at, lefts, gap, rowHeight);
                        filter = {FilterKind::Map, recordRows.maps[index].name};
                    }
                    // A row opens History on just its matches.
                    ImGui::SetCursorScreenPos(at);
                    ImGui::PushID(static_cast<int>(index));
                    if (ImGui::InvisibleButton("##matches", {inner, rowHeight})) {
                        matchFilter = std::move(filter);
                        matchSearch[0] = '\0';
                        page = History;
                    }
                    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    ImGui::PopID();
                }
                ImGui::SetCursorScreenPos(origin);
                ImGui::Dummy({inner, rowHeight * static_cast<float>(count)});
                // How often you win after a result belongs with the maps: where and when you win.
                if (kind == MapRecords && !archive->afterResults.empty()) {
                    ImGui::Dummy({inner, Px(10)});
                    TextAt(ImGui::GetCursorScreenPos(), inner, "After a result", Palette::TextMuted, true, 0.89f);
                    ImGui::Dummy({inner, ImGui::GetTextLineHeight()});
                    for (const auto& after : archive->afterResults) {
                        const auto at = ImGui::GetCursorScreenPos();
                        Hairline(at, inner);
                        MapRow(after, at, lefts, gap, rowHeight);
                        ImGui::Dummy({inner, rowHeight - ImGui::GetStyle().ItemSpacing.y});
                    }
                }
            }
            EndScrollList(true);
            UiWidgets::EndCard();
        }

        constexpr std::size_t LineupSize = 10;

        float LineupGap() {
            return Px(3);
        }

        float LineupTeamGap() {
            return Px(14);
        }

        float LineupWidth(float size) {
            return size * LineupSize + LineupGap() * (LineupSize - 2) + LineupTeamGap();
        }

        bool IsFlagged(Detection flag) {
            return flag == Detection::Suspicious || flag == Detection::Cheater;
        }

        // The match's two teams as rows of small portraits, yours first with you at its head. The player the filter
        // or the search found is ringed in the accent, a flagged one in the cheat check's colour.
        void Lineup(const Archive::MatchRow& row, std::size_t found, ImVec2 at, float size) {
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            const float rounding = PortraitRounding(size);
            float x = at.x;
            const auto portrait = [&](const std::string& champion, const std::string& name, ImU32 team, ImU32 ring, bool flagged) {
                const ImVec2 corner(x, at.y);
                x += size + LineupGap();
                if (champion.empty())
                    draw->AddRectFilled(corner, {corner.x + size, corner.y + size}, UiColor::ScaleAlpha(Palette::Fill, alpha * 0.6f), rounding);
                else
                    Portrait(champion, corner, size);
                draw->AddRectFilled({corner.x + rounding * 0.6f, corner.y + size - 2}, {corner.x + size - rounding * 0.6f, corner.y + size}, UiColor::ScaleAlpha(team, alpha), 1);
                if (ring) draw->AddRect({corner.x - 2, corner.y - 2}, {corner.x + size + 2, corner.y + size + 2}, UiColor::ScaleAlpha(ring, alpha), rounding + 2, 0, 2);
                const std::string shown = name.empty() ? champion : name;
                if (!shown.empty()) HoverTooltip(corner, {size, size}, flagged ? shown + "\nFlagged by the cheat check" : shown);
            };
            const auto side = [&](bool together) {
                for (std::size_t index = 0; index < row.players.size(); ++index) {
                    const Archive::RowPlayer& other = row.players[index];
                    if (other.together != together) continue;
                    const bool flagged = IsFlagged(other.flag);
                    const ImU32 ring = index == found ? Palette::Accent : flagged ? DetectionColor(other.flag) : 0;
                    portrait(other.champion, StreamerMode::PlayerName(other.name), together ? AllyColor : EnemyColor, ring, flagged);
                }
            };
            if (!row.champion.empty()) portrait(row.champion, "You", AllyColor, 0, false);
            side(true);
            x += LineupTeamGap() - LineupGap();
            side(false);
        }

        constexpr std::size_t ShopSlotCount = 4;

        float ShopWidth(float size) {
            return size * ShopSlotCount + LineupGap() * (ShopSlotCount - 1);
        }

        // Item art the rows ask for, read together once the list is drawn.
        std::set<int> askedItemArt;
        std::vector<int> wantedItemArt;
        unsigned itemArtResets = 0;

        void RequestWantedItemArt() {
            if (!wantedItemArt.empty()) HudArt::RequestLoadoutArt(wantedItemArt);
            wantedItemArt.clear();
            if (itemArtResets == HudArt::Resets()) return;
            itemArtResets = HudArt::Resets();
            askedItemArt.clear();
        }

        // The items you had as the match ended, side by side.
        void ShopTiles(const ShopSlots& shop, ImVec2 at, float size) {
            const float rounding = PortraitRounding(size);
            float x = at.x;
            for (std::size_t slot = 0; slot < ShopSlotCount; ++slot) {
                const int item = shop.items[slot];
                if (item <= 0) continue;
                if (askedItemArt.insert(item).second) wantedItemArt.push_back(item);
                const int level = (std::min)(shop.levels[slot], LoadoutCatalogue::ItemLevels);
                LoadoutTile(item, level, {x, at.y}, {size, size}, rounding);
                LoadoutHover(item, level, {x, at.y}, {size, size});
                x += size + LineupGap();
            }
        }

        // The map's loading screen across the row, dimmed under everything the row shows. False until it is read, or
        // for a map without one.
        bool MapBackdrop(int picture, ImVec2 min, ImVec2 max, float strength) {
            const HudArt::Picture art = HudArt::MapPicture(picture);
            if (!art || art.width <= 0 || art.height <= 0 || max.y <= min.y) return false;
            // The middle of the picture at the row's shape.
            const float artAspect = art.width / art.height;
            const float rowAspect = (max.x - min.x) / (max.y - min.y);
            ImVec2 uv0(0, 0);
            ImVec2 uv1 = art.uv1;
            if (artAspect > rowAspect) {
                uv0.x = art.uv1.x * (1 - rowAspect / artAspect) * 0.5f;
                uv1.x = art.uv1.x - uv0.x;
            } else {
                uv0.y = art.uv1.y * (1 - artAspect / rowAspect) * 0.5f;
                uv1.y = art.uv1.y - uv0.y;
            }
            ImGui::GetWindowDrawList()->AddImageRounded(art.texture, min, max, uv0, uv1, UiColor::ScaleAlpha(IM_COL32_WHITE, ImGui::GetStyle().Alpha * strength), Metrics::ControlRounding);
            return true;
        }

        // Marks the match the other pages show, after its time line when it fits before `right`.
        void ViewingTag(ImVec2 at, float right) {
            constexpr float Scale = 0.78f;
            const char* text = "Viewing";
            const float padX = Px(6);
            const float width = TextWidth(text, true, Scale) + padX * 2;
            if (at.x + width > right) return;
            const float line = ImGui::GetTextLineHeight();
            const float height = std::round(line * Scale + Px(4));
            const float y = std::round(at.y + (line * 0.85f - height) * 0.5f);
            ImGui::GetWindowDrawList()->AddRectFilled({at.x, y}, {at.x + width, y + height}, UiColor::ScaleAlpha(Palette::Accent, ImGui::GetStyle().Alpha * 0.2f), height * 0.5f);
            TextAt({at.x + padX, y + (height - line * Scale) * 0.5f}, width, text, Palette::Accent, true, Scale);
        }

        // A day's heading, with how many of its listed matches were won and lost.
        void DayHeading(const ListedItem& item, ImVec2 at, float width, float height) {
            const float y = at.y + height - ImGui::GetTextLineHeight() - Px(5);
            const float dayWidth = (std::min)(width, TextWidth(item.day, true, 0.85f) + 2);
            TextAt({at.x, y}, dayWidth, item.day, Palette::TextMuted, true, 0.85f);
            if (item.wins + item.losses == 0) return;
            const std::string record = Counted(static_cast<std::uint64_t>(item.wins), "win", "wins") + ", " + Counted(static_cast<std::uint64_t>(item.losses), "loss", "losses");
            TextAt({at.x + dayWidth + Px(10), y}, width - dayWidth - Px(10), record, Palette::TextFaint, false, 0.85f);
        }

        // The filter Your record set, as a chip that clears it. Returns its width.
        float FilterChip(ImVec2 at, float height) {
            const std::string label = FilterLabel();
            const float textWidth = TextWidth(label, true, 0.93f) + 2;
            const float width = Px(12) + textWidth + Px(2) + height;
            ImGui::GetWindowDrawList()->AddRectFilled(at, {at.x + width, at.y + height}, UiColor::ScaleAlpha(UiColor::Lerp(Palette::BoxBg, Palette::Accent, 0.22f), ImGui::GetStyle().Alpha), height * 0.5f);
            TextAt({at.x + Px(12), at.y + (height - ImGui::GetTextLineHeight() * 0.93f) * 0.5f}, textWidth, label, Palette::Text, true, 0.93f);
            ImGui::SetCursorScreenPos({at.x + width - height, at.y});
            if (UiWidgets::IconButton("##clearFilter", UiWidgets::Icon::Close, "Show every match")) matchFilter = {};
            return width;
        }

        // The figures a list shows, as indices into MatchFigures.
        struct ShownFigures {
            std::array<std::size_t, MatchFigureCount> index{};
            std::size_t count = 0;
        };

        float FigureGap() {
            return ImGui::GetFontSize();
        }

        // The first `count` figures; the one sorted by takes the last place where it would be left out.
        ShownFigures FirstFigures(std::size_t count) {
            ShownFigures shown;
            shown.count = count;
            for (std::size_t slot = 0; slot < count; ++slot)
                shown.index[slot] = slot;
            if (historySort > static_cast<int>(count) && SortedFigure(historySort)) shown.index[count - 1] = static_cast<std::size_t>(historySort - 1);
            return shown;
        }

        float FiguresWidth(const ShownFigures& shown) {
            float width = FigureGap() * static_cast<float>(shown.count - 1);
            for (std::size_t slot = 0; slot < shown.count; ++slot)
                width += MatchFigures[shown.index[slot]].fonts * ImGui::GetFontSize();
            return width;
        }

        ShownFigures FiguresWithin(float room) {
            std::size_t count = MatchFigureCount;
            while (count > FiguresKept && FiguresWidth(FirstFigures(count)) > room)
                --count;
            return FirstFigures(count);
        }

        // The titles over the list, each sorting by its column: Date over the matches, then the figures, which end
        // at `right`. Figures come largest first and matches newest first; the same title again turns that round.
        void MatchHeader(ImVec2 at, float right, const ShownFigures& figures) {
            const float font = ImGui::GetFontSize();
            const float height = ImGui::GetTextLineHeight() + Px(10);
            const auto sortBy = [](int sort) {
                historyAscending = historySort == sort && !historyAscending;
                historySort = sort;
            };
            if (SortHeader("##byDate", {at.x + 8, at.y}, {font * 4, height}, "Date", !SortedFigure(historySort), historyAscending, false)) sortBy(0);
            for (std::size_t slot = figures.count; slot-- > 0;) {
                const MatchFigure& figure = MatchFigures[figures.index[slot]];
                const int sort = static_cast<int>(figures.index[slot]) + 1;
                const float width = figure.fonts * font;
                ImGui::PushID(sort);
                if (SortHeader("##byFigure", {right - width, at.y}, {width, height}, figure.title, historySort == sort, historyAscending, true, figure.help)) sortBy(sort);
                ImGui::PopID();
                right -= width + FigureGap();
            }
            ImGui::SetCursorScreenPos({at.x, at.y + height});
        }

        // Your figures in a match under their titles, written as the scoreboard writes them. The one sorted by is strong.
        void FigureCells(const Archive::MatchRow& row, const ShownFigures& figures, float right, float y) {
            for (std::size_t slot = figures.count; slot-- > 0;) {
                const std::size_t index = figures.index[slot];
                const bool sorted = historySort == static_cast<int>(index) + 1;
                if (index == 0) {
                    const std::string rest = " / " + std::to_string(row.deaths) + " / " + std::to_string(row.assists);
                    RightText(right, y, rest, sorted ? Palette::Text : Palette::TextMuted, sorted);
                    RightText(right - TextWidth(rest, sorted), y, std::to_string(row.kills), Palette::Text, true);
                } else {
                    const double value = MatchFigures[index].value(row);
                    RightText(right, y, Number(value), value > 0 ? Palette::Text : Palette::TextFaint, sorted);
                }
                right -= MatchFigures[index].fonts * ImGui::GetFontSize() + FigureGap();
            }
        }

        void SavedMatchesCard(ImVec2 size) {
            if (UiWidgets::BeginCard("history", size, 0, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
                const float inner = ImGui::GetContentRegionAvail().x, font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight();
                const float frame = ImGui::GetFrameHeight();
                const auto top = ImGui::GetCursorScreenPos();
                const float openFolderW = TextWidth("Open folder", true) + font * 1.4f;
                const char* toggleLabel = "Show unfinished";
                const float toggleWidth = frame * 1.9f, labelWidth = TextWidth(toggleLabel, false) + 2;
                const float toggleX = top.x + inner - toggleWidth, labelX = toggleX - font * 0.45f - labelWidth;
                const float folderX = labelX - font * 0.9f - openFolderW;
                const float titleWidth = TextWidth("Saved matches", true) + 4;
                TextAt({top.x, top.y + (frame - line) * 0.5f}, titleWidth, "Saved matches", Palette::Text, true);
                // How many there are, and any file that could not be read, sit beside the title, so the table below
                // never moves for them.
                const std::size_t unreadable = archive->unreadable;
                std::string note = archive->loaded ? Number(static_cast<double>(archive->matches.size())) : std::string{};
                if (archive->loaded && (matchFilter.kind != FilterKind::None || *matchSearch) && matchList.from == archive) note = Number(static_cast<double>(matchList.matches)) + " of " + note;
                if (unreadable) note += "  /  " + std::to_string(unreadable) + (unreadable == 1 ? " file could not be read" : " files could not be read");
                if (folderX > top.x + titleWidth + font * 2) TextAt({top.x + titleWidth + font * 0.6f, top.y + (frame - line) * 0.5f}, folderX - top.x - titleWidth - font * 1.2f, note, unreadable ? Palette::Warning : Palette::TextFaint, false, 0.85f);
                ImGui::SetCursorScreenPos({folderX, top.y});
                if (UiWidgets::Button("Open folder", {openFolderW, frame})) OpenFolder();
                TextAt({labelX, top.y + (frame - line) * 0.5f}, labelWidth, toggleLabel, Palette::TextMuted);
                ImGui::SetCursorScreenPos({toggleX, top.y});
                UiWidgets::ToggleSwitch("showUnfinished", &showUnfinished);
                ImGui::SetCursorScreenPos({top.x, top.y + frame});
                ImGui::Dummy({inner, 4});
                const auto searchAt = ImGui::GetCursorScreenPos();
                const float chipWidth = matchFilter.kind == FilterKind::None ? 0.0f : FilterChip(searchAt, frame) + Px(8);
                ImGui::SetCursorScreenPos({searchAt.x + chipWidth, searchAt.y});
                UiWidgets::SearchField("matchSearch", "Find a match by map, champion, player or ID", matchSearch, sizeof(matchSearch), inner - chipWidth);
                ImGui::Dummy({inner, 4});
                // The rows stop short of the scroll bar.
                const float tableWidth = inner - ScrollGutter();
                const float alpha = ImGui::GetStyle().Alpha;
                const auto& io = ImGui::GetIO();
                const float rowHeight = std::round(font * 3.4f), dayHeight = std::round(font * 2.1f);
                BuildMatchList(rowHeight, dayHeight);
                const auto& rows = archive->matches;
                if (!archive->loaded) {
                    UiWidgets::Caption("Loading matches...");
                } else if (rows.empty()) {
                    UiWidgets::Notice(UiWidgets::Tone::Neutral, "No saved matches yet", "Finished matches show up here.");
                } else if (!matchList.matches && matchFilter.kind != FilterKind::None && !*matchSearch) {
                    UiWidgets::Notice(UiWidgets::Tone::Neutral, "No match found", "No saved match with a result fits this filter.");
                } else if (!matchList.matches && !*matchSearch) {
                    UiWidgets::Notice(UiWidgets::Tone::Neutral, "No finished matches", "Turn on Show unfinished to list matches without a result.");
                } else if (!matchList.matches) {
                    UiWidgets::Notice(UiWidgets::Tone::Neutral, "No match found", "No saved match has that map, date, champion, result, player or ID.");
                } else {
                    // Columns from the left: your champion, the map and when, the result, both teams and your items, your
                    // figures, then delete.
                    // Delete stands as far in from the row's end as from its top and foot.
                    const float actionInset = std::round((rowHeight - frame) * 0.5f);
                    const float actionWidth = frame + actionInset;
                    const float icon = std::round(rowHeight * 0.72f), textX = 8 + icon + font * 0.9f;
                    const float statsRight = tableWidth - actionWidth - font * 1.5f;
                    const float mapWidth = font * 11.5f, resultX = textX + mapWidth + font, resultWidth = font * 4;
                    const float shopGap = font;
                    const auto groupWidth = [shopGap](float tile) { return LineupWidth(tile) + shopGap + ShopWidth(tile); };
                    const float groupLeft = resultX + resultWidth + font;
                    const float smallestTile = font * 1.6f;
                    // A narrowing list drops figures from the end while the teams and your items would get small.
                    // With only the first figures left those shrink to their smallest and then go instead, and the
                    // figures that fit beside the map come back.
                    ShownFigures figures = FiguresWithin(statsRight - font * 2 - groupLeft - groupWidth(std::floor(font * 1.9f)));
                    // The teams and your items take the room between the result and your figures, at one size: larger
                    // as the room grows, centred in it.
                    const float groupRoom = statsRight - FiguresWidth(figures) - font * 2 - groupLeft;
                    const float tileSize = std::floor(std::clamp((groupRoom - groupWidth(0)) / static_cast<float>(LineupSize + ShopSlotCount), smallestTile, font * 2.2f));
                    const bool showLineup = groupWidth(tileSize) <= groupRoom;
                    if (!showLineup) figures = FiguresWithin(statsRight - font - textX - mapWidth);
                    const float lineupX = groupLeft + std::round((groupRoom - groupWidth(tileSize)) * 0.5f);
                    const float shopX = lineupX + LineupWidth(tileSize) + shopGap;
                    const bool byDay = !SortedFigure(historySort);
                    std::optional<std::size_t> toDelete;
                    std::optional<std::size_t> toOpen;
                    MatchHeader(ImGui::GetCursorScreenPos(), ImGui::GetCursorScreenPos().x + statsRight, figures);
                    if (BeginScrollList("rows")) {
                        auto* listDraw = ImGui::GetWindowDrawList();
                        const bool listHovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
                        if (std::exchange(matchList.atTop, false)) ImGui::SetScrollY(0);
                        const ImVec2 origin = ImGui::GetCursorScreenPos();
                        // Only the lines in view are drawn, however long the history is.
                        const float viewTop = ImGui::GetWindowPos().y - origin.y, viewBottom = viewTop + ImGui::GetWindowHeight();
                        const auto& items = matchList.items;
                        auto item = std::partition_point(items.begin(), items.end(), [viewTop](const ListedItem& listed) { return listed.top + listed.height < viewTop; });
                        for (; item != items.end() && item->top <= viewBottom; ++item) {
                            const ImVec2 at(origin.x, origin.y + item->top);
                            if (item->row == NoRow) {
                                DayHeading(*item, {at.x + 8, at.y}, tableWidth - 8, dayHeight);
                                continue;
                            }
                            const auto& row = rows[item->row];
                            const auto result = row.result;
                            const bool isViewing = archived && archivedPath == row.path;
                            const bool rowHovered = listHovered && io.MousePos.x >= at.x && io.MousePos.x < at.x + tableWidth && io.MousePos.y >= at.y && io.MousePos.y < at.y + rowHeight;
                            const ImVec2 rowMin(at.x, at.y + 1), rowMax(at.x + tableWidth, at.y + rowHeight - 1);
                            // A hover brings the map's picture up; the open match keeps it up and is ringed in the accent.
                            const bool backdrop = MapBackdrop(item->picture, rowMin, rowMax, rowHovered || isViewing ? 0.3f : 0.15f);
                            if (isViewing && !backdrop)
                                listDraw->AddRectFilled(rowMin, rowMax, UiColor::ScaleAlpha(UiColor::Lerp(Palette::BoxBg, Palette::Accent, 0.1f), alpha), Metrics::ControlRounding);
                            else if (rowHovered && !backdrop)
                                listDraw->AddRectFilled(rowMin, rowMax, UiColor::ScaleAlpha(Palette::BoxHover, alpha), Metrics::ControlRounding);
                            if (isViewing) {
                                const float ring = Px(2);
                                const float half = ring * 0.5f;
                                listDraw->AddRect({rowMin.x + half, rowMin.y + half}, {rowMax.x - half, rowMax.y - half}, UiColor::ScaleAlpha(Palette::Accent, alpha), Metrics::ControlRounding - half, 0, ring);
                            }
                            Hairline(at, tableWidth);
                            const float firstY = at.y + rowHeight * 0.5f - line * 1.12f - 1, secondY = at.y + rowHeight * 0.5f + 3;
                            const ImVec2 iconAt(at.x + 8, at.y + (rowHeight - icon) * 0.5f);
                            if (row.champion.empty()) {
                                listDraw->AddRectFilled(iconAt, {iconAt.x + icon, iconAt.y + icon}, UiColor::ScaleAlpha(Palette::Fill, alpha * 0.6f), PortraitRounding(icon));
                            } else {
                                Portrait(row.champion, iconAt, icon);
                                HoverTooltip(iconAt, {icon, icon}, row.champion);
                            }

                            // The map large, when and for how long under it. Without the teams the player found and
                            // the flagged count join that line.
                            const float mapRight = showLineup ? resultX - font : statsRight - FiguresWidth(figures) - font;
                            TextAt({at.x + textX, firstY}, mapRight - textX, DisplayMapName(row.map), Palette::Text, true, 1.12f);
                            // Without the days' headings a match names its own.
                            const std::string day = byDay ? std::string{} : ShortDay(row.finishedAt);
                            std::string when = (day.empty() ? day : day + "  /  ") + ClockTime(row.finishedAt) + "  /  " + Duration(row.seconds);
                            if (!showLineup && row.flagged) when += "  /  " + std::to_string(row.flagged) + " flagged";
                            if (!showLineup && item->player != NoRow) when += "  /  " + StreamerMode::PlayerName(row.players[item->player].name);
                            TextAt({at.x + textX, secondY}, mapRight - textX, when, Palette::TextMuted, false, 0.85f);
                            if (isViewing) ViewingTag({at.x + textX + TextWidth(when, false, 0.85f) + Px(10), secondY}, at.x + mapRight);

                            if (showLineup) {
                                TextAt({at.x + resultX, firstY}, resultWidth, ResultLabel(result), result == Result::Unknown ? Palette::TextMuted : ResultColor(result), true, 1.05f);
                                if (result != Result::Unknown && row.points >= 0) TextAt({at.x + resultX, secondY}, resultWidth, std::to_string(row.points) + " : " + std::to_string(row.otherPoints), Palette::Text, true, 0.85f);
                                const float tileY = at.y + (rowHeight - tileSize) * 0.5f;
                                Lineup(row, item->player, {at.x + lineupX, tileY}, tileSize);
                                // An older save has none: they come from its recording, once read.
                                if (!row.items.Empty()) {
                                    ShopTiles(row.items, {at.x + shopX, tileY}, tileSize);
                                } else if (const auto fromReplay = Archive::ItemsFromReplay(row, ImGui::GetFrameCount())) {
                                    ShopTiles(*fromReplay, {at.x + shopX, tileY}, tileSize);
                                }
                            }

                            if (!row.champion.empty()) FigureCells(row, figures, at.x + statsRight, at.y + (rowHeight - line) * 0.5f);
                            const float actionX = at.x + tableWidth - actionWidth, buttonY = at.y + (rowHeight - frame) * 0.5f;
                            ImGui::PushID(static_cast<int>(item->row));
                            // The whole row opens the match. Delete shows only on the row under the pointer, so the
                            // list at rest ends in your numbers.
                            ImGui::SetCursorScreenPos(at);
                            if (ImGui::InvisibleButton("##openRow", {(std::max)(0.0f, actionX - at.x - 6), rowHeight})) toOpen = item->row;
                            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                            if (rowHovered) {
                                ImGui::SetCursorScreenPos({actionX, buttonY});
                                if (UiWidgets::HoldButton("##delete", UiWidgets::Icon::Close, DeleteHoldSeconds, "Hold to delete this match")) toDelete = item->row;
                            }
                            ImGui::PopID();
                        }
                        ImGui::SetCursorScreenPos(origin);
                        ImGui::Dummy({tableWidth, matchList.height});
                        if (!archive->complete) UiWidgets::Caption("Reading older matches...");
                    }
                    EndScrollList(true);
                    RequestWantedItemArt();
                    // After the list, since both replace the matches it was reading.
                    if (toOpen) OpenSaved(rows[*toOpen], Scoreboard);
                    if (toDelete) DeleteMatch(rows[*toDelete]);
                }
            }
            UiWidgets::EndCard();
        }

    } // namespace

    void HistoryPage() {
        const float height = BeginCardsToFoot();
        SavedMatchesCard({ImGui::GetContentRegionAvail().x, height});
        EndPageToFoot();
    }

    void RecordPage() {
        const float width = ImGui::GetContentRegionAvail().x;
        // The record keeps its room whether or not there is one yet, so the lists below never move.
        RecordCard();

        // The three lists side by side: each keeps its figures' widths and the names share what is left by how long
        // they run, so a narrow page drops the least needed columns before the names get too short to read.
        const float cardGap = Px(12);
        const float chrome = Metrics::CardPadding * 2 + ScrollGutter();
        const float room = width - cardGap * (RecordKinds - 1);
        const float namesWant = (NameColumnFonts[0] + NameColumnFonts[1] + NameColumnFonts[2]) * ImGui::GetFontSize();
        std::array<float, RecordKinds> figures{};
        float namesRoom = 0;
        int dropped = 0;
        for (;; ++dropped) {
            for (int kind = 0; kind < RecordKinds; ++kind)
                figures[static_cast<std::size_t>(kind)] = RecordFiguresWidth(kind, dropped, RecordGap()) + chrome;
            namesRoom = room - figures[0] - figures[1] - figures[2];
            if (namesRoom >= namesWant || dropped == RecordDropLevels) break;
        }

        const auto at = ImGui::GetCursorScreenPos();
        const float height = BeginCardsToFoot();
        float x = at.x;
        for (int kind = 0; kind < RecordKinds; ++kind) {
            const auto index = static_cast<std::size_t>(kind);
            const float cardWidth = kind == RecordKinds - 1 ? at.x + width - x : std::floor(figures[index] + namesRoom * NameColumnFonts[index] * ImGui::GetFontSize() / namesWant);
            ImGui::SetCursorScreenPos({x, at.y});
            RecordList(kind, {cardWidth, height}, dropped);
            x += cardWidth + cardGap;
        }
        EndPageToFoot();
    }

} // namespace MatchLedger::Ui::Detail

namespace MatchLedger::Ui {
    void ShowFollowed(std::shared_ptr<const Snapshot> match, bool open) {
        using namespace Detail;
        if (!match) return;
        if (archived && archivedPath.empty() && archived->session == match->session) {
            archived = std::move(match);
            shownMatch = archived.get();
            return;
        }
        if (open) ShowSaved({}, std::move(match), Replay);
    }
} // namespace MatchLedger::Ui

#ifndef _WIN32
namespace MatchLedger::Ui {
    void OpenSavedMatch(const std::filesystem::path& path, std::shared_ptr<Snapshot> summary) {
        Detail::ShowSaved(path, std::move(summary), Detail::Scoreboard);
        Archive::Refresh();
    }
} // namespace MatchLedger::Ui
#endif
