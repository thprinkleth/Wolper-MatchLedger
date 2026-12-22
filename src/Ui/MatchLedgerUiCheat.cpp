#include "Ui/MatchLedgerUiCommon.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <vector>

#include "Model/MatchLedgerCombat.h"

namespace MatchLedger::Ui::Detail {

    namespace {
        constexpr float TitleScale = 0.89f;
        constexpr float FoundScale = 0.89f;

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

        // Each column's edge, from the row's left.
        struct Layout {
            float rowHeight = 0;
            float teamHeight = 0;
            float nameLeft = 0;
            float nameWidth = 0;
            float verdictLeft = 0;
            float verdictRight = 0;
            float hitRateRight = 0;
            float headshotsRight = 0;
            float reportRight = 0;
            float reportWidth = 0;
        };

        Layout CheatLayout(const std::array<std::vector<const Player*>, 2>& teams, float width, float rowHeight) {
            const float gap = Px(14);
            const float rate = Px(76);
            const UiWidgets::Grid grid = UiWidgets::PageGrid();
            Layout layout;
            layout.rowHeight = rowHeight;
            layout.teamHeight = ImGui::GetTextLineHeight() + Px(12);
            layout.nameLeft = rowHeight - 2 + gap;
            layout.nameWidth = NameWidth(teams);
            const float afterName = layout.nameLeft + layout.nameWidth + gap;
            layout.verdictLeft = grid.columns >= 3 ? (std::max)(grid.column + grid.gap, afterName) : afterName;
            layout.reportRight = width - Px(4);
            layout.reportWidth = ReportButtonWidth();
            if (grid.columns >= 4) {
                layout.headshotsRight = grid.Span(3);
                layout.hitRateRight = layout.headshotsRight - std::round(grid.column * 0.5f);
            } else {
                layout.headshotsRight = layout.reportRight - layout.reportWidth - gap * 2;
                layout.hitRateRight = layout.headshotsRight - rate - gap;
            }
            layout.verdictRight = layout.hitRateRight - rate;
            return layout;
        }

        // The verdict and, for a flagged player, what it rests on under it.
        void Verdict(const Player& p, ImVec2 at, float width, float rowHeight) {
            const float line = ImGui::GetTextLineHeight();
            const float dot = Px(4);
            const float indent = dot * 2 + Px(8);
            const float room = width - indent;
            const bool flagged = Flagged(p);
            const std::string found = Findings(p);
            const float blockHeight = found.empty() ? line : line + line * FoundScale;
            const float textY = at.y + std::round((rowHeight - blockHeight) * 0.5f);
            ImGui::GetWindowDrawList()->AddCircleFilled({at.x + dot, textY + line * 0.55f}, dot, UiColor::ScaleAlpha(VerdictColor(p), ImGui::GetStyle().Alpha));
            TextAt({at.x + indent, textY}, room, VerdictText(p), flagged ? VerdictColor(p) : Palette::TextMuted, flagged);
            if (found.empty()) return;
            TextAt({at.x + indent, textY + line}, room, found, Palette::Text, false, FoundScale);
            if (TextWidth(found, false, FoundScale) > room) HoverTooltip({at.x + indent, at.y}, {room, rowHeight}, found);
        }

        // The hit and headshot rates the aim checks look at.
        void Rates(const Player& p, const Layout& layout, float left, float y) {
            const auto [hits, shots] = HitCounts(p);
            const bool hitRate = shots >= 20;
            const bool headshots = ShowsHeadshotRate(p);
            RightText(left + layout.hitRateRight, y, hitRate ? Rate(hits, shots) : "-", hitRate ? Palette::Text : Palette::TextFaint);
            RightText(left + layout.headshotsRight, y, headshots ? Rate(p.aim.headshots, p.aim.hits) : "-", headshots ? Palette::Text : Palette::TextFaint);
        }

        void PlayerRow(const Player& p, const Layout& layout, ImVec2 at, float width) {
            // A flagged player stays in their team's order, marked by a tint of the verdict's colour.
            TableRow(at, {width, layout.rowHeight}, Flagged(p) ? UiColor::ScaleAlpha(VerdictColor(p), 0.1f) : p.local ? UiColor::ScaleAlpha(Palette::Fill, 0.45f) : 0);
            Portrait(p.champion, {at.x, at.y + 1}, layout.rowHeight - 2);
            WhoCell(p, {at.x + layout.nameLeft, at.y}, layout.nameWidth, layout.rowHeight);
            Verdict(p, {at.x + layout.verdictLeft, at.y}, layout.verdictRight - layout.verdictLeft, layout.rowHeight);
            Rates(p, layout, at.x, at.y + std::round((layout.rowHeight - ImGui::GetTextLineHeight()) * 0.5f));

            ImGui::SetCursorScreenPos(at);
            ImGui::PushID(p.id);
            if (ImGui::InvisibleButton("##open", {layout.headshotsRight, layout.rowHeight})) OpenPlayer(p.id);
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            ImGui::PopID();
            const float button = (std::min)(ImGui::GetFrameHeight(), layout.rowHeight - Px(4));
            ReportButton(p, at.x + layout.reportRight, at.y + std::round((layout.rowHeight - button) * 0.5f), button, layout.reportWidth);
        }

        // How many were flagged, on one line with the rates' titles.
        void Summary(const std::array<std::vector<const Player*>, 2>& teams, const Layout& layout, ImVec2 at, float height) {
            std::size_t players = 0;
            std::size_t flagged = 0;
            std::size_t checked = 0;
            for (const auto& team : teams) {
                for (const Player* p : team) {
                    ++players;
                    flagged += Flagged(*p);
                    checked += p->combat.detection != Detection::Unavailable;
                }
            }
            const float textY = at.y + std::round((height - ImGui::GetTextLineHeight()) * 0.5f);
            const std::string text = flagged ? Counted(flagged, "player flagged", "players flagged") : checked ? "No one was flagged" : "No data yet";
            const float textWidth = TextWidth(text, true) + 2;
            TextAt({at.x, textY}, textWidth, text, flagged ? Palette::Warning : Palette::Text, true);
            const float countLeft = at.x + textWidth + Px(10);
            TextAt({countLeft, textY}, at.x + layout.verdictRight - countLeft, std::to_string(checked) + " of " + std::to_string(players) + " players checked", Palette::TextMuted);
            const float titleY = textY + ImGui::GetTextLineHeight() * (1 - TitleScale) * 0.8f;
            RightText(at.x + layout.hitRateRight, titleY, "Hit rate", Palette::TextMuted, true, TitleScale);
            RightText(at.x + layout.headshotsRight, titleY, "Headshots", Palette::TextMuted, true, TitleScale);
        }

    } // namespace

    void CheatCheckPage(const Snapshot& s) {
        if (!Combat::Available()) {
            UiWidgets::EmptyState("No cheat check", "This copy of Match Ledger was built without the cheat check.");
            return;
        }

        const auto teams = TeamRows(s);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        const float summaryHeight = std::round(ImGui::GetFontSize() * 1.7f);
        const auto rows = static_cast<float>((std::max)(std::size_t{1}, teams[0].size() + teams[1].size()));
        const float sides = teams[1].empty() ? 1.0f : 2.0f;
        const float teamHeight = ImGui::GetTextLineHeight() + Px(12);
        const float rowHeight = std::clamp(std::floor((UiWidgets::PageRoom() - summaryHeight - teamHeight * sides) / rows), Px(26), Px(48));
        const Layout layout = CheatLayout(teams, width, rowHeight);
        Summary(teams, layout, at, summaryHeight);

        float y = at.y + summaryHeight;
        for (std::size_t side = 0; side < teams.size(); ++side) {
            if (teams[side].empty()) continue;
            PanelLabel({at.x, y + teamHeight - ImGui::GetTextLineHeight() * TitleScale - Px(5)}, SideName(s, side == 0), side == 0 ? AllyColor : EnemyColor);
            y += teamHeight;
            for (const Player* p : teams[side]) {
                PlayerRow(*p, layout, {at.x, y}, width);
                y += rowHeight;
            }
        }
        ImGui::SetCursorScreenPos(at);
        ImGui::Dummy({width, y - at.y});
    }

} // namespace MatchLedger::Ui::Detail
