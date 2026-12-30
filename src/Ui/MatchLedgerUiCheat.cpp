#include "Ui/MatchLedgerUiCommon.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "Model/MatchLedgerCombat.h"

namespace MatchLedger::Ui::Detail {

    namespace {
        std::string Findings(const Player& p) {
            std::string text;
            for (const auto& finding : p.combat.findings) {
                std::string label = CheatLabel(finding.kind);
                if (const std::string device = LoadoutName(finding.device); !device.empty()) label += " (" + device + ")";
                if (text.find(label) != std::string::npos) continue;
                text += (text.empty() ? "" : ", ") + label;
            }
            return text;
        }

        const char* VerdictText(const Player& p) {
            if (Flagged(p)) return DetectionLabel(p.combat.detection);
            return p.combat.detection == Detection::NoUnusualActivity ? "Nothing unusual" : "Not enough data";
        }

        ImU32 VerdictColor(const Player& p) {
            if (Flagged(p)) return DetectionColor(p.combat.detection);
            return p.combat.detection == Detection::NoUnusualActivity ? Palette::Success : Palette::TextFaint;
        }

        struct Layout {
            float padding = 0;
            float gap = 0;
            float portrait = 0;
            float name = 0;
            float verdict = 0;
            float rate = 0;
            float report = 0;
            float rowHeight = 0;
            float headerHeight = 0;
            float groupHeight = 0;

            float NameLeft() const {
                return padding + portrait + gap;
            }

            float VerdictLeft() const {
                return NameLeft() + name + gap;
            }

            float HitRateRight() const {
                return VerdictLeft() + verdict + gap + rate;
            }

            float HeadshotsRight() const {
                return HitRateRight() + gap + rate;
            }

            float FoundLeft() const {
                return HeadshotsRight() + gap * 2;
            }
        };

        Layout CheatLayout(const Snapshot& s) {
            Layout layout;
            layout.padding = Px(16);
            layout.gap = Px(16);
            layout.portrait = Px(30);
            layout.verdict = Px(150);
            layout.rate = Px(80);
            layout.report = ReportButtonWidth();
            layout.rowHeight = Px(38);
            layout.headerHeight = Px(28);
            layout.groupHeight = Px(28);
            float widest = 0;
            for (const auto& [id, p] : s.players)
                widest = (std::max)(widest, TextWidth(PlayerName(s, p), true) + (p.local ? TextWidth("you", false, 0.92f) + Px(8) : 0.0f));
            layout.name = std::clamp(widest + Px(10), Px(120), Px(240));
            return layout;
        }

        // The hit and headshot rates the aim checks look at.
        void Rates(const Player& p, const Layout& layout, float left, float y) {
            const auto [hits, shots] = HitCounts(p);
            const bool hitRate = shots >= 20;
            const bool headshots = ShowsHeadshotRate(p);
            RightText(left + layout.HitRateRight(), y, hitRate ? Rate(hits, shots) : "-", hitRate ? Palette::Text : Palette::TextFaint);
            RightText(left + layout.HeadshotsRight(), y, headshots ? Rate(p.aim.headshots, p.aim.hits) : "-", headshots ? Palette::Text : Palette::TextFaint);
        }

        void PlayerRow(const Snapshot& s, const Player& p, const Layout& layout, float width) {
            const auto at = ImGui::GetCursorScreenPos();
            const float line = ImGui::GetTextLineHeight();
            const float textY = at.y + (layout.rowHeight - line) * 0.5f;
            const ImVec2 end(at.x + width, at.y + layout.rowHeight);
            const bool hovered = ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(at, end);
            const bool flagged = Flagged(p);
            // A flagged player stays in their team's order, marked by a tint of the verdict's colour.
            if (hovered)
                ImGui::GetWindowDrawList()->AddRectFilled(at, end, UiColor::ScaleAlpha(Palette::BoxHover, ImGui::GetStyle().Alpha));
            else if (flagged)
                ImGui::GetWindowDrawList()->AddRectFilled(at, end, UiColor::ScaleAlpha(VerdictColor(p), ImGui::GetStyle().Alpha * 0.1f));
            Hairline(at, width);

            const float right = end.x - layout.padding;
            TeamPortrait(s, p, {at.x + layout.padding, at.y + (layout.rowHeight - layout.portrait) * 0.5f}, layout.portrait);
            WhoCell(s, p, {at.x + layout.NameLeft(), at.y}, layout.name, layout.rowHeight);

            auto* draw = ImGui::GetWindowDrawList();
            const float dot = Px(4);
            const float verdictX = at.x + layout.VerdictLeft();
            draw->AddCircleFilled({verdictX + dot, at.y + layout.rowHeight * 0.5f}, dot, UiColor::ScaleAlpha(VerdictColor(p), ImGui::GetStyle().Alpha));
            TextAt({verdictX + dot * 2 + Px(8), textY}, layout.verdict - dot * 2 - Px(8), VerdictText(p), flagged ? VerdictColor(p) : Palette::TextMuted, flagged);
            Rates(p, layout, at.x, textY);

            const float foundX = at.x + layout.FoundLeft();
            const float foundWidth = right - layout.report - layout.gap - foundX;
            const std::string found = Findings(p);
            TextAt({foundX, textY}, foundWidth, found, Palette::Text);
            if (TextWidth(found) > foundWidth) HoverTooltip({foundX, at.y}, {foundWidth, layout.rowHeight}, found);

            ImGui::SetCursorScreenPos(at);
            ImGui::PushID(p.id);
            if (ImGui::InvisibleButton("##open", {foundX - at.x - layout.gap, layout.rowHeight})) OpenPlayer(p.id);
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            ImGui::PopID();
            const float frame = ImGui::GetFrameHeight();
            ReportButton(p, right, at.y + (layout.rowHeight - frame) * 0.5f, frame, layout.report);
            ImGui::SetCursorScreenPos({at.x, end.y});
        }

        // How many were flagged, at the head of the table's own box.
        void Summary(const std::vector<const Player*>& players, const Layout& layout, float width) {
            const auto flagged = static_cast<std::size_t>(std::count_if(players.begin(), players.end(), [](const Player* p) { return Flagged(*p); }));
            const auto checked = static_cast<std::size_t>(std::count_if(players.begin(), players.end(), [](const Player* p) { return p->combat.detection != Detection::Unavailable; }));
            const auto at = ImGui::GetCursorScreenPos();
            const float left = at.x + layout.padding;
            const float y = at.y + Px(14);
            const std::string text = flagged ? Counted(flagged, "player flagged", "players flagged") : checked ? "No one was flagged" : "No data yet";
            const float textWidth = TextWidth(text, true) + 2;
            TextAt({left, y}, textWidth, text, flagged ? Palette::Warning : Palette::Text, true);
            const float countLeft = left + textWidth + Px(10);
            TextAt({countLeft, y}, at.x + width - layout.padding - countLeft, std::to_string(checked) + " of " + std::to_string(players.size()) + " players checked", Palette::TextMuted);
            ImGui::SetCursorScreenPos({at.x, y + ImGui::GetTextLineHeight() + Px(6)});
        }

        void Header(const Layout& layout, float width) {
            const auto at = ImGui::GetCursorScreenPos();
            const float scale = 0.89f;
            const float y = at.y + (layout.headerHeight - ImGui::GetTextLineHeight() * scale) * 0.5f;
            TextAt({at.x + layout.VerdictLeft(), y}, layout.verdict, "Verdict", Palette::TextMuted, true, scale);
            RightText(at.x + layout.HitRateRight(), y, "Hit rate", Palette::TextMuted, true, scale);
            RightText(at.x + layout.HeadshotsRight(), y, "Headshots", Palette::TextMuted, true, scale);
            TextAt({at.x + layout.FoundLeft(), y}, width - layout.FoundLeft(), "What was found", Palette::TextMuted, true, scale);
            ImGui::SetCursorScreenPos({at.x, at.y + layout.headerHeight});
        }

        // The team's name over its players, in the scoreboard's order.
        void TeamRows(const Snapshot& s, const std::vector<const Player*>& rows, bool first, const Layout& layout, float width) {
            const auto at = ImGui::GetCursorScreenPos();
            PanelLabel({at.x + layout.padding, at.y + (layout.groupHeight - ImGui::GetTextLineHeight() * 0.89f) * 0.5f}, SideName(s, first), first ? AllyColor : EnemyColor);
            ImGui::SetCursorScreenPos({at.x, at.y + layout.groupHeight});
            for (const Player* p : rows)
                PlayerRow(s, *p, layout, width);
        }

    } // namespace

    void CheatCheckPage(const Snapshot& s) {
        if (!Combat::Available()) {
            UiWidgets::Notice(UiWidgets::Tone::Neutral, "No cheat check", "This copy of Match Ledger was built without the cheat check.");
            return;
        }

        const float width = ImGui::GetContentRegionAvail().x;
        const Layout layout = CheatLayout(s);
        const auto players = PlayersByTeam(s);

        std::vector<std::pair<std::vector<const Player*>, bool>> teams;
        const auto [first, second] = Sides(s);
        for (const auto& [team, isFirst] : {std::pair{first, true}, std::pair{second, false}}) {
            std::vector<const Player*> rows;
            for (const Player* p : players)
                if (p->team == team) rows.push_back(p);
            if (!rows.empty()) teams.push_back({std::move(rows), isFirst});
        }

        // The table is one card down to the foot, which scrolls within itself when the players don't fit.
        const auto boxAt = ImGui::GetCursorScreenPos();
        const float boxHeight = BeginCardsToFoot();
        PanelBox(boxAt, {width, boxHeight}, false);
        UiWidgets::PrepareSmoothScroll("cheatCheck");
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
        const bool open = ImGui::BeginChild("cheatCheck", {width, boxHeight}, ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
        ImGui::PopStyleVar();
        UiWidgets::FinishSmoothScroll();
        if (open) {
            const float inner = ScrollInner();
            Summary(players, layout, inner);
            Header(layout, inner);
            for (const auto& [rows, isFirst] : teams)
                TeamRows(s, rows, isFirst, layout, inner);
            ImGui::Dummy({inner, Px(4)});
            PanelRim(boxAt, {width, boxHeight});
        }
        EndScrollList(true);
        EndPageToFoot();
    }

} // namespace MatchLedger::Ui::Detail
