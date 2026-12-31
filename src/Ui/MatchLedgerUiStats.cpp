#include "Ui/MatchLedgerUiCommon.h"

#include <algorithm>
#include <cmath>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace MatchLedger::Ui::Detail {

    namespace {
        constexpr const char* Groups[] = {"Fighting", "Helping", "Staying alive", "Aim and activity", "Rankings"};
        constexpr int GroupCount = static_cast<int>(std::size(Groups));

        std::string RankedValue(const Category& c, const Player& p) {
            return std::string_view(c.title) == "Distance" ? Distance(p.distance) : CategoryText(c, p, true);
        }

        // Opens the player on a click and returns whether they are pointed at.
        bool PlayerArea(const Player& player, ImVec2 at, ImVec2 size) {
            ImGui::SetCursorScreenPos(at);
            ImGui::PushID(player.id);
            // On the press, as an opening card moves its rows from under the pointer before the release.
            if (ImGui::InvisibleButton("##player", size, ImGuiButtonFlags_PressedOnClick)) OpenPlayer(player.id);
            ImGui::PopID();
            const bool hovered = ImGui::IsItemHovered();
            if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            return hovered;
        }

        constexpr std::size_t PodiumPlaces = 3;

        // The first three on their steps, the second to the left of the first and the third to the right.
        void Podium(const Snapshot& s, const RankingCategory& category, const std::vector<const Player*>& ranked, ImVec2 at, float width, float height) {
            struct Place {
                std::size_t number;
                // Shares of the podium's height.
                float step;
                float portrait;
                float tint;
                float valueScale;
            };
            constexpr Place Places[PodiumPlaces] = {{2, 0.39f, 0.40f, 0.30f, 1.05f}, {1, 0.51f, 0.49f, 0.46f, 1.25f}, {3, 0.32f, 0.35f, 0.20f, 1.0f}};
            constexpr float EmptyTint = 0.05f;
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            const float font = ImGui::GetFontSize();
            const float gap = Px(4);
            const float seat = std::floor((width - gap * 2) / PodiumPlaces);
            const float bottom = at.y + height;
            float left = at.x;
            for (const auto& place : Places) {
                const Player* player = place.number <= ranked.size() ? ranked[place.number - 1] : nullptr;
                const float top = std::round(bottom - height * place.step);
                const float portrait = std::round((std::min)(height * place.portrait, seat * 0.86f));
                const bool hovered = player && PlayerArea(*player, {left, top - portrait}, {seat, bottom - top + portrait});
                const ImU32 ground = UiColor::Lerp(Palette::BoxBg, category.color, player ? place.tint + (hovered ? 0.08f : 0.0f) : EmptyTint);
                draw->AddRectFilled({left, top}, {left + seat, bottom}, UiColor::ScaleAlpha(ground, alpha), Metrics::ControlRounding, ImDrawFlags_RoundCornersTop);
                if (player) {
                    const float pictureX = std::round(left + (seat - portrait) * 0.5f);
                    TeamPortrait(s, *player, {pictureX, top - portrait}, portrait, false, ImDrawFlags_RoundCornersTop);
                    const std::string name = PlayerName(s, *player);
                    const float inner = seat - Px(6);
                    const float nameScale = std::clamp((inner - 2) / TextWidth(name, true), 0.75f, 0.88f);
                    CenterText(left + Px(3), inner, top + Px(6), name, NameColor(*player), true, nameScale);
                    CenterText(left + Px(3), inner, top + Px(6) + font * 1.15f, RankedValue(category.stat, *player), Palette::Text, true, place.valueScale);
                }
                left += seat + gap;
            }
        }

        // Everyone behind the podium: a line of portraits with their values, which `open` turns into a row for each.
        void Runners(const Snapshot& s, const RankingCategory& category, const std::vector<const Player*>& ranked, ImVec2 at, float width, float icon, float stripHeight, float row, float open) {
            constexpr std::size_t RunnersInFullMatch = 7;
            constexpr float StripScale = 0.78f;
            const auto between = [open](float shut, float opened) { return shut + (opened - shut) * open; };
            const float step = width / static_cast<float>((std::max)(RunnersInFullMatch, ranked.size() - PodiumPlaces));
            const float line = ImGui::GetTextLineHeight();
            const float rankWidth = Px(22);
            const float nameX = at.x + rankWidth + icon + Px(8);
            const float barHeight = Px(3);
            const float barGap = Px(2);
            const float nameY = (row - line - barGap - barHeight) * 0.5f;
            // Full bars are the first place's value, so they show the distance to the podium too.
            const double best = category.stat.value(*ranked.front());
            for (std::size_t i = PodiumPlaces; i < ranked.size(); ++i) {
                const Player& player = *ranked[i];
                const auto index = static_cast<float>(i - PodiumPlaces);
                const ImVec2 from(at.x + between(step * index, 0), at.y + between(0, row * index));
                const ImVec2 size(between(step, width), between(stripHeight, row));
                if (PlayerArea(player, from, size)) ImGui::GetWindowDrawList()->AddRectFilled({from.x - Px(4), from.y}, {from.x + size.x + Px(4), from.y + size.y}, UiColor::ScaleAlpha(Palette::Fill, ImGui::GetStyle().Alpha), Metrics::ControlRounding);
                const float portraitX = std::round(from.x + between((step - icon) * 0.5f, rankWidth));
                TeamPortrait(s, player, {portraitX, std::round(from.y + between(0, (row - icon) * 0.5f))}, icon);

                const std::string value = RankedValue(category.stat, player);
                const float scale = between(StripScale, 1);
                const float shutX = at.x + step * (index + 0.5f) - TextWidth(value, true, StripScale) * 0.5f;
                const float valueX = between(shutX, at.x + width - TextWidth(value, true) - 2);
                TextAt({valueX, from.y + between(icon + Px(2), nameY)}, TextWidth(value, true, scale) + 2, value, UiColor::Lerp(Palette::TextMuted, Palette::Text, open), true, scale);

                // A name and its bar come in as the portrait gets out of their way.
                const float detail = UiColor::Clamp01(open * 2 - 1) * UiColor::Clamp01(1 - (portraitX - at.x - rankWidth) / Px(16));
                if (detail <= 0) continue;
                ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * detail);
                TextAt({at.x, from.y + (size.y - line) * 0.5f}, rankWidth, std::to_string(i + 1), Palette::TextMuted, true);
                TextAt({nameX, from.y + nameY}, valueX - nameX - Px(8), PlayerName(s, player), NameColor(player), true);
                Bar({nameX, from.y + nameY + line + barGap}, at.x + width - nameX, category.stat.value(player) * detail, best, category.color, barHeight);
                ImGui::PopStyleVar();
            }
        }

        // One category's podium with everyone else under it. Opened, the card grows down over what is below it, and moves
        // up by what would pass `lowest`. Returns where it stands.
        ImRect RankingCard(const Snapshot& s, const RankingCategory& category, const std::vector<const Player*>& ranked, ImVec2 at, float width, float height, float lowest, float open) {
            const float pad = Px(12);
            const float icon = Px(24);
            const float font = ImGui::GetFontSize();
            const float stripHeight = icon + font * 1.1f;
            const float runners = static_cast<float>(ranked.size()) - PodiumPlaces;
            const float shutPart = height - stripHeight;
            float row = 0;
            if (open > 0) {
                row = std::floor((std::min)(Px(29), (lowest - ImGui::GetWindowPos().y - shutPart) / runners));
                const float grown = shutPart + row * runners;
                at.y -= (std::max)(0.0f, at.y + grown - lowest) * open;
                height += (grown - height) * open;
            }

            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            const ImVec2 end(at.x + width, at.y + height);
            if (open > 0) {
                UiWidgets::DrawShadow(draw, at, end, Metrics::CardRounding, 0.5f * open * alpha);
                draw->AddRectFilled(at, end, UiColor::ScaleAlpha(UiColor::Lerp(Palette::BoxBg, Palette::Popup, open), alpha), Metrics::CardRounding);
            }
            PanelRim(at, {width, height});
            const float left = at.x + pad;
            const float inner = width - pad * 2;
            const Category& c = category.stat;
            TextAt({left, at.y + Px(10)}, inner, c.title, category.color, true, 1.08f);
            if (c.note) RightText(end.x - pad, at.y + Px(11), c.note, Palette::TextMuted, false, 0.85f);

            const float podiumBottom = at.y + shutPart - pad - Px(8);
            const float podiumRoom = podiumBottom - at.y - Px(10) - font * 1.5f;
            const float podiumHeight = (std::max)(podiumRoom * 0.88f, (std::min)(podiumRoom, Px(118)));
            Podium(s, category, ranked, {left, podiumBottom - podiumHeight}, inner, podiumHeight);
            if (runners > 0) Runners(s, category, ranked, {left, podiumBottom + Px(8)}, inner, icon, stripHeight, row, open);
            return {at, end};
        }

        // Resting on a card opens it, so passing over does nothing.
        void Rankings(const Snapshot& s, float available) {
            constexpr float RestSeconds = 0.4f;
            struct Rest {
                int card = -1;
                float seconds = 0;
                ImRect bounds;
            };
            static Rest rest;

            const auto categories = RankingCategories();
            const int count = static_cast<int>(categories.size());
            const auto at = ImGui::GetCursorScreenPos();
            const float gap = Px(14);
            const float width = ScrollInner() - Px(20);
            const int columns = std::clamp(static_cast<int>((width + gap) / (Px(222) + gap)), 1, 4);
            const float cell = std::floor((width - gap * (columns - 1)) / columns);
            const int rows = (count + columns - 1) / columns;
            const float height = std::clamp(std::floor((available - gap) / rows - gap), Px(205), Px(280));
            const float contentHeight = (height + gap) * rows;
            // Cards stay above the dock, wherever the page is scrolled to.
            const float lowest = at.y + (std::min)(contentHeight, ImGui::GetScrollY() + available);
            const auto origin = [&](int i) { return ImVec2(at.x + Px(10) + (cell + gap) * (i % columns), at.y + gap + (height + gap) * (i / columns)); };

            const ImVec2 mouse = ImGui::GetMousePos();
            int pointed = -1;
            if (ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)) {
                if (rest.card >= 0 && rest.bounds.Contains(mouse)) pointed = rest.card;
                for (int i = 0; i < count && pointed < 0; ++i)
                    if (ImRect(origin(i), {origin(i).x + cell, origin(i).y + height}).Contains(mouse)) pointed = i;
            }
            if (pointed != rest.card)
                rest = {pointed};
            else
                rest.seconds += ImGui::GetIO().DeltaTime;

            struct Card {
                std::vector<const Player*> ranked;
                float open;
            };
            std::vector<Card> cards;
            cards.reserve(categories.size());
            for (int i = 0; i < count; ++i) {
                auto ranked = Ranked(s, categories[i].stat, MaximumPlayers, false);
                const bool opens = i == rest.card && rest.seconds >= RestSeconds && ranked.size() > PodiumPlaces;
                cards.push_back({std::move(ranked), OpenProgress(ImGui::GetID(i), opens)});
            }

            // An open card takes the pointer before the others, and is drawn over them.
            auto* draw = ImGui::GetWindowDrawList();
            draw->ChannelsSplit(2);
            for (const bool opened : {true, false}) {
                draw->ChannelsSetCurrent(opened ? 1 : 0);
                for (int i = 0; i < count; ++i) {
                    if ((cards[i].open > 0) != opened) continue;
                    ImGui::PushID(i);
                    const ImRect bounds = RankingCard(s, categories[i], cards[i].ranked, origin(i), cell, height, lowest, cards[i].open);
                    if (i == rest.card) rest.bounds = bounds;
                    if (opened) {
                        // Keeps the pointer from the cards underneath.
                        ImGui::SetCursorScreenPos(bounds.Min);
                        ImGui::InvisibleButton("##ground", bounds.GetSize());
                    }
                    ImGui::PopID();
                }
            }
            draw->ChannelsMerge();
            ImGui::SetCursorScreenPos(at);
            ImGui::Dummy({width, contentHeight});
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
