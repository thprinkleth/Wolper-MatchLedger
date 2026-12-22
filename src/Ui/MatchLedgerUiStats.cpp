#include "Ui/MatchLedgerUiCommon.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <string_view>
#include <vector>

#include "src/Overlay/UiFeedback.h"

namespace MatchLedger::Ui::Detail {

    namespace {
        constexpr const char* Groups[] = {"Fighting", "Helping", "Staying alive", "Aim and activity"};
        constexpr int GroupCount = static_cast<int>(std::size(Groups));

        constexpr float TitleScale = 0.89f;
        constexpr float TallestRow = 48;

        bool Counts(const Category& c, const Player& p) {
            return !c.eligible || c.eligible(p);
        }

        struct StatColumn {
            const Category* category = nullptr;
            int index = 0;
            // The range of the values that count, for each cell's shade.
            double lowest = 0;
            double highest = 0;
            bool any = false;
        };

        std::vector<StatColumn> GroupColumns(const Snapshot& s) {
            std::vector<StatColumn> columns;
            const auto categories = Categories();
            for (int index = 0; index < static_cast<int>(categories.size()); ++index) {
                const Category& c = categories[static_cast<std::size_t>(index)];
                if (std::string_view(c.group) != Groups[statsGroup]) continue;
                StatColumn column{&c, index};
                for (const auto& [id, p] : s.players) {
                    if (!Counts(c, p)) continue;
                    const double value = c.value(p);
                    column.lowest = column.any ? (std::min)(column.lowest, value) : value;
                    column.highest = column.any ? (std::max)(column.highest, value) : value;
                    column.any = true;
                }
                columns.push_back(column);
            }
            return columns;
        }

        // How good a value is next to the others in its column, from 0 (the worst) to 1 (the best); in the middle when
        // they are all the same.
        double Standing(const StatColumn& column, double value) {
            if (!column.any || column.highest <= column.lowest) return 0.5;
            const double share = (value - column.lowest) / (column.highest - column.lowest);
            return column.category->lowerIsBetter ? 1.0 - share : share;
        }

        void SortByStat(std::vector<const Player*>& rows) {
            const auto categories = Categories();
            if (statsSort < 0 || statsSort >= static_cast<int>(categories.size())) return;
            const Category& c = categories[static_cast<std::size_t>(statsSort)];
            std::stable_sort(rows.begin(), rows.end(), [&c](const Player* a, const Player* b) {
                if (Counts(c, *a) != Counts(c, *b)) return Counts(c, *a);
                return c.lowerIsBetter ? c.value(*a) < c.value(*b) : c.value(*a) > c.value(*b);
            });
        }

        struct TableLayout {
            float nameWidth = 0;
            float cell = 0;
            float headerHeight = 0;
            float teamHeight = 0;
            float rowHeight = 0;

            float CellLeft(float x, std::size_t index) const {
                return x + nameWidth + cell * static_cast<float>(index);
            }
        };

        // A title broken at its spaces into lines no wider than `width`, where its words allow.
        std::vector<std::string> TitleLines(std::string_view title, float width) {
            std::vector<std::string> lines;
            while (!title.empty()) {
                const std::size_t space = title.find(' ');
                const std::string word(title.substr(0, space));
                title = space == std::string_view::npos ? std::string_view{} : title.substr(space + 1);
                if (!lines.empty() && TextWidth(lines.back() + " " + word, true, TitleScale) <= width)
                    lines.back() += " " + word;
                else
                    lines.push_back(word);
            }
            return lines;
        }

        float TitleRoom(float cell) {
            return cell - Px(8);
        }

        float HeaderHeight(const std::vector<StatColumn>& columns, float cell) {
            std::size_t lines = 1;
            for (const StatColumn& column : columns)
                lines = (std::max)(lines, TitleLines(column.category->title, TitleRoom(cell)).size());
            return ImGui::GetTextLineHeight() * static_cast<float>(lines) + Px(10);
        }

        // The titles, centred over their columns, sort both teams by a stat and back.
        void HeaderRow(const std::vector<StatColumn>& columns, const TableLayout& layout, ImVec2 at) {
            const float line = ImGui::GetTextLineHeight();
            for (std::size_t index = 0; index < columns.size(); ++index) {
                const StatColumn& column = columns[index];
                const Category& c = *column.category;
                const bool sorted = statsSort == column.index;
                const float left = layout.CellLeft(at.x, index);
                ImGui::PushID(column.index);
                ImGui::SetCursorScreenPos({left, at.y});
                if (ImGui::InvisibleButton("##sort", {layout.cell, layout.headerHeight})) {
                    statsSort = sorted ? -1 : column.index;
                    UiFeedback::Play(UiFeedback::Sound::Click);
                }
                ImGui::PopID();
                const bool hovered = ImGui::IsItemHovered();
                if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

                const auto lines = TitleLines(c.title, TitleRoom(layout.cell));
                float y = at.y + layout.headerHeight - Px(5) - line * static_cast<float>(lines.size());
                for (const std::string& text : lines) {
                    CenterText(left, layout.cell, y, text, sorted || hovered ? Palette::Text : Palette::TextMuted, true, TitleScale);
                    y += line;
                }
                if (sorted) SortMark({left + (layout.cell + TextWidth(lines.back(), true, TitleScale)) * 0.5f + Px(7), y - line * 0.55f}, c.lowerIsBetter);
            }
        }

        // The team's name, and its total under each stat that adds up.
        void TeamRow(const Snapshot& s, bool first, const std::vector<const Player*>& members, const std::vector<StatColumn>& columns, const TableLayout& layout, ImVec2 at) {
            const float textY = at.y + layout.teamHeight - ImGui::GetTextLineHeight() * TitleScale - Px(5);
            PanelLabel({at.x, textY}, SideName(s, first), first ? AllyColor : EnemyColor);
            for (std::size_t index = 0; index < columns.size(); ++index) {
                const Category& c = *columns[index].category;
                if (!c.sums) continue;
                double total = 0;
                for (const Player* p : members)
                    if (Counts(c, *p)) total += c.value(*p);
                CenterText(layout.CellLeft(at.x, index), layout.cell, textY, c.count ? Number(total) : Compact(total), Palette::TextMuted, true, TitleScale);
            }
        }

        void PlayerRow(const Player& p, const std::vector<StatColumn>& columns, const TableLayout& layout, ImVec2 at, float width) {
            TableRow(at, {width, layout.rowHeight}, p.local ? UiColor::ScaleAlpha(Palette::Fill, 0.45f) : 0);
            const float icon = layout.rowHeight - 2;
            Portrait(p.champion, {at.x, at.y + 1}, icon);
            const float nameX = icon + Px(12);
            WhoCell(p, {at.x + nameX, at.y}, layout.nameWidth - nameX, layout.rowHeight);

            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            const float textY = at.y + std::round((layout.rowHeight - ImGui::GetTextLineHeight()) * 0.5f);
            const float inset = Px(2);
            for (std::size_t index = 0; index < columns.size(); ++index) {
                const StatColumn& column = columns[index];
                const Category& c = *column.category;
                const float left = layout.CellLeft(at.x, index);
                if (!Counts(c, p)) {
                    CenterText(left, layout.cell, textY, "-", Palette::TextFaint);
                    continue;
                }
                // A heat map running from red behind the column's worst value through amber to green behind its best,
                // strongest at the ends so the middle doesn't turn to mud.
                const auto standing = static_cast<float>(Standing(column, c.value(p)));
                const bool best = column.any && standing >= 0.999f && column.highest > column.lowest;
                const ImU32 shade = standing < 0.5f ? UiColor::Lerp(Palette::Danger, Palette::Warning, standing * 2) : UiColor::Lerp(Palette::Warning, Palette::Success, standing * 2 - 1);
                const float strength = 0.15f + 0.17f * std::abs(standing * 2 - 1);
                draw->AddRectFilled({left + inset, at.y + inset}, {left + layout.cell - inset, at.y + layout.rowHeight - inset}, UiColor::ScaleAlpha(shade, alpha * strength), Metrics::ControlRounding);
                CenterText(left, layout.cell, textY, CategoryText(c, p, false), Palette::Text, best);
            }

            ImGui::SetCursorScreenPos(at);
            ImGui::PushID(p.id);
            if (ImGui::InvisibleButton("##open", {width, layout.rowHeight})) OpenPlayer(p.id);
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            ImGui::PopID();
        }

    } // namespace

    void StatsPage(const Snapshot& s) {
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        const float room = UiWidgets::PageRoom();
        statsGroup = std::clamp(statsGroup, 0, GroupCount - 1);
        if (UiWidgets::RingWords("statsGroup", Groups, GroupCount, &statsGroup)) statsSort = -1;
        const float groupsHeight = ImGui::GetItemRectSize().y;

        const auto columns = GroupColumns(s);
        auto teams = TeamRows(s);
        const auto rows = static_cast<float>((std::max)(std::size_t{1}, teams[0].size() + teams[1].size()));
        const float sides = teams[1].empty() ? 1.0f : 2.0f;
        TableLayout layout;
        layout.teamHeight = ImGui::GetTextLineHeight() + Px(12);
        // With room for the tallest row's portrait, so the columns stand still as rows change their height.
        layout.nameWidth = Px(TallestRow) + NameWidth(teams) + Px(16);
        layout.cell = (width - layout.nameWidth) / static_cast<float>((std::max)(std::size_t{1}, columns.size()));
        layout.headerHeight = HeaderHeight(columns, layout.cell);
        layout.rowHeight = std::clamp(std::floor((room - groupsHeight - layout.headerHeight - layout.teamHeight * sides) / rows), Px(26), Px(TallestRow));

        float y = at.y + groupsHeight;
        HeaderRow(columns, layout, {at.x, y});
        y += layout.headerHeight;
        for (std::size_t side = 0; side < teams.size(); ++side) {
            if (teams[side].empty()) continue;
            TeamRow(s, side == 0, teams[side], columns, layout, {at.x, y});
            y += layout.teamHeight;
            SortByStat(teams[side]);
            for (const Player* p : teams[side]) {
                PlayerRow(*p, columns, layout, {at.x, y}, width);
                y += layout.rowHeight;
            }
        }
        ImGui::SetCursorScreenPos(at);
        ImGui::Dummy({width, y - at.y});
    }

} // namespace MatchLedger::Ui::Detail
