#include "Ui/MatchLedgerUiCommon.h"

#ifdef _WIN32
#include <windows.h>

#include <shellapi.h>
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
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
            HudArt::RequestMapPictures(pictures, HudArt::MapCut::Band);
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

        // The middle of a map's picture (HudArt::MapPictureOf) at the box's shape. False until it is read, or for a map
        // without one.
        bool MapArt(int picture, HudArt::MapCut cut, ImVec2 min, ImVec2 max, float strength, float rounding, ImDrawFlags corners = ImDrawFlags_RoundCornersAll) {
            const HudArt::Picture art = HudArt::MapPicture(picture, cut);
            if (!art || art.width <= 0 || art.height <= 0 || max.y <= min.y) return false;
            const float artAspect = art.width / art.height;
            const float boxAspect = (max.x - min.x) / (max.y - min.y);
            ImVec2 uv0(0, 0);
            ImVec2 uv1 = art.uv1;
            if (artAspect > boxAspect) {
                uv0.x = art.uv1.x * (1 - boxAspect / artAspect) * 0.5f;
                uv1.x = art.uv1.x - uv0.x;
            } else {
                uv0.y = art.uv1.y * (1 - artAspect / boxAspect) * 0.5f;
                uv1.y = art.uv1.y - uv0.y;
            }
            ImGui::GetWindowDrawList()->AddImageRounded(art.texture, min, max, uv0, uv1, UiColor::ScaleAlpha(IM_COL32_WHITE, ImGui::GetStyle().Alpha * strength), rounding, corners);
            return true;
        }

        // Your record stands on the page without cards: each part has its name over it, with a quiet note beside it.
        float PartTitleHeight() {
            return std::round(ImGui::GetTextLineHeight() * SortTitleScale + Px(16));
        }

        constexpr float PartNoteScale = 0.89f;

        float PartNoteLeft(const std::string& title) {
            return TextWidth(title, true, SortTitleScale) + Px(18);
        }

        void PartNote(ImVec2 at, float width, const std::string& title, const std::string& note) {
            const float left = PartNoteLeft(title);
            TextAt({at.x + left, at.y + PartTitleHeight() - ImGui::GetTextLineHeight() * PartNoteScale - Px(6)}, width - left, note, Palette::TextMuted, false, PartNoteScale);
        }

        void PartTitle(ImVec2 at, float width, const std::string& title, const std::string& note = {}) {
            TextAt({at.x, at.y + PartTitleHeight() - ImGui::GetTextLineHeight() * SortTitleScale - Px(6)}, width, title, Palette::Text, true, SortTitleScale);
            if (!note.empty()) PartNote(at, width, title, note);
        }

        // A figure at the right end of a part's title.
        constexpr float PartSideScale = 0.86f;

        float PartSideY(float partTop) {
            return partTop + PartTitleHeight() - ImGui::GetTextLineHeight() * PartSideScale - Px(6);
        }

        // Digits stand this far below the middle of their line, and so does what is centred on them.
        float DigitDrop(float textHeight) {
            return textHeight * 0.065f;
        }

        constexpr float WinCountScale = 0.86f;

        // Your record's three lists, each sortable by any of its columns but the damage bars.
        enum RecordKind : int {
            ChampionRecords,
            PlayerRecords,
            MapRecords,
            RecordKinds,
        };

        // Seconds since the page came up, and since each list came up or was sorted: what they show grows in from
        // there.
        struct RecordClock {
            int frame = -2;
            float page = 0;
            std::array<float, RecordKinds> lists{};
        };

        RecordClock recordClock;

        void RunRecordClock() {
            constexpr float ListsAfter = 0.12f;
            constexpr float Longest = 60;
            const int frame = ImGui::GetFrameCount();
            if (recordClock.frame != frame - 1) {
                recordClock.page = 0;
                recordClock.lists.fill(-ListsAfter);
            }
            recordClock.frame = frame;

            // Where Windows shows no animations, everything is past its end at once.
            const float step = OverlayMenuTheme::ReduceMotion() ? Longest : OverlayMenuTheme::FrameDelta();
            recordClock.page = (std::min)(recordClock.page + step, Longest);
            for (float& list : recordClock.lists)
                list = (std::min)(list + step, Longest);
        }

        // How far something has come that starts `delay` seconds in and takes `length`: 0 to 1, slowing into its end.
        float Grown(float seconds, float delay, float length) {
            const float left = 1 - UiColor::Clamp01((seconds - delay) / length);
            return 1 - left * left * left;
        }

        // What the pointer is on. The chart keeps the matches of it and lets the others step back, and a match
        // pointed at in the chart marks its rows in the lists.
        enum class Pointed {
            Nothing,
            Result,   // value: 0 for the matches won, 1 for those lost.
            After,    // value: the place in the summary's afterResults.
            Champion, // name
            Map,      // name, as the page shows it.
            Player,   // value: their ID.
            Match,    // value: the place in the chart's matches.
        };

        struct RecordPointer {
            Pointed kind = Pointed::Nothing;
            int value = 0;
            std::string name;
        };

        // The chart is drawn before the lists, so everything goes by the frame before.
        RecordPointer recordPointed;
        RecordPointer recordPointing;

        struct BarPart {
            double value = 0;
            ImU32 color = 0;
        };

        // The parts of one amount side by side, each wide enough to be seen, cut off at `grown` of the width while
        // the bar grows in. Returns the part under the pointer, or -1.
        int SplitBar(ImVec2 at, float width, float height, std::span<const BarPart> parts, float grown = 1) {
            double total = 0;
            int count = 0;
            int last = -1;
            for (int index = 0; index < static_cast<int>(parts.size()); ++index) {
                if (parts[index].value <= 0) continue;
                total += parts[index].value;
                ++count;
                last = index;
            }
            if (count == 0) return -1;

            constexpr float Gap = 2;
            constexpr float Least = 2;
            const float shared = (std::max)(0.0f, width - (Gap + Least) * static_cast<float>(count) + Gap);
            const float alpha = ImGui::GetStyle().Alpha;
            const float reach = Px(6);
            const bool growing = grown < 1;
            if (growing) ImGui::GetWindowDrawList()->PushClipRect(at, {at.x + std::round(width * grown), at.y + height}, true);
            int hovered = -1;
            float x = at.x;
            for (int index = 0; index <= last; ++index) {
                if (parts[index].value <= 0) continue;
                const float right = index == last ? (std::max)(at.x + width, x + Least) : std::round(x + Least + shared * static_cast<float>(parts[index].value / total));
                // Only the bar's own ends are round, so a short one doesn't fall apart into dots.
                const ImDrawFlags corners = (x == at.x ? ImDrawFlags_RoundCornersLeft : 0) | (index == last ? ImDrawFlags_RoundCornersRight : 0);
                ImGui::GetWindowDrawList()->AddRectFilled({x, at.y}, {right, at.y + height}, UiColor::ScaleAlpha(parts[index].color, alpha), height * 0.5f, corners ? corners : ImDrawFlags_RoundCornersNone);
                if (ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect({x, at.y - reach}, {right, at.y + height + reach})) hovered = index;
                x = right + Gap;
            }
            if (growing) ImGui::GetWindowDrawList()->PopClipRect();
            return hovered;
        }

        constexpr float FigureScale = 1.35f;
        constexpr float FigureNameScale = 0.86f;

        void TextAround(float center, float y, const std::string& text, ImU32 color, bool strong = false, float scale = 1.0f) {
            const float width = TextWidth(text, strong, scale);
            TextAt({std::round(center - width * 0.5f), y}, width + 2, text, color, strong, scale);
        }

        float FigureNameTop(float y, float scale = FigureScale) {
            return y + std::round(ImGui::GetTextLineHeight() * scale) + 1;
        }

        float FigureHeight(float scale = FigureScale) {
            return FigureNameTop(0, scale) + std::round(ImGui::GetTextLineHeight() * FigureNameScale);
        }

        // A large figure over its name, around `center`.
        void Figure(float center, float y, const std::string& value, ImU32 color, const std::string& name, float scale = FigureScale) {
            TextAround(center, y, value, color, true, scale);
            TextAround(center, FigureNameTop(y, scale), name, Palette::TextMuted, false, FigureNameScale);
        }

        // "65 : 14" around `center`, the wins and the losses in their colours.
        void CountsAround(float center, float y, int wins, int losses, float strength) {
            const std::string parts[] = {std::to_string(wins), " : ", std::to_string(losses)};
            const ImU32 colors[] = {Palette::Success, Palette::TextFaint, Palette::Danger};
            float width = 0;
            for (const std::string& part : parts)
                width += TextWidth(part, false, FigureNameScale);

            float x = std::round(center - width * 0.5f);
            for (std::size_t index = 0; index < std::size(parts); ++index) {
                const float partWidth = TextWidth(parts[index], false, FigureNameScale);
                TextAt({x, y}, partWidth + 2, parts[index], UiColor::ScaleAlpha(colors[index], strength), false, FigureNameScale);
                x += partWidth;
            }
        }

        // The share won as a ring between the matches won and lost, and under them how often you win after a win or
        // a loss, all on the same three columns. Pointing at a part of the ring or at its count names it in the
        // middle. As the page opens the ring is drawn round, and the figures count up with it.
        void RecordSummary(ImVec2 at, float width, float height) {
            const float line = ImGui::GetTextLineHeight();
            const float third = width / 3;
            const float columns[] = {at.x + third * 0.5f, at.x + width * 0.5f, at.x + width - third * 0.5f};

            // The lower figures end at the foot of the chart's bars beside them.
            const float countsHeight = std::round(line * FigureNameScale) + 1;
            const float lowerTop = std::round(at.y + height - FigureHeight() - countsHeight + line * 0.2f);
            const float ringRoom = lowerTop - std::round(line * 1.1f) - at.y;
            const float diameter = std::round((std::min)(ringRoom, third - Px(10)));
            const float thickness = std::round(diameter * 0.125f);
            const float radius = (diameter - thickness) * 0.5f;
            const ImVec2 center(std::round(columns[1]), std::round(at.y + ringRoom * 0.5f));
            // A figure's line has more room over its digits than under its name.
            const float upperTop = std::round(center.y - FigureHeight() * 0.5f - line * 0.1f);

            const int results[] = {archive->wins, archive->losses};
            const auto played = static_cast<float>(results[0] + results[1]);
            const UiWidgets::RingShare shares[] = {{static_cast<float>(results[0]), Palette::Success}, {static_cast<float>(results[1]), Palette::Danger}};
            const std::size_t afterCount = (std::min)(archive->afterResults.size(), std::size(columns));
            int lit = -1;
            int after = -1;
            if (ImGui::IsWindowHovered()) {
                lit = UiWidgets::RingShareAt(ImGui::GetMousePos(), center, radius, thickness, shares, 2);
                for (int side = 0; side < 2; ++side) {
                    const float middle = columns[side * 2];
                    if (ImGui::IsMouseHoveringRect({middle - third * 0.3f, upperTop - Px(6)}, {middle + third * 0.3f, upperTop + FigureHeight() + Px(6)})) lit = side;
                }
                if (lit >= 0 && results[lit] == 0) lit = -1;

                for (std::size_t index = 0; index < afterCount; ++index) {
                    const Archive::WinRecord& record = archive->afterResults[index];
                    if (record.wins + record.losses == 0) continue;
                    if (ImGui::IsMouseHoveringRect({columns[index] - third * 0.5f, lowerTop - Px(6)}, {columns[index] + third * 0.5f, at.y + height + Px(6)})) after = static_cast<int>(index);
                }
            }
            if (lit >= 0) recordPointing = {Pointed::Result, lit};
            if (after >= 0) recordPointing = {Pointed::After, after};

            // What the ring has come to: the won part first, then the lost one.
            const float drawn = Grown(recordClock.page, 0, 0.65f);
            const float swept[] = {(std::min)(shares[0].amount, played * drawn), (std::max)(0.0f, played * drawn - shares[0].amount)};
            auto* draw = ImGui::GetWindowDrawList();
            if (drawn < 1) {
                const UiWidgets::RingShare opening[] = {{swept[0], Palette::Success}, {swept[1], Palette::Danger}, {played * (1 - drawn), 0}};
                UiWidgets::DrawRingShares(draw, center, radius, thickness, opening, 3, lit);
            } else {
                // A ring of one part is drawn whole, without the seam a part would have.
                const bool mixed = results[0] > 0 && results[1] > 0;
                UiWidgets::DrawRingShares(draw, center, radius, thickness, mixed ? shares : shares + (results[0] > 0 ? 0 : 1), mixed ? 2 : 1, mixed ? lit : -1);
            }
            // The page's one figure that is larger than the others, as far as "100%" fits the ring. In steps, so a
            // window being resized asks for few sizes of the font.
            const float fitting = (diameter - thickness * 2) * 0.76f / TextWidth("100%", true);
            const float shareScale = std::clamp(std::floor(fitting * 20) / 20, FigureScale, 1.75f);
            const int named = (std::max)(lit, 0);
            Figure(center.x, std::round(center.y - FigureHeight(shareScale) * 0.5f - line * 0.1f), Percent(100.0 * swept[named] / played), Palette::Text, named == 0 ? "won" : "lost", shareScale);

            const auto count = [&](int side, ImU32 color, const char* name) {
                const float strength = lit >= 0 && lit != side ? 0.45f : 1.0f;
                TextAround(columns[side * 2], upperTop, std::to_string(std::lround(swept[side])), UiColor::ScaleAlpha(color, strength), true, FigureScale);
                TextAround(columns[side * 2], FigureNameTop(upperTop), name, UiColor::ScaleAlpha(Palette::TextMuted, strength), false, FigureNameScale);
            };
            count(0, Palette::Success, results[0] == 1 ? "Win" : "Wins");
            count(1, Palette::Danger, results[1] == 1 ? "Loss" : "Losses");

            for (std::size_t index = 0; index < afterCount; ++index) {
                const Archive::WinRecord& record = archive->afterResults[index];
                const int matches = record.wins + record.losses;
                if (matches == 0) {
                    Figure(columns[index], lowerTop, "-", Palette::TextFaint, record.name);
                    continue;
                }
                const float strength = after >= 0 && after != static_cast<int>(index) ? 0.45f : 1.0f;
                const float counted = Grown(recordClock.page, 0.1f + 0.07f * static_cast<float>(index), 0.5f);
                TextAround(columns[index], lowerTop, Percent(100.0 * record.wins / matches * counted), UiColor::ScaleAlpha(Palette::Text, strength), true, FigureScale);
                TextAround(columns[index], FigureNameTop(lowerTop), record.name, UiColor::ScaleAlpha(Palette::TextMuted, strength), false, FigureNameScale);
                CountsAround(columns[index], lowerTop + FigureHeight() + 1, record.wins, record.losses, strength * counted);
            }
        }

        // Before the first finished match, in the middle of the page.
        void EmptyRecord(float width) {
            constexpr float TitleScale = 1.2f;
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const float line = ImGui::GetTextLineHeight();
            const float ring = std::round(ImGui::GetFontSize() * 6);
            const float thickness = std::round(ring * 0.125f);
            const float room = UiWidgets::PageRoom();
            const float height = ring + Px(20) + line * TitleScale + Px(6) + line;
            float y = at.y + (std::max)(Px(20), std::round((room - height) * 0.45f));
            ImGui::GetWindowDrawList()->AddCircle({std::round(at.x + width * 0.5f), y + ring * 0.5f}, (ring - thickness) * 0.5f, UiColor::ScaleAlpha(Palette::Fill, ImGui::GetStyle().Alpha), 0, thickness);
            y += ring + Px(20);
            CenterText(at.x, width, y, "No finished matches yet", Palette::Text, true, TitleScale);
            y += line * TitleScale + Px(6);
            CenterText(at.x, width, y, "Your win rate, champions, maps and players show up here.", Palette::TextMuted);
            ImGui::Dummy({width, room});
        }

        float RecordBarHeight() {
            return Px(7);
        }

        // The first column's title names the list. The room a list has to spare goes to its bars and a little to its
        // names, so the figures stay close to what they belong to.
        struct RecordColumn {
            const char* title;
            float fonts; // Its least width in font sizes.
            float spare = 0;
            const char* help = nullptr;
            bool sortable = true;
            bool fromLeft = false; // Bars start at the column's left, figures end at its right.
        };

        constexpr RecordColumn ChampionColumns[] = {
            {"Champions", 9.4f, 0.4f, nullptr, true, true}, {"Games", 3.4f}, {"Win rate", 7.4f, 1, nullptr, true, true}, {"KDA", 3.2f, 0, "Kills and assists per death"}, {"Damage / min", 5.6f, 0, "Damage per minute"}, {"Abilities", 7.4f, 1.1f, "Damage by ability", false, true},
        };
        // They stand on the champions' columns (LayOutRecords), so only Flagged has a width of its own.
        constexpr RecordColumn PlayerColumns[] = {
            {"Players", 0, 0, nullptr, true, true}, {"Games", 0}, {"With", 0, 0, "Your wins and losses on their team", true, true}, {"Against", 0, 0, "Your wins and losses against them", true, true}, {"K : D", 0, 0, "Your kills on them and your deaths to them", true, true}, {"Flagged", 3.8f, 0, "Matches the cheat check flagged them in"},
        };
        constexpr RecordColumn MapColumns[] = {{"Maps", 10.3f, 0.2f, nullptr, true, true}, {"Games", 3.1f}, {"Win rate", 6.7f, 1, nullptr, true, true}};

        // The narrowest a list can be with every name whole.
        float RecordListWidth(std::span<const RecordColumn> columns) {
            float fonts = static_cast<float>(columns.size()) - 1;
            for (const RecordColumn& column : columns)
                fonts += column.fonts;
            return std::ceil(fonts * ImGui::GetFontSize());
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

        struct MapRecord : Archive::WinRecord {
            int picture = -1; // HudArt::MapPictureOf.
        };

        // One of the last matches in the chart of your damage.
        struct TrendMatch {
            const Archive::MatchRow* row = nullptr;
            double damagePerMinute = 0;
            std::string day;
            int picture = -1;
            int after = -1;  // Archive::TrendBar::after.
            std::string map; // As the page shows it.
        };

        // The lists as sorted, kept until the saved matches or a sort change.
        struct RecordRows {
            std::shared_ptr<const Archive::Summary> from;
            unsigned artResets = 0;
            std::array<int, RecordKinds> sort{};
            std::array<bool, RecordKinds> ascending{};
            std::vector<const Archive::ChampionRecord*> champions;
            std::vector<const Archive::MetPlayer*> players;
            std::vector<MapRecord> maps;
            std::vector<TrendMatch> trend;
            // The most matches a row of each list has, which its win bars are measured against; for players those on
            // their team, and against them in `mostAgainst`.
            std::array<int, RecordKinds> most{};
            int mostAgainst = 0;
            bool flagged = false; // Whether any of the players was.
        };

        RecordRows recordRows;

        bool PlayedIn(const Archive::MatchRow& row, int player) {
            return std::ranges::any_of(row.players, [player](const Archive::RowPlayer& other) { return other.id == player; });
        }

        // Whether the chart's match at `place` is one of what the pointer is on.
        bool IsPointedAt(const TrendMatch& match, std::size_t place) {
            const RecordPointer& pointed = recordPointed;
            switch (pointed.kind) {
                case Pointed::Result:
                    return match.row->result == (pointed.value == 0 ? Result::Win : Result::Loss);
                case Pointed::After:
                    return match.after == pointed.value;
                case Pointed::Champion:
                    return match.row->champion == pointed.name;
                case Pointed::Map:
                    return match.map == pointed.name;
                case Pointed::Player:
                    return PlayedIn(*match.row, pointed.value);
                case Pointed::Match:
                    return place == static_cast<std::size_t>(pointed.value);
                case Pointed::Nothing:
                    break;
            }
            return true;
        }

        // Whether a list's row is the champion or the map of the match pointed at in the chart, or a player in it.
        bool IsInPointedMatch(int kind, std::size_t index) {
            if (recordPointed.kind != Pointed::Match) return false;

            const auto place = static_cast<std::size_t>(recordPointed.value);
            if (place >= recordRows.trend.size()) return false;

            const TrendMatch& match = recordRows.trend[place];
            if (kind == ChampionRecords) return recordRows.champions[index]->champion == match.row->champion;
            if (kind == MapRecords) return recordRows.maps[index].name == match.map;
            return PlayedIn(*match.row, recordRows.players[index]->id);
        }

        std::span<const RecordColumn> RecordColumns(int kind) {
            // Flagged shows once there is someone to show in it.
            if (kind == PlayerRecords) return std::span(PlayerColumns).first(std::size(PlayerColumns) - (recordRows.flagged ? 0 : 1));
            if (kind == MapRecords) return MapColumns;
            return ChampionColumns;
        }

        void RequestRecordPictures() {
            std::vector<int> pictures;
            for (const TrendMatch& match : recordRows.trend)
                pictures.push_back(match.picture);
            for (const MapRecord& map : recordRows.maps)
                pictures.push_back(map.picture);
            HudArt::RequestMapPictures(pictures, HudArt::MapCut::Whole);
        }

        void SortRecordRows() {
            if (recordRows.from == archive && recordRows.artResets == HudArt::Resets() && recordRows.sort == recordSort && recordRows.ascending == recordAscending) return;
            recordRows = {archive, HudArt::Resets(), recordSort, recordAscending};

            for (const Archive::TrendBar& bar : archive->trend) {
                const Archive::MatchRow& row = archive->matches[bar.match];
                recordRows.trend.push_back({&row, bar.damagePerMinute, ShortDay(row.finishedAt), HudArt::MapPictureOf(row.map), bar.after, DisplayMapName(row.map)});
            }

            for (const auto& record : archive->champions) {
                recordRows.champions.push_back(&record);
                recordRows.most[ChampionRecords] = (std::max)(recordRows.most[ChampionRecords], record.wins + record.losses);
            }
            const int championSort = recordSort[ChampionRecords];
            const bool championsUp = recordAscending[ChampionRecords];
            std::stable_sort(recordRows.champions.begin(), recordRows.champions.end(), [&](const Archive::ChampionRecord* a, const Archive::ChampionRecord* b) {
                if (championSort == 0) return NameBefore(a->champion, b->champion, championsUp);
                const auto value = [championSort](const Archive::ChampionRecord& r) { return championSort == 1 ? r.games : championSort == 2 ? Share(r.wins, r.losses) : championSort == 3 ? Kda(r) : PerMinute(r); };
                return Before(value(*a), value(*b), championsUp, *a, *b, a->champion, b->champion);
            });

            for (const auto& [id, person] : archive->met) {
                if (person.games < 2) continue;
                recordRows.players.push_back(&person);
                recordRows.most[PlayerRecords] = (std::max)(recordRows.most[PlayerRecords], person.winsWith + person.lossesWith);
                recordRows.mostAgainst = (std::max)(recordRows.mostAgainst, person.winsAgainst + person.lossesAgainst);
                recordRows.flagged |= person.flagged > 0;
            }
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
                const auto same = std::find_if(recordRows.maps.begin(), recordRows.maps.end(), [&name](const MapRecord& entry) { return entry.name == name; });
                if (same == recordRows.maps.end()) {
                    recordRows.maps.push_back({{name, record.wins, record.losses}, HudArt::MapPictureOf(record.name)});
                } else {
                    same->wins += record.wins;
                    same->losses += record.losses;
                }
            }
            for (const MapRecord& map : recordRows.maps)
                recordRows.most[MapRecords] = (std::max)(recordRows.most[MapRecords], map.wins + map.losses);
            RequestRecordPictures();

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

        // A win rate's bar in its cell, after the share itself.
        struct WinBarRoom {
            float left = 0;
            float width = 0;
            bool counted = false; // Whether the wins and losses fit after it.
        };

        WinBarRoom WinBarIn(float cellWidth) {
            const float font = ImGui::GetFontSize();
            const float left = TextWidth("100%", true) + std::round(font * 0.6f);
            const float counts = TextWidth("00 : 00", false, WinCountScale) + Px(7);
            const float room = (std::max)(0.0f, cellWidth - left);
            const bool counted = room - counts >= font * 1.5f;
            return {left, counted ? room - counts : room, counted};
        }

        // Where a list's columns are, from its left edge.
        struct RecordLayout {
            std::vector<float> lefts; // One more than there are columns.
            float gap = 0;
            float matchLength = 0; // How long one match is in the win bars.
            std::size_t sorted = 0;

            float Width(std::size_t column) const {
                return lefts[column + 1] - lefts[column] - gap;
            }
            float Right(std::size_t column) const {
                return lefts[column] + Width(column);
            }
        };

        std::vector<float> RecordColumnLefts(std::span<const RecordColumn> columns, float width, float gap) {
            const float font = ImGui::GetFontSize();
            float room = width + gap;
            float shares = 0;
            for (const RecordColumn& column : columns) {
                room -= column.fonts * font + gap;
                shares += column.spare;
            }
            std::vector<float> lefts;
            float x = 0;
            for (const RecordColumn& column : columns) {
                lefts.push_back(std::round(x));
                x += column.fonts * font + gap + (std::max)(0.0f, room) * column.spare / shares;
            }
            lefts.push_back(width + gap);
            return lefts;
        }

        // The fewest matches that fill a win bar, so that one or two don't.
        constexpr int FullWinBar = 5;

        RecordLayout LayOutRecords(int kind, float width) {
            const float font = ImGui::GetFontSize();
            const auto columns = kind == MapRecords ? std::span<const RecordColumn>(MapColumns) : std::span<const RecordColumn>(ChampionColumns);
            const float spare = width - RecordListWidth(columns);
            RecordLayout layout;
            layout.gap = std::round(font + std::clamp(spare * 0.05f, 0.0f, font * 0.7f));
            layout.lefts = RecordColumnLefts(columns, width, layout.gap);
            if (kind == PlayerRecords) {
                // The two lists share their lines: Against stands under the champions' two figures, and the last
                // columns under their abilities.
                const std::vector<float> grid = std::move(layout.lefts);
                layout.lefts = {grid[0], grid[1], grid[2], grid[3], grid[5], width + layout.gap};
                if (recordRows.flagged) layout.lefts.insert(layout.lefts.end() - 1, width - PlayerColumns[5].fonts * font);
            }
            layout.sorted = static_cast<std::size_t>(recordSort[static_cast<std::size_t>(kind)]);
            const auto length = [&layout](std::size_t column, int most) { return WinBarIn(layout.Width(column)).width / static_cast<float>((std::max)(FullWinBar, most)); };
            layout.matchLength = length(2, recordRows.most[static_cast<std::size_t>(kind)]);
            if (kind == PlayerRecords) layout.matchLength = (std::min)(layout.matchLength, length(3, recordRows.mostAgainst));
            return layout;
        }

        // Names the colours of the ability bars. False where there is no room for all of them.
        bool AbilityKey(ImVec2 at, float width) {
            constexpr float Scale = 0.86f;
            const float swatch = Px(6);
            const float after = Px(4);
            const float between = Px(8);
            float needed = -between;
            for (const SourceSlot& source : DamageSourceSlots)
                needed += swatch + after + TextWidth(source.name, false, Scale) + between;
            if (needed > width) return false;

            const float line = ImGui::GetTextLineHeight() * Scale;
            const float swatchY = std::round(at.y + (line - swatch) * 0.5f) + 1;
            float x = at.x;
            for (const SourceSlot& source : DamageSourceSlots) {
                const float textWidth = TextWidth(source.name, false, Scale);
                ImGui::GetWindowDrawList()->AddRectFilled({x, swatchY}, {x + swatch, swatchY + swatch}, UiColor::ScaleAlpha(source.color, ImGui::GetStyle().Alpha), 2);
                TextAt({x + swatch + after, at.y}, textWidth + 2, source.name, Palette::TextMuted, false, Scale);
                x += swatch + after + textWidth + between;
            }
            return true;
        }

        void RecordHeader(int kind, std::span<const RecordColumn> columns, const RecordLayout& layout, ImVec2 at) {
            int& sorted = recordSort[static_cast<std::size_t>(kind)];
            bool& ascending = recordAscending[static_cast<std::size_t>(kind)];
            const float height = PartTitleHeight();
            for (std::size_t index = 0; index < columns.size(); ++index) {
                const RecordColumn& column = columns[index];
                const float left = at.x + layout.lefts[index];
                const float width = layout.Width(index);
                if (!column.sortable) {
                    const float titleY = at.y + height - ImGui::GetTextLineHeight() * 0.89f - Px(6);
                    if (!AbilityKey({left, titleY}, width)) TextAt({left, titleY}, width, column.title, Palette::TextMuted, true, 0.89f);
                    if (column.help) HoverTooltip({left, at.y}, {width, height}, column.help);
                    continue;
                }
                const int sort = static_cast<int>(index);
                ImGui::PushID(sort);
                if (SortHeader("##sort", {left, at.y}, {width, height}, column.title, sorted == sort, ascending, !column.fromLeft, column.help, index == 0)) {
                    // Names read A to Z first, figures largest first; the same column again turns it round.
                    ascending = sorted == sort ? !ascending : sort == 0;
                    sorted = sort;
                    // The list's bars grow in again in their new order.
                    recordClock.lists[static_cast<std::size_t>(kind)] = 0;
                }
                ImGui::PopID();
            }
        }

        float RecordRowHeight() {
            return std::round(ImGui::GetFontSize() * 2.8f);
        }

        float RecordTextY(float rowTop) {
            return rowTop + std::round((RecordRowHeight() - ImGui::GetTextLineHeight()) * 0.5f);
        }

        float RecordBarY(float rowTop) {
            return rowTop + std::round((RecordRowHeight() - RecordBarHeight()) * 0.5f + DigitDrop(ImGui::GetTextLineHeight()));
        }

        // The column the list is sorted by is strong.
        void FigureCell(const RecordLayout& layout, std::size_t column, ImVec2 at, const std::string& text, ImU32 color = Palette::Text) {
            RightText(at.x + layout.Right(column), RecordTextY(at.y), text, color, layout.sorted == column);
        }

        // The share won, then a bar as long as there are matches, split into the won and the lost ones, so that a share
        // of two matches never looks like one of twenty.
        void WinCell(const RecordLayout& layout, std::size_t column, ImVec2 at, int wins, int losses, float grown) {
            const float left = at.x + layout.lefts[column];
            const float width = layout.Width(column);
            const float textY = RecordTextY(at.y);
            const int played = wins + losses;
            const float shareRight = left + TextWidth("100%", true);
            if (played == 0) {
                RightText(shareRight, textY, "-", Palette::TextFaint);
                return;
            }
            RightText(shareRight, textY, Percent(100.0 * wins / played), Palette::Text, layout.sorted == column);

            const WinBarRoom room = WinBarIn(width);
            const float length = (std::max)(Px(4), std::round(layout.matchLength * static_cast<float>(played)));
            const BarPart parts[] = {{static_cast<double>(wins), Palette::Success}, {static_cast<double>(losses), Palette::Danger}};
            SplitBar({left + room.left, RecordBarY(at.y)}, length, RecordBarHeight(), parts, grown);
            const std::string counts = std::to_string(wins) + " : " + std::to_string(losses);
            if (room.counted) {
                const float countsY = textY + std::round(ImGui::GetTextLineHeight() * (1 - WinCountScale) * 0.5f);
                TextAt({left + room.left + length + Px(7), countsY}, TextWidth(counts, false, WinCountScale) + 2, counts, UiColor::ScaleAlpha(Palette::TextMuted, grown), false, WinCountScale);
            } else {
                HoverTooltip({left, at.y}, {width, RecordRowHeight()}, std::to_string(wins) + " won, " + std::to_string(losses) + " lost");
            }
        }

        void AbilityCell(const RecordLayout& layout, std::size_t column, ImVec2 at, const Archive::ChampionRecord& record, float grown) {
            const float left = at.x + layout.lefts[column];
            double total = 0;
            for (const double damage : record.damageByAbility)
                total += damage;
            if (total <= 0) {
                TextAt({left, RecordTextY(at.y)}, layout.Width(column), "-", Palette::TextFaint);
                return;
            }

            std::array<BarPart, DamageSourceSlots.size() + 1> parts{};
            double named = 0;
            for (std::size_t index = 0; index < DamageSourceSlots.size(); ++index) {
                parts[index] = {record.damageByAbility[static_cast<std::size_t>(DamageSourceSlots[index].slot)], DamageSourceSlots[index].color};
                named += parts[index].value;
            }
            // Less than a thousandth is what adding them up left over.
            if (total - named > total * 0.001) parts.back() = {total - named, OtherSourceColor};
            const int hovered = SplitBar({left, RecordBarY(at.y)}, layout.Width(column), RecordBarHeight(), parts, grown);
            if (hovered < 0) return;
            const auto part = static_cast<std::size_t>(hovered);
            const std::string name = part < DamageSourceSlots.size() ? DamageSourceSlots[part].name : "Everything else";
            UiWidgets::Tooltip((name + ": " + Percent(100.0 * parts[part].value / total) + " of the damage").c_str());
        }

        float RecordPictureHeight() {
            return std::round(ImGui::GetFontSize() * 2);
        }

        // The name after its picture, which is `pictureWidth` wide.
        void NameCell(const RecordLayout& layout, ImVec2 at, float pictureWidth, const std::string& name) {
            const float left = pictureWidth + Px(10);
            TextAt({at.x + left, RecordTextY(at.y)}, layout.Width(0) - left, name, Palette::Text, true);
        }

        void PortraitCell(ImVec2 at, const std::string& champion) {
            const float size = RecordPictureHeight();
            Portrait(champion, {at.x, at.y + std::round((RecordRowHeight() - size) * 0.5f)}, size);
        }

        // `grown` is how far the row's bars have come as the list opens.
        void ChampionRow(const Archive::ChampionRecord& record, ImVec2 at, const RecordLayout& layout, float grown) {
            PortraitCell(at, record.champion);
            NameCell(layout, at, RecordPictureHeight(), record.champion);
            FigureCell(layout, 1, at, std::to_string(record.games));
            WinCell(layout, 2, at, record.wins, record.losses, grown);
            char kda[32];
            std::snprintf(kda, sizeof(kda), "%.2f", Kda(record));
            FigureCell(layout, 3, at, kda);
            FigureCell(layout, 4, at, record.seconds > 0 ? Number(PerMinute(record)) : "-", record.seconds > 0 ? Palette::Text : Palette::TextFaint);
            AbilityCell(layout, 5, at, record, grown);
        }

        void PlayerRow(const Archive::MetPlayer& person, ImVec2 at, const RecordLayout& layout, float grown) {
            PortraitCell(at, person.champion);
            NameCell(layout, at, RecordPictureHeight(), StreamerMode::PlayerName(person.name));
            FigureCell(layout, 1, at, std::to_string(person.games));
            WinCell(layout, 2, at, person.winsWith, person.lossesWith, grown);
            WinCell(layout, 3, at, person.winsAgainst, person.lossesAgainst, grown);
            // You only trade kills with someone you have played against. The colons stand under each other.
            if (person.winsAgainst + person.lossesAgainst > 0) {
                const bool strong = layout.sorted == 4;
                const float killsRight = at.x + layout.lefts[4] + TextWidth("00", true);
                const std::string deaths = " : " + std::to_string(person.deathsTo);
                RightText(killsRight, RecordTextY(at.y), std::to_string(person.killsOn), Palette::Text, strong);
                TextAt({killsRight, RecordTextY(at.y)}, TextWidth(deaths, strong) + 2, deaths, Palette::Text, strong);
            }
            if (recordRows.flagged) FigureCell(layout, 5, at, person.flagged ? std::to_string(person.flagged) : "-", person.flagged ? Palette::Warning : Palette::TextFaint);
        }

        void MapRow(const MapRecord& map, ImVec2 at, const RecordLayout& layout, float grown) {
            const float height = RecordPictureHeight();
            const float width = std::round(height * 1.6f);
            const ImVec2 min(at.x, at.y + std::round((RecordRowHeight() - height) * 0.5f));
            const ImVec2 max(min.x + width, min.y + height);
            const float rounding = PortraitRounding(height);
            if (!MapArt(map.picture, HudArt::MapCut::Whole, min, max, 1, rounding)) ImGui::GetWindowDrawList()->AddRectFilled(min, max, UiColor::ScaleAlpha(Palette::Fill, ImGui::GetStyle().Alpha), rounding);
            NameCell(layout, at, width, map.name);
            FigureCell(layout, 1, at, std::to_string(map.wins + map.losses));
            WinCell(layout, 2, at, map.wins, map.losses, grown);
        }

        // How many the list holds, and for players (only those met more than once) how many were met in all where that
        // fits in `width`.
        std::string RecordNote(int kind, std::size_t count, float width) {
            const std::string number = Number(static_cast<double>(count));
            if (kind != PlayerRecords || archive->met.empty()) return number;
            const std::string whole = number + " of " + Number(static_cast<double>(archive->met.size())) + " met again";
            return TextWidth(whole, false, PartNoteScale) <= width ? whole : number;
        }

        std::size_t RecordCount(int kind) {
            return kind == ChampionRecords ? recordRows.champions.size() : kind == PlayerRecords ? recordRows.players.size() : recordRows.maps.size();
        }

        // The page scrolls as a whole, so a long list starts with its first rows and opens on request.
        constexpr std::size_t RowsAtRest = 8;
        constexpr std::size_t RowsWorthHiding = 4;

        std::array<bool, RecordKinds> recordOpened{};

        void RecordRow(int kind, std::size_t index, ImVec2 at, float width, const RecordLayout& layout, float grown) {
            const float rowHeight = RecordRowHeight();
            ImGui::PushID(static_cast<int>(index));
            ImGui::SetCursorScreenPos(at);
            const bool pressed = ImGui::InvisibleButton("##matches", {width, rowHeight});
            const bool hovered = ImGui::IsItemHovered();
            ImGui::PopID();
            if (hovered || IsInPointedMatch(kind, index)) {
                const float reach = Px(8);
                ImGui::GetWindowDrawList()->AddRectFilled({at.x - reach, at.y}, {at.x + width + reach, at.y + rowHeight}, UiColor::ScaleAlpha(Palette::BoxHover, ImGui::GetStyle().Alpha), Metrics::ControlRounding);
            }
            if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

            MatchFilter filter;
            if (kind == ChampionRecords) {
                const Archive::ChampionRecord& record = *recordRows.champions[index];
                ChampionRow(record, at, layout, grown);
                filter = {FilterKind::Champion, record.champion};
                if (hovered) recordPointing = {Pointed::Champion, 0, record.champion};
            } else if (kind == PlayerRecords) {
                const Archive::MetPlayer& person = *recordRows.players[index];
                PlayerRow(person, at, layout, grown);
                filter = {FilterKind::Player, person.name, person.id};
                if (hovered) recordPointing = {Pointed::Player, person.id};
            } else {
                const MapRecord& map = recordRows.maps[index];
                MapRow(map, at, layout, grown);
                filter = {FilterKind::Map, map.name};
                if (hovered) recordPointing = {Pointed::Map, 0, map.name};
            }
            // A row opens History on just its matches.
            if (!pressed) return;
            matchFilter = std::move(filter);
            matchSearch[0] = '\0';
            page = History;
        }

        // `whole` shows every row at once. Returns where the list ends.
        float RecordList(int kind, ImVec2 at, float width, bool whole = false) {
            const std::size_t count = RecordCount(kind);
            const auto columns = RecordColumns(kind);
            const float top = at.y + PartTitleHeight() + Px(4);
            if (count == 0) {
                PartTitle(at, width, columns.front().title);
                TextAt({at.x, top}, width, kind == PlayerRecords ? "Players you meet in more than one match show up here." : "Shows up once a match has a result.", Palette::TextMuted, false, 0.88f);
                return top + ImGui::GetTextLineHeight();
            }

            const float rowHeight = RecordRowHeight();
            const RecordLayout layout = LayOutRecords(kind, width);
            bool& opened = recordOpened[static_cast<std::size_t>(kind)];
            const bool shortened = !whole && count >= RowsAtRest + RowsWorthHiding;
            const std::size_t rows = shortened && !opened ? RowsAtRest : count;
            ImGui::PushID(kind);
            RecordHeader(kind, columns, layout, at);
            const std::string title = columns.front().title;
            PartNote(at, layout.Width(0), title, RecordNote(kind, count, layout.Width(0) - PartNoteLeft(title)));

            // Only the rows in view are drawn, however many players there are.
            const float viewTop = ImGui::GetWindowPos().y - top;
            const auto first = static_cast<std::size_t>((std::max)(0.0f, std::floor(viewTop / rowHeight)));
            const auto last = (std::min)(rows, static_cast<std::size_t>((std::max)(0.0f, std::ceil((viewTop + ImGui::GetWindowHeight()) / rowHeight))));
            // The rows' bars grow in one after the other, the first ones in view first.
            const float listAge = recordClock.lists[static_cast<std::size_t>(kind)];
            for (std::size_t index = first; index < last; ++index) {
                const float grown = Grown(listAge, 0.018f * static_cast<float>(index - first), 0.4f);
                RecordRow(kind, index, {at.x, top + rowHeight * static_cast<float>(index)}, width, layout, grown);
            }

            float foot = top + rowHeight * static_cast<float>(rows);
            if (shortened) {
                ImGui::SetCursorScreenPos({at.x, foot + Px(10)});
                const std::string label = opened ? "Show fewer" : "Show all " + Number(static_cast<double>(count));
                if (UiWidgets::Button(label.c_str())) opened = !opened;
                foot = ImGui::GetItemRectMax().y;
            }
            ImGui::PopID();
            return foot;
        }

        constexpr float TrendDayScale = 0.8f;

        // The days under the chart's result lines.
        float TrendDaysHeight() {
            return ImGui::GetTextLineHeight() * TrendDayScale + Px(5);
        }

        void TrendTooltip(const TrendMatch& match) {
            const Archive::MatchRow& row = *match.row;
            UiWidgets::BeginTooltip();
            ImGui::PushFont(OverlayMenuTheme::StrongFont(), 0.0f);
            ImGui::TextUnformatted((row.champion + " on " + DisplayMapName(row.map)).c_str());
            ImGui::PopFont();
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(Palette::TextMuted), "%s", Date(row.finishedAt).c_str());
            ImGui::TextUnformatted((Number(match.damagePerMinute) + " damage per minute").c_str());
            std::string result = ResultLabel(row.result);
            if (row.points >= 0) result += "  " + std::to_string(row.points) + " : " + std::to_string(row.otherPoints);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(ResultColor(row.result)), "%s", result.c_str());
            UiWidgets::EndTooltip();
        }

        // Your damage per minute in the last matches, the oldest first. Each bar is its match: the map over your
        // champion, with the result as the line under them, and it opens that match. Matches still to come have an
        // empty place. The bars rise one after the other as the page opens, and while the pointer is on something
        // only some of them are matches of, the others step back.
        void TrendChart(ImVec2 at, float width, float height) {
            constexpr float NumberScale = 0.8f;
            const float font = ImGui::GetFontSize();
            const float line = ImGui::GetTextLineHeight();
            const float alpha = ImGui::GetStyle().Alpha;
            const float barGap = Px(4);

            // As many of them as leave each its number.
            double highest = 1;
            for (const TrendMatch& match : recordRows.trend)
                highest = (std::max)(highest, match.damagePerMinute);
            const float narrowest = (std::max)(font * 2.2f, TextWidth(Number(highest), true, NumberScale) + Px(3));
            const auto fitting = static_cast<std::size_t>((std::max)(1.0f, std::floor((width + barGap) / narrowest)));
            const std::size_t places = (std::min)(fitting, Archive::TrendMatches);
            const auto matches = std::span<const TrendMatch>(recordRows.trend).last((std::min)(places, recordRows.trend.size()));
            const float pitch = (std::min)((width + barGap) / static_cast<float>(places), font * 3.4f);
            const float barWidth = std::floor(pitch - barGap);

            highest = 1;
            double sum = 0;
            for (const TrendMatch& match : matches) {
                highest = (std::max)(highest, match.damagePerMinute);
                sum += match.damagePerMinute;
            }
            // One match has no average to stand against.
            const bool averaged = matches.size() > 1;
            const double average = averaged ? sum / static_cast<double>(matches.size()) : 0;

            PartTitle(at, width, "Damage per minute", averaged ? "last " + std::to_string(matches.size()) + " matches" : std::string());
            constexpr float AverageStrength = 0.9f;
            auto* draw = ImGui::GetWindowDrawList();
            if (averaged) {
                const std::string averageText = "Average " + Number(average);
                const float averageTextY = PartSideY(at.y);
                RightText(at.x + width, averageTextY, averageText, Palette::TextMuted, false, PartSideScale);
                const float swatchRight = at.x + width - TextWidth(averageText, false, PartSideScale) - Px(6);
                const float swatchY = std::round(averageTextY + line * PartSideScale * 0.5f);
                draw->AddRectFilled({swatchRight - Px(10), swatchY}, {swatchRight, swatchY + 2}, UiColor::ScaleAlpha(Palette::Text, alpha * AverageStrength));
            }

            const float resultHeight = Px(3);
            const float foot = std::round(at.y + height - TrendDaysHeight());
            const float portraitTop = foot - resultHeight - Px(4) - barWidth;
            const float plotHeight = portraitTop - at.y - PartTitleHeight() - line * NumberScale - Px(6);
            const float averageY = std::round(portraitTop - plotHeight * static_cast<float>(average / highest));
            const float rounding = PortraitRounding(barWidth);
            for (std::size_t index = matches.size(); index < places; ++index) {
                const float x = std::round(at.x + pitch * static_cast<float>(index));
                const ImU32 color = UiColor::ScaleAlpha(Palette::Fill, alpha * 0.45f);
                draw->AddRectFilled({x, portraitTop}, {x + barWidth, portraitTop + barWidth}, color, rounding);
                draw->AddRectFilled({x, foot - resultHeight}, {x + barWidth, foot}, color, resultHeight * 0.5f);
            }

            const std::size_t firstPlace = recordRows.trend.size() - matches.size();
            const bool picking = recordPointed.kind != Pointed::Nothing;
            // Beside the one match under the pointer the others stay readable; a pick from the lists is a few of them.
            const float steppedBack = recordPointed.kind == Pointed::Match ? 0.5f : 0.22f;
            const TrendMatch* opened = nullptr;
            for (std::size_t index = 0; index < matches.size(); ++index) {
                const TrendMatch& match = matches[index];
                const float x = std::round(at.x + pitch * static_cast<float>(index));
                const float end = x + barWidth;
                const float whole = (std::min)(portraitTop - Px(3), std::round(portraitTop - plotHeight * static_cast<float>(match.damagePerMinute / highest)));
                const float risen = Grown(recordClock.page, 0.012f * static_cast<float>(index), 0.45f);
                const float top = std::round(portraitTop - (portraitTop - whole) * risen);
                const bool picked = IsPointedAt(match, firstPlace + index);
                ImGui::PushID(static_cast<int>(index));
                ImGui::SetCursorScreenPos({x, whole});
                if (ImGui::InvisibleButton("##match", {barWidth, foot - whole})) opened = &match;
                const bool hovered = ImGui::IsItemHovered();
                const float strength = SmoothAnimation(ImGui::GetID("##strength"), picked ? 1.0f : steppedBack, 16.0f);
                ImGui::PopID();
                if (hovered) recordPointing = {Pointed::Match, static_cast<int>(firstPlace + index)};

                const float shown = alpha * strength;
                ImGui::PushStyleVar(ImGuiStyleVar_Alpha, shown);
                if (top < portraitTop && !MapArt(match.picture, HudArt::MapCut::Whole, {x, top}, {end, portraitTop}, 1, rounding, ImDrawFlags_RoundCornersTop)) draw->AddRectFilled({x, top}, {end, portraitTop}, UiColor::ScaleAlpha(hovered ? Palette::FillHover : Palette::Fill, shown), rounding, ImDrawFlags_RoundCornersTop);
                Portrait(match.row->champion, {x, portraitTop}, barWidth, ImDrawFlags_RoundCornersBottom);
                // Only on the bars that reach it, so the line never runs through the number over a shorter one.
                if (averaged && top <= averageY - 2) draw->AddRectFilled({x, averageY - 1}, {end, averageY + 1}, UiColor::ScaleAlpha(Palette::Text, shown * AverageStrength));
                draw->AddRectFilled({x, foot - resultHeight}, {end, foot}, UiColor::ScaleAlpha(ResultColor(match.row->result), shown), resultHeight * 0.5f);
                const ImU32 numberColor = hovered || (picking && picked) ? Palette::Text : Palette::TextMuted;
                CenterText(x - barGap, barWidth + barGap * 2, top - line * NumberScale - Px(2), Number(match.damagePerMinute), UiColor::ScaleAlpha(numberColor, risen), true, NumberScale);
                ImGui::PopStyleVar();
                if (hovered) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    TrendTooltip(match);
                }
            }

            // The day under its first match, where there is room; the newest days get theirs first.
            float free = at.x + width;
            for (std::size_t index = matches.size(); index-- > 0;) {
                const std::string& day = matches[index].day;
                if (index > 0 && matches[index - 1].day == day) continue;
                const float x = std::round(at.x + pitch * static_cast<float>(index));
                const float dayWidth = TextWidth(day, false, TrendDayScale);
                if (x + dayWidth > (std::max)(free, x + barWidth)) continue;
                TextAt({x, foot + Px(5)}, dayWidth + 2, day, Palette::TextFaint, false, TrendDayScale);
                free = x - Px(8);
            }

            if (opened) OpenSaved(*opened->row, Scoreboard);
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
                            const bool backdrop = MapArt(item->picture, HudArt::MapCut::Band, rowMin, rowMax, rowHovered || isViewing ? 0.3f : 0.15f, Metrics::ControlRounding);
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
        if (archive->wins + archive->losses == 0) {
            if (archive->complete) EmptyRecord(width);
            return;
        }

        SortRecordRows();
        RunRecordClock();
        recordPointed = std::exchange(recordPointing, {});
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const float font = ImGui::GetFontSize();
        const ImVec2 at(origin.x, origin.y + std::round(font * 1.2f));
        const float between = std::round(font * 3.4f);
        const float below = std::round(font * 2.2f);

        // The win rate and the maps in a slim column, the chart and the longer lists in the wide one beside it.
        const float slim = (std::max)(RecordListWidth(MapColumns), std::floor(width * 0.27f));
        const float right = at.x + slim + between;
        const float wide = width - slim - between;
        const float summaryHeight = std::round(font * 13.4f);
        const float lift = Px(10);
        PartTitle({at.x, at.y - lift}, slim, "Win rate");
        // One match is no run yet.
        if (const int run = archive->run; std::abs(run) > 1) RightText(at.x + slim, PartSideY(at.y - lift), std::to_string(std::abs(run)) + (run > 0 ? " wins in a row" : " losses in a row"), run > 0 ? Palette::Success : Palette::Danger, false, PartSideScale);
        const float underTitle = PartTitleHeight() - lift + Px(4);
        // It ends with the chart's bars, not the days under them.
        RecordSummary({at.x, at.y + underTitle}, slim, summaryHeight - TrendDaysHeight() - underTitle);
        TrendChart({right, at.y - lift}, wide, summaryHeight + lift);
        const float listsTop = at.y + summaryHeight + below;

        const bool sideBySide = wide >= RecordListWidth(ChampionColumns);
        const ImVec2 longLists(sideBySide ? right : at.x, listsTop);
        const float longWidth = sideBySide ? wide : width;
        float foot = RecordList(ChampionRecords, longLists, longWidth);
        foot = RecordList(PlayerRecords, {longLists.x, foot + below}, longWidth);

        // There are few enough maps to show them all beside the two longer lists.
        const float mapsFoot = RecordList(MapRecords, {at.x, sideBySide ? listsTop : foot + below}, sideBySide ? slim : width, sideBySide);

        ImGui::SetCursorScreenPos(origin);
        ImGui::Dummy({width, (std::max)(foot, mapsFoot) - origin.y});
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
