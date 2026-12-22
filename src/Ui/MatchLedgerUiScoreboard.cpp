#include "Ui/MatchLedgerUiCommon.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <string>
#include <vector>

namespace MatchLedger::Ui::Detail {

    namespace {
        struct Figure {
            const char* title;
            const char* help;
            double (*value)(const Player&);
        };

        // In this order after K / D / A.
        constexpr Figure Figures[] = {
            {"Damage", nullptr, [](const Player& p) { return static_cast<double>(p.scores.damage); }},       {"Taken", "Damage taken", [](const Player& p) { return static_cast<double>(p.scores.EstimatedDamageTaken()); }}, {"Healing", nullptr, [](const Player& p) { return static_cast<double>(p.scores.healing); }},
            {"Shielding", nullptr, [](const Player& p) { return static_cast<double>(p.scores.shielding); }}, {"Objective", "Objective time", [](const Player& p) { return static_cast<double>(p.scores.objective); }},
        };
        constexpr float FigureCount = static_cast<float>(std::size(Figures));

        constexpr int CardCount = 5;
        constexpr int ItemCount = 4;
        constexpr float CardShape = 110.0f / 84.0f;
        constexpr float ItemShare = 0.84f;

        // Everything about a player on one line. In a menu too narrow for that the loadout goes under the name.
        struct Layout {
            bool stacked = false;
            float rowHeight = 0;
            float headerHeight = 0;
            float teamGap = 0;
            float gap = 0;
            float who = 0;
            float flag = 0;
            float art = 0;
            float tileGap = 0;
            float loadoutGap = 0;
            float kda = 0;
            float figure = 0;

            float Portrait() const {
                return rowHeight - 2;
            }

            float Card() const {
                return std::round(art * CardShape);
            }

            float Item() const {
                return std::round(art * ItemShare);
            }

            float LoadoutWidth() const {
                return art + Card() * CardCount + Item() * ItemCount + tileGap * (CardCount + ItemCount - 2) + loadoutGap * 2;
            }

            // Where K / D / A ends, from the row's left edge.
            float KdaRight() const {
                return Portrait() + gap + who + gap + (stacked ? 0.0f : LoadoutWidth() + gap) + kda;
            }
        };

        float NameWidth(const std::array<std::vector<const Player*>, 2>& teams) {
            float widest = 0;
            for (const auto& team : teams) {
                for (const Player* p : team) {
                    float width = TextWidth(PlayerName(*p), true) + 2;
                    if (p->local) width += TextWidth("you", false, 0.92f) + Px(8);
                    widest = (std::max)(widest, width);
                }
            }
            return std::clamp(widest, Px(100), Px(220));
        }

        Layout ScoreboardLayout(const std::array<std::vector<const Player*>, 2>& teams, float width) {
            Layout layout;
            const float line = ImGui::GetTextLineHeight();
            const float room = UiWidgets::PageRoom();
            const auto rows = static_cast<float>((std::max)(std::size_t{1}, teams[0].size() + teams[1].size()));
            const float sides = teams[1].empty() ? 1.0f : 2.0f;
            layout.headerHeight = line + Px(10);
            layout.gap = Px(14);
            layout.flag = Px(24);
            layout.kda = Px(82);
            layout.who = NameWidth(teams) + layout.flag;
            layout.rowHeight = std::clamp(std::floor((room - layout.headerHeight * sides - Px(14)) / rows), Px(28), Px(54));

            const float natural = std::round(layout.rowHeight * 0.8f);
            layout.tileGap = Px(4);
            layout.loadoutGap = layout.gap;
            const float fixed = layout.KdaRight() + Px(70) * FigureCount;
            const float artPerWidth = 1 + CardShape * CardCount + ItemShare * ItemCount;
            layout.art = (std::min)(natural, std::floor((width - fixed) / artPerWidth));
            if (layout.art < (std::min)(natural, Px(26))) {
                const float nameLine = line + Px(11);
                layout.stacked = true;
                layout.rowHeight = (std::max)(layout.rowHeight, nameLine + Px(20));
                layout.art = layout.rowHeight - nameLine;
                layout.tileGap = Px(3);
                layout.loadoutGap = Px(8);
                layout.who = (std::max)(layout.who, layout.LoadoutWidth());
            }
            layout.figure = std::floor((width - layout.KdaRight()) / FigureCount);
            // What the rows leave over goes between the teams, so that the second ends with the page.
            layout.teamGap = std::clamp(room - layout.headerHeight * sides - layout.rowHeight * rows, Px(14), Px(30));
            return layout;
        }

        void LoadoutCells(const Snapshot& s, const Player& p, const Layout& layout, ImVec2 at) {
            const PlayerLoadout& loadout = LoadoutOf(s, p);
            const ImVec2 talent(layout.art, layout.art);
            if (loadout.talent > 0) {
                LoadoutArt(loadout.talent, at, talent, layout.art * 0.5f);
                LoadoutHover(loadout.talent, 1, at, talent);
            } else {
                const float radius = layout.art * 0.5f;
                ImGui::GetWindowDrawList()->AddCircleFilled({at.x + radius, at.y + radius}, radius, UiColor::ScaleAlpha(Palette::Fill, ImGui::GetStyle().Alpha * 0.5f));
            }

            const float rounding = Px(layout.stacked ? 3.0f : 5.0f);
            const ImVec2 cardSize(layout.Card(), layout.art);
            float x = at.x + layout.art + layout.loadoutGap;
            for (std::size_t slot = 0; slot < loadout.cards.size(); ++slot) {
                const int card = loadout.cards[slot];
                LoadoutTile(card, loadout.cardLevels[slot], {x, at.y}, cardSize, rounding);
                if (card > 0) LoadoutHover(card, loadout.cardLevels[slot], {x, at.y}, cardSize);
                x += cardSize.x + layout.tileGap;
            }

            const ImVec2 itemSize(layout.Item(), layout.Item());
            const float itemY = at.y + std::round((layout.art - itemSize.y) * 0.5f);
            x += layout.loadoutGap - layout.tileGap;
            for (std::size_t slot = 0; slot < ItemCount; ++slot) {
                const ItemBought* bought = slot < loadout.items.size() ? &loadout.items[slot] : nullptr;
                LoadoutTile(bought ? bought->item : 0, bought ? bought->level : 0, {x, itemY}, itemSize, rounding);
                if (bought) LoadoutHover(bought->item, bought->level, {x, itemY}, itemSize, bought);
                x += itemSize.x + layout.tileGap;
            }
        }

        void PlayerRow(const Snapshot& s, const Player& p, const Layout& layout, ImVec2 at, float width) {
            const bool hovered = TableRow(at, {width, layout.rowHeight}, p.local ? UiColor::ScaleAlpha(Palette::Fill, 0.45f) : 0);
            ImGui::PushID(p.id);
            ImGui::SetCursorScreenPos(at);
            ImGui::SetNextItemAllowOverlap();
            if (ImGui::InvisibleButton("##open", {width, layout.rowHeight})) OpenPlayer(p.id);
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            ImGui::PopID();

            Portrait(p.champion, {at.x, at.y + 1}, layout.Portrait());
            const float whoX = at.x + layout.Portrait() + layout.gap;
            // The name's line: the whole row's middle, or its upper part with the loadout below.
            const float nameHeight = layout.stacked ? layout.rowHeight - layout.art - Px(5) : layout.rowHeight;
            WhoCell(p, {whoX, at.y}, layout.who - layout.flag, nameHeight);
            ReportFlag(p, {whoX + layout.who - layout.flag, at.y + std::round((nameHeight - layout.flag) * 0.5f)}, layout.flag, hovered);
            if (layout.stacked)
                LoadoutCells(s, p, layout, {whoX, at.y + nameHeight});
            else
                LoadoutCells(s, p, layout, {whoX + layout.who + layout.gap, at.y + std::round((layout.rowHeight - layout.art) * 0.5f)});

            const float textY = at.y + std::round((layout.rowHeight - ImGui::GetTextLineHeight()) * 0.5f);
            float right = at.x + layout.KdaRight();
            KdaText(p, right, textY);
            for (const Figure& figure : Figures) {
                right += layout.figure;
                const double value = figure.value(p);
                RightText(right, textY, Number(value), value > 0 ? Palette::Text : Palette::TextFaint);
            }
        }

        // The team's name, and each figure's title over its column.
        void TeamHeader(const Snapshot& s, bool first, const Layout& layout, ImVec2 at) {
            const float scale = 0.89f;
            const float y = at.y + layout.headerHeight - ImGui::GetTextLineHeight() * scale - Px(6);
            PanelLabel({at.x, y}, SideName(s, first), first ? AllyColor : EnemyColor);
            float right = at.x + layout.KdaRight();
            RightText(right, y, "K / D / A", Palette::TextMuted, true, scale);
            for (const Figure& figure : Figures) {
                right += layout.figure;
                RightText(right, y, figure.title, Palette::TextMuted, true, scale);
                const float titleWidth = TextWidth(figure.title, true, scale);
                if (figure.help) HoverTooltip({right - titleWidth, y}, {titleWidth, ImGui::GetTextLineHeight()}, figure.help);
            }
        }

    } // namespace

    void ScoreboardPage(const Snapshot& s) {
        const auto teams = TeamRows(s);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        const Layout layout = ScoreboardLayout(teams, width);
        float y = at.y;
        for (std::size_t side = 0; side < teams.size(); ++side) {
            if (teams[side].empty()) continue;
            if (y > at.y) y += layout.teamGap;
            TeamHeader(s, side == 0, layout, {at.x, y});
            y += layout.headerHeight;
            for (const Player* p : teams[side]) {
                PlayerRow(s, *p, layout, {at.x, y}, width);
                y += layout.rowHeight;
            }
        }
        ImGui::SetCursorScreenPos(at);
        ImGui::Dummy({width, y - at.y});
    }

} // namespace MatchLedger::Ui::Detail
