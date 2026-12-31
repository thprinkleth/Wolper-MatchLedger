#include "Ui/MatchLedgerUiCommon.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace MatchLedger::Ui::Detail {

    namespace {
        struct Figure {
            const char* title;
            const char* help;
            double (*value)(const Player&);
        };

        // As many as fit, in this order, after K / D / A.
        constexpr Figure Figures[] = {
            {"Damage", nullptr, [](const Player& p) { return static_cast<double>(p.scores.damage); }},       {"Taken", "Damage taken", [](const Player& p) { return static_cast<double>(p.scores.EstimatedDamageTaken()); }}, {"Healing", nullptr, [](const Player& p) { return static_cast<double>(p.scores.healing); }},
            {"Shielding", nullptr, [](const Player& p) { return static_cast<double>(p.scores.shielding); }}, {"Objective", "Objective time", [](const Player& p) { return static_cast<double>(p.scores.objective); }},
        };
        constexpr std::size_t FigureCount = std::size(Figures);

        struct RateColumn {
            const char* title;
            const char* help;
            const char* category;
        };

        // After the figures.
        constexpr RateColumn Rates[] = {
            {"Hit rate", nullptr, "Hit rate"},
            {"Headshots", "Share of hits that were headshots", "Headshot rate"},
        };
        constexpr std::size_t RateCount = std::size(Rates);

        struct Layout {
            float padding = 0;
            float gap = 0;
            float portrait = 0;
            float name = 0;
            float talent = 0;
            float card = 0;
            float cardHeight = 0;
            float cardGap = 0;
            float item = 0;
            float itemGap = 0;
            float kda = 0;
            float figure = 0;
            std::size_t figures = 0;
            std::size_t rates = 0;
            float report = 0;
            float rowHeight = 0;
            float headerHeight = 0;
            float deck = 0;
            float items = 0;
        };

        constexpr float TeamBoxEnd = 4;
        constexpr float TeamGap = 12;

        float NameWidth(const Snapshot& s) {
            float widest = 0;
            for (const auto& [id, p] : s.players) {
                float width = TextWidth(PlayerName(s, p), true);
                if (p.local) width += TextWidth("you", false, 0.92f) + Px(8);
                widest = (std::max)(widest, width);
            }
            return std::clamp(widest + Px(10), Px(110), Px(220));
        }

        // Rows shrink, art and all, so both teams fit the page without scrolling; at the floor the page scrolls. In a
        // narrow menu the art shrinks, then figures drop from the end, so names keep their room. The rates never cost a
        // figure: the columns move closer and the art shrinks for them, and one that still has no room stays out.
        Layout ScoreboardLayout(const Snapshot& s, float pageHeight, float width) {
            Layout layout;
            layout.headerHeight = Px(36);
            const std::size_t rows = s.players.size();
            const float boxes = 2 * (layout.headerHeight + Px(TeamBoxEnd) + ImGui::GetStyle().ItemSpacing.y) + Px(TeamGap) + Px(4);
            const float fit = rows ? std::floor((pageHeight - boxes) / static_cast<float>(rows)) : Px(56);
            const float scale = std::clamp(fit, Px(40), Px(56)) / Px(56);
            const auto scaled = [](float px, float by) { return std::round(Px(px) * by); };
            layout.padding = Px(16);
            layout.gap = Px(14);
            layout.cardGap = Px(5);
            layout.itemGap = Px(4);
            layout.kda = Px(92);
            const bool reportable = std::any_of(s.players.begin(), s.players.end(), [](const auto& entry) { return ReportOffered(entry.second); });
            layout.report = reportable ? ReportButtonWidth() + layout.gap : 0.0f;
            layout.portrait = scaled(40, scale);
            layout.rowHeight = scaled(56, scale);
            layout.name = NameWidth(s);

            const float art = Px(44) + Px(58) * 5 + Px(36) * 4;
            const float rest = layout.padding * 2 + layout.portrait + layout.name + layout.gap * 5 + layout.cardGap * 4 + layout.itemGap * 3 + layout.kda + layout.report;
            const auto fitting = [](float room, float column) { return static_cast<std::size_t>((std::max)(0.0f, room) / column); };
            const std::size_t figures = std::clamp(fitting(width - rest - art * scale, Px(76)), std::size_t{1}, FigureCount);
            const float smallestColumn = Px(58);
            const float artScale = (std::min)(scale, (std::max)(0.6f, (width - rest - smallestColumn * static_cast<float>(figures + RateCount)) / art));
            layout.talent = scaled(44, artScale);
            layout.card = scaled(58, artScale);
            layout.cardHeight = std::round(layout.card * 84.0f / 110.0f);
            layout.item = scaled(36, artScale);
            layout.deck = layout.card * 5 + layout.cardGap * 4;
            layout.items = layout.item * 4 + layout.itemGap * 3;

            const float room = width - rest - layout.talent - layout.card * 5 - layout.item * 4;
            // The art's sizes are rounded, which can leave the columns it made room for a few pixels short.
            const std::size_t columns = fitting(room + Px(6), smallestColumn);
            layout.figures = (std::min)(columns, figures);
            layout.rates = (std::min)(columns - layout.figures, RateCount);
            const std::size_t shown = layout.figures + layout.rates;
            layout.figure = shown ? std::floor(room / static_cast<float>(shown)) : 0.0f;
            return layout;
        }

        void LoadoutCells(const Snapshot& s, const Player& p, const Layout& layout, float x, float rowTop) {
            const PlayerLoadout& loadout = LoadoutOf(s, p);
            const float talentY = rowTop + (layout.rowHeight - layout.talent) * 0.5f;
            if (loadout.talent > 0) {
                LoadoutArt(loadout.talent, {x, talentY}, {layout.talent, layout.talent}, layout.talent * 0.5f);
                LoadoutHover(loadout.talent, 1, {x, talentY}, {layout.talent, layout.talent});
            } else {
                ImGui::GetWindowDrawList()->AddCircleFilled({x + layout.talent * 0.5f, talentY + layout.talent * 0.5f}, layout.talent * 0.5f, UiColor::ScaleAlpha(Palette::Fill, ImGui::GetStyle().Alpha * 0.5f));
            }
            x += layout.talent + layout.gap;

            const float cardY = rowTop + (layout.rowHeight - layout.cardHeight) * 0.5f;
            for (std::size_t slot = 0; slot < loadout.cards.size(); ++slot) {
                const float cardX = x + static_cast<float>(slot) * (layout.card + layout.cardGap);
                const int card = loadout.cards[slot];
                LoadoutTile(card, loadout.cardLevels[slot], {cardX, cardY}, {layout.card, layout.cardHeight}, Px(5));
                if (card > 0) LoadoutHover(card, loadout.cardLevels[slot], {cardX, cardY}, {layout.card, layout.cardHeight});
            }
            x += layout.deck + layout.gap;

            const float itemY = rowTop + (layout.rowHeight - layout.item) * 0.5f;
            for (std::size_t slot = 0; slot < 4; ++slot) {
                const float itemX = x + static_cast<float>(slot) * (layout.item + layout.itemGap);
                const ItemBought* bought = slot < loadout.items.size() ? &loadout.items[slot] : nullptr;
                LoadoutTile(bought ? bought->item : 0, bought ? bought->level : 0, {itemX, itemY}, {layout.item, layout.item}, Px(5));
                if (bought) LoadoutHover(bought->item, bought->level, {itemX, itemY}, {layout.item, layout.item}, bought);
            }
        }

        // The queue groups of more than one player, the first side's first. A party's number is its place in here, from 1
        // on, so it has the same colour as on the scoreboard shown in game.
        std::vector<int> Parties(const Snapshot& s, int firstTeam) {
            std::vector<std::pair<bool, int>> groups;
            for (const auto& [id, p] : s.players) {
                const auto queuedAlong = [&p = p](const auto& entry) { return entry.second.queueGroup == p.queueGroup; };
                if (p.queueGroup > 0 && std::count_if(s.players.begin(), s.players.end(), queuedAlong) > 1) groups.emplace_back(p.team != firstTeam, p.queueGroup);
            }
            std::sort(groups.begin(), groups.end());
            groups.erase(std::unique(groups.begin(), groups.end()), groups.end());
            std::vector<int> parties;
            for (const auto& [enemy, group] : groups)
                parties.push_back(group);
            return parties;
        }

        // A bar in the party's colour at the start of the row, which names the others in it.
        void PartyMark(const Snapshot& s, const Player& p, const std::vector<int>& parties, const Layout& layout, ImVec2 at) {
            const auto party = std::find(parties.begin(), parties.end(), p.queueGroup);
            if (party == parties.end()) return;
            const ImU32 color = Palette::Party(static_cast<int>(party - parties.begin()) + 1);
            const float inset = std::round(layout.rowHeight * 0.16f);
            const ImVec2 from(at.x + Px(6), at.y + inset);
            const ImVec2 to(from.x + Px(3), at.y + layout.rowHeight - inset);
            ImGui::GetWindowDrawList()->AddRectFilled(from, to, UiColor::ScaleAlpha(color, ImGui::GetStyle().Alpha), Px(1.5f));

            std::string others;
            for (const auto& [id, other] : s.players)
                if (other.queueGroup == p.queueGroup && id != p.id) others += (others.empty() ? "In a party with " : ", ") + PlayerName(s, other);
            HoverTooltip(at, {layout.padding + layout.portrait, layout.rowHeight}, others);
        }

        // The left edge of the K / D / A column, then each figure's, measured from the row's left.
        float FiguresLeft(const Layout& layout) {
            return layout.padding + layout.portrait + layout.gap + layout.name + layout.gap + layout.talent + layout.gap + layout.deck + layout.gap + layout.items + layout.gap;
        }

        void PlayerRow(const Snapshot& s, const Player& p, const std::vector<int>& parties, const Layout& layout, float width) {
            const auto at = ImGui::GetCursorScreenPos();
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            const ImVec2 end(at.x + width, at.y + layout.rowHeight);
            const bool hovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) && ImGui::IsMouseHoveringRect(at, end);
            if (hovered)
                draw->AddRectFilled(at, end, UiColor::ScaleAlpha(Palette::BoxHover, alpha));
            else if (p.local)
                draw->AddRectFilled(at, end, UiColor::ScaleAlpha(Palette::Fill, alpha * 0.45f));
            Hairline(at, width);

            const float right = at.x + width - layout.padding;
            const float reportLeft = right - layout.report;
            ImGui::PushID(p.id);
            ImGui::SetCursorScreenPos(at);
            if (ImGui::InvisibleButton("##open", {reportLeft - at.x - layout.gap * 0.5f, layout.rowHeight})) OpenPlayer(p.id);
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            ImGui::PopID();

            PartyMark(s, p, parties, layout, at);
            float x = at.x + layout.padding;
            TeamPortrait(s, p, {x, at.y + (layout.rowHeight - layout.portrait) * 0.5f}, layout.portrait);
            x += layout.portrait + layout.gap;
            WhoCell(s, p, {x, at.y}, layout.name, layout.rowHeight);
            x += layout.name + layout.gap;
            LoadoutCells(s, p, layout, x, at.y);

            const float textY = at.y + (layout.rowHeight - ImGui::GetTextLineHeight()) * 0.5f;
            float columnRight = at.x + FiguresLeft(layout) + layout.kda;
            KdaText(p, columnRight, textY);
            for (std::size_t index = 0; index < layout.figures; ++index) {
                columnRight += layout.figure;
                const double value = Figures[index].value(p);
                RightText(columnRight, textY, Number(value), value > 0 ? Palette::Text : Palette::TextFaint);
            }
            for (std::size_t index = 0; index < layout.rates; ++index) {
                columnRight += layout.figure;
                const Category& category = CategoryNamed(Rates[index].category);
                const bool counted = category.eligible(p);
                RightText(columnRight, textY, counted ? category.format(p) : "-", counted ? Palette::Text : Palette::TextFaint);
            }
            // The button keeps its room, so nothing moves as it shows.
            if (layout.report > 0 && (hovered || Flagged(p))) {
                const float frame = ImGui::GetFrameHeight();
                ReportButton(p, right, at.y + (layout.rowHeight - frame) * 0.5f, frame, layout.report - layout.gap);
            }
            ImGui::SetCursorScreenPos({at.x, end.y});
        }

        // The team's name, and each figure's title over its column.
        void TeamHeader(const Snapshot& s, bool first, const Layout& layout, ImVec2 at) {
            const float scale = 0.89f;
            const float y = at.y + layout.headerHeight - ImGui::GetTextLineHeight() * scale - Px(8);
            PanelLabel({at.x + layout.padding, y}, SideName(s, first), first ? AllyColor : EnemyColor);
            float columnRight = at.x + FiguresLeft(layout) + layout.kda;
            RightText(columnRight, y, "K / D / A", Palette::TextMuted, true, scale);
            const auto columnTitle = [&](const char* title, const char* help) {
                columnRight += layout.figure;
                RightText(columnRight, y, title, Palette::TextMuted, true, scale);
                if (!help) return;
                const float titleWidth = TextWidth(title, true, scale);
                HoverTooltip({columnRight - titleWidth, y}, {titleWidth, ImGui::GetTextLineHeight()}, help);
            };
            for (std::size_t index = 0; index < layout.figures; ++index)
                columnTitle(Figures[index].title, Figures[index].help);
            for (std::size_t index = 0; index < layout.rates; ++index)
                columnTitle(Rates[index].title, Rates[index].help);
        }

        void TeamBox(const Snapshot& s, int team, bool first, const std::vector<int>& parties, const Layout& layout, float width) {
            std::vector<const Player*> members;
            for (const auto& [id, p] : s.players)
                if (p.team == team) members.push_back(&p);
            if (members.empty()) return;

            const float height = layout.headerHeight + layout.rowHeight * static_cast<float>(members.size()) + Px(TeamBoxEnd);
            const auto at = ImGui::GetCursorScreenPos();
            PanelBox(at, {width, height}, false);
            TeamHeader(s, first, layout, at);
            ImGui::SetCursorScreenPos({at.x, at.y + layout.headerHeight});
            for (const Player* p : members)
                PlayerRow(s, *p, parties, layout, width);
            PanelRim(at, {width, height});
            ImGui::SetCursorScreenPos({at.x, at.y + height});
            ImGui::Dummy({width, 0});
        }

    } // namespace

    void ScoreboardPage(const Snapshot& s) {
        const float pageHeight = PageHeight();
        if (BeginPageScroll("scoreboard")) {
            const float inner = ScrollInner();
            const Layout layout = ScoreboardLayout(s, pageHeight, inner);
            const auto [first, second] = Sides(s);
            const std::vector<int> parties = Parties(s, first);
            TeamBox(s, first, true, parties, layout, inner);
            ImGui::Dummy({inner, Px(TeamGap)});
            TeamBox(s, second, false, parties, layout, inner);
        }
        EndPageScroll();
    }

} // namespace MatchLedger::Ui::Detail
