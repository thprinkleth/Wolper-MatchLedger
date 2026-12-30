#include "Ui/MatchLedgerUiCommon.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace MatchLedger::Ui::Detail {

    namespace {
        constexpr const char* Groups[] = {"Fighting", "Helping", "Staying alive", "Aim and activity"};
        constexpr int GroupCount = static_cast<int>(std::size(Groups));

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

        std::vector<const Player*> TeamPlayers(const Snapshot& s, int team) {
            std::vector<const Player*> rows;
            for (const auto& [id, p] : s.players)
                if (p.team == team) rows.push_back(&p);
            const auto categories = Categories();
            if (statsSort < 0 || statsSort >= static_cast<int>(categories.size())) return rows;
            const Category& c = categories[static_cast<std::size_t>(statsSort)];
            std::stable_sort(rows.begin(), rows.end(), [&c](const Player* a, const Player* b) {
                if (Counts(c, *a) != Counts(c, *b)) return Counts(c, *a);
                return c.lowerIsBetter ? c.value(*a) < c.value(*b) : c.value(*a) > c.value(*b);
            });
            return rows;
        }

        struct TableLayout {
            float nameWidth = 0;
            float cell = 0;
            float padding = 0;
            float headerHeight = 0;
            float rowHeight = 0;
            float teamHeight = 0;
        };

        float CellLeft(const TableLayout& layout, float x, std::size_t index) {
            return x + layout.nameWidth + layout.cell * static_cast<float>(index);
        }

        void HeaderRow(const std::vector<StatColumn>& columns, const TableLayout& layout, float width) {
            const auto at = ImGui::GetCursorScreenPos();
            for (std::size_t index = 0; index < columns.size(); ++index) {
                const StatColumn& column = columns[index];
                const Category& c = *column.category;
                const bool sorted = statsSort == column.index;
                const float left = CellLeft(layout, at.x, index);
                // Centred over the column's cells.
                const float titleWidth = (std::min)(TextWidth(c.title, true, 0.89f) + 2 + (sorted ? Px(10) : 0.0f), layout.cell - Px(8));
                ImGui::PushID(column.index);
                if (SortHeader("##sort", {left + (layout.cell - titleWidth) * 0.5f, at.y}, {titleWidth, layout.headerHeight}, c.title, sorted, c.lowerIsBetter, false)) statsSort = sorted ? -1 : column.index;
                ImGui::PopID();
            }
            Hairline({at.x, at.y + layout.headerHeight}, width);
            ImGui::SetCursorScreenPos({at.x, at.y + layout.headerHeight});
        }

        // The team's name, and its total under each stat that adds up.
        void TeamRow(const Snapshot& s, int team, bool first, const std::vector<StatColumn>& columns, const TableLayout& layout) {
            const auto at = ImGui::GetCursorScreenPos();
            const float line = ImGui::GetTextLineHeight();
            const float textY = at.y + (layout.teamHeight - line * 0.93f) * 0.5f + Px(1);
            PanelLabel({at.x + layout.padding, textY + line * 0.02f}, SideName(s, first), first ? AllyColor : EnemyColor);
            for (std::size_t index = 0; index < columns.size(); ++index) {
                const Category& c = *columns[index].category;
                if (!c.sums) continue;
                double total = 0;
                for (const auto& [id, p] : s.players)
                    if (p.team == team && Counts(c, p)) total += c.value(p);
                CenterText(CellLeft(layout, at.x, index), layout.cell, textY, c.count ? Number(total) : Compact(total), Palette::TextMuted, true, 0.93f);
            }
            ImGui::SetCursorScreenPos({at.x, at.y + layout.teamHeight});
        }

        void PlayerRow(const Snapshot& s, const Player& p, std::size_t row, const std::vector<StatColumn>& columns, const TableLayout& layout, float width) {
            const auto at = ImGui::GetCursorScreenPos();
            const float line = ImGui::GetTextLineHeight();
            const float textY = at.y + (layout.rowHeight - line) * 0.5f;
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            const ImVec2 end(at.x + width, at.y + layout.rowHeight);
            const bool hovered = ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(at, end);
            if (hovered)
                draw->AddRectFilled(at, end, UiColor::ScaleAlpha(Palette::BoxHover, alpha), Metrics::ControlRounding);
            else if (row % 2 == 1)
                draw->AddRectFilled(at, end, UiColor::ScaleAlpha(Palette::Fill, alpha * 0.3f), Metrics::ControlRounding);

            const float icon = Px(26);
            Portrait(p.champion, {at.x + layout.padding, at.y + (layout.rowHeight - icon) * 0.5f}, icon);
            const float nameX = at.x + layout.padding + icon + Px(10);
            WhoCell(s, p, {nameX, at.y}, at.x + layout.nameWidth - nameX - Px(10), layout.rowHeight);

            const float inset = Px(3);
            for (std::size_t index = 0; index < columns.size(); ++index) {
                const StatColumn& column = columns[index];
                const Category& c = *column.category;
                const float left = CellLeft(layout, at.x, index);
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
            if (ImGui::InvisibleButton("##open", {layout.nameWidth, layout.rowHeight})) OpenPlayer(p.id);
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            ImGui::PopID();
            ImGui::SetCursorScreenPos({at.x, end.y});
        }

        // The choice between the groups of stats, at the head of the table's own box. Returns the height it takes.
        float GroupPicker(float inset, float width) {
            const auto at = ImGui::GetCursorScreenPos();
            float segmentWidth = 0;
            for (const char* group : Groups)
                segmentWidth = (std::max)(segmentWidth, TextWidth(group, true) + ImGui::GetFontSize() * 1.6f);
            int group = statsGroup;
            ImGui::SetCursorScreenPos({at.x + inset, at.y + Px(12)});
            if (UiWidgets::Segmented("statsGroup", Groups, GroupCount, &group, (std::min)(width - inset * 2, segmentWidth * GroupCount))) {
                statsGroup = group;
                statsSort = -1;
            }
            const float height = ImGui::GetItemRectMax().y - at.y;
            ImGui::SetCursorScreenPos({at.x, at.y + height});
            ImGui::Dummy({0, 0});
            return height;
        }

    } // namespace

    void StatsPage(const Snapshot& s) {
        const float width = ImGui::GetContentRegionAvail().x;
        statsGroup = std::clamp(statsGroup, 0, GroupCount - 1);
        const auto boxAt = ImGui::GetCursorScreenPos();
        const float boxHeight = BeginCardsToFoot();
        const ImGuiWindow* menu = ImGui::GetCurrentWindow()->RootWindow;
        const float aboveDock = (std::min)(boxHeight, menu->Pos.y + menu->Size.y - Metrics::DockHeight - boxAt.y);
        PanelBox(boxAt, {width, boxHeight});
        UiWidgets::PrepareSmoothScroll("stats");
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {Px(8), 0});
        const bool open = ImGui::BeginChild("stats", {width, boxHeight}, ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
        ImGui::PopStyleVar();
        UiWidgets::FinishSmoothScroll();
        if (open) {
            TableLayout layout;
            layout.padding = Px(10);
            const float inner = ScrollInner();
            const float groupsHeight = GroupPicker(layout.padding, inner);
            const auto columns = GroupColumns(s);
            layout.nameWidth = Px(240);
            layout.cell = (inner - layout.nameWidth) / static_cast<float>((std::max)(std::size_t{1}, columns.size()));
            layout.headerHeight = Px(34);
            layout.teamHeight = Px(30);
            // Rows shrink so everyone fits above the dock: the groups, the header, two team rows, and the end.
            const float fixed = groupsHeight + layout.headerHeight + 2 * layout.teamHeight + Px(10) + ImGui::GetStyle().ItemSpacing.y;
            const float fit = s.players.empty() ? Px(40) : std::floor((aboveDock - fixed) / static_cast<float>(s.players.size()));
            layout.rowHeight = std::clamp(fit, Px(30), Px(42));
            HeaderRow(columns, layout, inner);
            const auto [first, second] = Sides(s);
            for (const auto& [team, isFirst] : {std::pair{first, true}, std::pair{second, false}}) {
                if (team < 0) continue;
                const auto rows = TeamPlayers(s, team);
                if (rows.empty()) continue;
                TeamRow(s, team, isFirst, columns, layout);
                for (std::size_t row = 0; row < rows.size(); ++row)
                    PlayerRow(s, *rows[row], row, columns, layout, inner);
            }
            ImGui::Dummy({inner, Px(6)});
        }
        EndScrollList(true);
        EndPageToFoot();
    }

} // namespace MatchLedger::Ui::Detail
