#include "Ui/MatchLedgerUiCommon.h"

#include <algorithm>
#include <cmath>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "src/Overlay/ChampionPortraits.h"

namespace MatchLedger::Ui::Detail {

    namespace {
        constexpr const char* Groups[] = {"Fighting", "Helping", "Staying alive", "Aim and activity", "Rankings"};
        constexpr int GroupCount = static_cast<int>(std::size(Groups));

        std::string PodiumValue(const Category& c, const Player& p) {
            return std::string_view(c.title) == "Distance" ? Distance(p.distance) : CategoryText(c, p, false);
        }

        void Winner(const Snapshot& s, const RankingCategory& category, const Player* player, ImVec2 at, float width, float height, float hover) {
            const auto& c = category.stat;
            const float pad = (std::min)(Px(14), std::round(height * 0.1f));
            const float alpha = ImGui::GetStyle().Alpha;
            const float right = at.x + width;
            const float bottom = at.y + height;
            auto* draw = ImGui::GetWindowDrawList();
            const auto tint = UiColor::Lerp(Palette::BoxBg, category.color, 0.18f + hover * 0.1f);
            draw->AddRectFilled(at, {right, bottom}, UiColor::ScaleAlpha(tint, alpha), Metrics::CardRounding, ImDrawFlags_RoundCornersTop);
            float textWidth = width - pad * 2;
            if (player) {
                if (const auto portrait = ChampionPortraits::Get(player->champion)) {
                    const float size = height;
                    const float left = right - size;
                    const float top = at.y;
                    draw->AddImageRounded(portrait, {left, top}, {right, bottom}, {0, 0}, {1, 1}, UiColor::ScaleAlpha(IM_COL32_WHITE, alpha), Metrics::CardRounding, ImDrawFlags_RoundCornersTopRight);
                    const auto solid = UiColor::ScaleAlpha(tint, alpha);
                    const auto clear = UiColor::ScaleAlpha(tint, 0);
                    draw->AddRectFilledMultiColor({left, top}, {left + size * 0.55f, bottom}, solid, clear, clear, solid);
                    textWidth = left - at.x - pad + size * 0.12f;
                }
            }

            const float x = at.x + pad;
            TextAt({x, at.y + pad}, textWidth, c.title, category.color, true, 1.12f);
            if (!player) {
                TextAt({x, at.y + height * 0.45f}, textWidth, "No qualifying players yet", Palette::TextMuted);
                if (c.note) TextAt({x, bottom - pad - ImGui::GetFontSize()}, textWidth, c.note, Palette::TextMuted);
                return;
            }

            const auto value = PodiumValue(c, *player);
            TextAt({x, at.y + height * 0.5f - ImGui::GetFontSize() * 1.14f}, textWidth, value, Palette::Text, true, 2.15f);
            const float y = bottom - pad - PillHeight();
            const float badge = DrawPill({x, y}, "#1", Palette::Text, TeamColor(s, *player), 0.65f, true);
            TextAt({x + badge + Px(7), y + (PillHeight() - ImGui::GetFontSize()) * 0.5f}, textWidth - badge - Px(7), PlayerName(s, *player), NameColor(*player), true);
        }

        void RunnerUp(const Snapshot& s, const RankingCategory& category, const Player& player, int place, double best, ImVec2 at, float width, float height, float hover) {
            const float pad = Px(14);
            const float center = at.y + height * 0.5f;
            const float portrait = (std::min)(Px(35), height - Px(8));
            const float top = center - portrait * 0.5f;
            const float x = at.x + pad + Px(26);
            const float textX = x + portrait + Px(10);
            const float right = at.x + width - pad;
            const auto& c = category.stat;
            const auto value = PodiumValue(c, player);
            if (hover > 0.01f) ImGui::GetWindowDrawList()->AddRectFilled(at, {at.x + width, at.y + height}, UiColor::ScaleAlpha(category.color, 0.10f * hover * ImGui::GetStyle().Alpha), Metrics::ControlRounding);
            TextAt({at.x + pad, center - ImGui::GetFontSize() * 0.5f}, Px(24), place == 2 ? "#2" : "#3", Palette::TextMuted, true, 0.9f);
            TeamPortrait(s, player, {x, top}, portrait);
            const float y = center - Px(13);
            TextAt({textX, y}, right - textX - TextWidth(value, true) - Px(8), PlayerName(s, player), NameColor(player), true);
            RightText(right, y, value, category.color, true);
            Bar({textX, center + Px(8)}, right - textX, c.value(player), best, category.color, Px(4));
        }

        void Podium(const Snapshot& s, const RankingCategory& category, ImVec2 at, float width, float height) {
            const auto& c = category.stat;
            const auto leaders = Ranked(s, c, MaximumPlayers, false);
            const float banner = std::round((std::min)(height * 0.52f, width * 0.44f));
            const float row = (height - banner - Px(8)) * 0.5f;
            ImGui::PushID(c.title);
            bool showStandings = false;
            if (leaders.empty()) Winner(s, category, nullptr, at, width, banner, 0);
            for (int i = 0; i < (std::min)(3, static_cast<int>(leaders.size())); ++i) {
                const auto& player = *leaders[i];
                const ImVec2 origin(at.x, i == 0 ? at.y : at.y + banner + Px(4) + (i - 1) * row);
                ImGui::PushID(i);
                ImGui::SetCursorScreenPos(origin);
                if (ImGui::InvisibleButton("##player", {width, i == 0 ? banner : row})) OpenPlayer(player.id);
                const bool hovered = ImGui::IsItemHovered();
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) showStandings = true;
                if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                const float hover = SmoothAnimation(ImGui::GetItemID(), hovered ? 1.0f : 0.0f, 18.0f);
                if (i == 0)
                    Winner(s, category, &player, origin, width, banner, hover);
                else
                    RunnerUp(s, category, player, i + 1, c.value(*leaders.front()), origin, width, row, hover);
                ImGui::PopID();
            }
            PanelRim(at, {width, height});
            ImGui::PopID();

            if (!showStandings) return;
            ImGui::BeginTooltip();
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(category.color), "%s", c.title);
            if (c.note) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", c.note);
            }

            const float rowWidth = Px(250);
            const float rankWidth = Px(22);
            const float rowHeight = LineIcon() + 2;
            int rank = 0;
            for (const auto* player : leaders) {
                const auto pos = ImGui::GetCursorScreenPos();
                const float y = pos.y + (rowHeight - ImGui::GetTextLineHeight()) * 0.5f;
                const auto value = CategoryText(c, *player, true);
                TextAt({pos.x, y}, rankWidth, std::to_string(++rank), Palette::TextMuted, true);
                PlayerCell(s, *player, {pos.x + rankWidth, pos.y}, rowWidth - rankWidth - TextWidth(value, true) - Px(10), rowHeight);
                RightText(pos.x + rowWidth, y, value, category.color, true);
                ImGui::Dummy({rowWidth, rowHeight});
            }
            ImGui::EndTooltip();
        }

        void Rankings(const Snapshot& s, float available) {
            const auto categories = RankingCategories();
            const auto at = ImGui::GetCursorScreenPos();
            const float gap = Px(14);
            const float width = ScrollInner() - Px(20);
            const int columns = std::clamp(static_cast<int>((width + gap) / (Px(222) + gap)), 1, 4);
            const float cell = std::floor((width - gap * (columns - 1)) / columns);
            const int count = static_cast<int>(categories.size());
            const int rows = (count + columns - 1) / columns;
            const float height = std::clamp(std::floor((available - gap) / rows - gap), Px(163), Px(280));
            for (int i = 0; i < count; ++i) {
                const ImVec2 origin(at.x + Px(10) + (cell + gap) * (i % columns), at.y + gap + (height + gap) * (i / columns));
                if (ImGui::IsRectVisible(origin, {origin.x + cell, origin.y + height})) Podium(s, categories[i], origin, cell, height);
            }
            ImGui::SetCursorScreenPos(at);
            ImGui::Dummy({width, (height + gap) * rows});
        }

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

        void StatsTable(const Snapshot& s, float inner, float groupsHeight, float aboveDock) {
            TableLayout layout;
            layout.padding = Px(10);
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

    } // namespace

    std::span<const RankingCategory> RankingCategories() {
        static const Category actions{"Actions per minute", nullptr, "Aim and activity", [](const Player& p) { return p.ActionsPerMinute(); }, nullptr, true};
        static const RankingCategory categories[] = {
            {CategoryNamed("Damage"), Palette::Hue::Coral}, {CategoryNamed("Healing"), Palette::Hue::Green}, {CategoryNamed("Kills"), Palette::Hue::Orange}, {CategoryNamed("Shielding"), Palette::Hue::Sky}, {CategoryNamed("Hit rate"), Palette::Hue::Teal}, {CategoryNamed("Headshot rate"), Palette::Hue::Pink}, {CategoryNamed("Distance"), Palette::Hue::Violet}, {actions, Palette::Hue::Yellow},
        };
        return categories;
    }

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
            const float inner = ScrollInner();
            const float groupsHeight = GroupPicker(Px(10), inner);
            if (statsGroup == GroupCount - 1)
                Rankings(s, aboveDock - groupsHeight - ImGui::GetStyle().ItemSpacing.y);
            else
                StatsTable(s, inner, groupsHeight, aboveDock);
        }
        EndScrollList(true);
        EndPageToFoot();
    }

} // namespace MatchLedger::Ui::Detail
