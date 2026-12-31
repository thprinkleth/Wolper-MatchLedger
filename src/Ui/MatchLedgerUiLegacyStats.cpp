#include "Ui/MatchLedgerUiLegacy.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>
#include <vector>

#include "Model/MatchLedgerCombat.h"

namespace MatchLedger::Ui::Detail::Legacy {

    namespace {
        void RankRow(const Snapshot& s, const Category& c, const Player* player, int rank, double best, bool exact) {
            const auto at = ImGui::GetCursorScreenPos();
            const float width = ImGui::GetContentRegionAvail().x;
            const float portrait = BlockIcon();
            if (player) {
                const double value = c.value(*player);
                const float rankWidth = ImGui::GetFontSize() * 1.3f;
                TextAt({at.x, at.y + (portrait - ImGui::GetTextLineHeight()) * 0.5f}, rankWidth, std::to_string(rank), rank == 1 && value > 0 ? Palette::AccentBright : Palette::TextFaint, true);
                Portrait(player->champion, {at.x + rankWidth, at.y}, portrait);
                const float textX = at.x + rankWidth + portrait + 10;
                const float textWidth = at.x + width - textX;
                const auto number = CategoryText(c, *player, exact);
                const float numberWidth = TextWidth(number, true) + 2;
                TextAt({textX, at.y}, textWidth - numberWidth - 10, PlayerName(s, *player), NameColor(*player), true);
                TextAt({at.x + width - numberWidth, at.y}, numberWidth + 1, number, value > 0 ? Palette::Text : Palette::TextFaint, true);
                // The old rankings had a lighter track than Bar() draws.
                auto* draw = ImGui::GetWindowDrawList();
                const float alpha = ImGui::GetStyle().Alpha;
                const ImVec2 bar(textX, at.y + portrait - 5);
                draw->AddRectFilled(bar, {bar.x + textWidth, bar.y + 4}, UiColor::ScaleAlpha(Palette::Raised, alpha), 2);
                const float fill = best > 0 ? static_cast<float>(value / best) * textWidth : 0;
                const ImU32 color = std::string_view(c.title) == "Healing" ? Palette::Success : Palette::Accent;
                if (fill > 0) draw->AddRectFilled(bar, {bar.x + (std::max)(fill, 4.0f), bar.y + 4}, UiColor::ScaleAlpha(color, alpha), 2);
            }
            ImGui::Dummy({width, portrait});
        }

        void RankingCard(const Snapshot& s, const Category& c, float width) {
            ImGui::PushID(c.title);
            if (UiWidgets::BeginCard("ranking", {width, 0})) {
                CardTitle(c.title, c.note);
                const auto top = Ranked(s, c, 3, false);
                if (top.empty()) TextAt(ImGui::GetCursorScreenPos(), ImGui::GetContentRegionAvail().x, "Nothing recorded yet.", Palette::TextMuted, false, 0.88f);
                // Empty places keep their height so every card in a row lines up.
                const double best = top.empty() ? 0 : c.value(*top.front());
                for (int place = 0; place < 3; ++place)
                    RankRow(s, c, place < static_cast<int>(top.size()) ? top[place] : nullptr, place + 1, best, false);
            }
            UiWidgets::EndCard();
            ImGui::PopID();
        }

        // The full standings open as a layer over the hovered card, so the page underneath never moves. Returns where it
        // stands: inside the page, growing upwards near its foot.
        ImRect RankingLayer(const Snapshot& s, const Category& c, ImVec2 at, float width, float alpha) {
            const auto everyone = Ranked(s, c, MaximumPlayers, true);
            if (everyone.empty()) return {};
            const auto& style = ImGui::GetStyle();
            const ImVec2 padding(Metrics::CardPadding, Metrics::CardPadding - 2);
            const float content = padding.y * 2 + ImGui::GetTextLineHeightWithSpacing() + static_cast<float>(everyone.size()) * (BlockIcon() + style.ItemSpacing.y);
            const float height = (std::min)(content, ImGui::GetWindowHeight());
            const float top = ImGui::GetWindowPos().y;
            at.y = std::clamp(at.y, top, top + ImGui::GetWindowHeight() - height);
            ImGui::SetNextWindowPos(at);
            ImGui::SetNextWindowSize({width, height});
            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, style.Alpha * alpha);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, Metrics::CardRounding);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, padding);
            ImGui::PushStyleColor(ImGuiCol_WindowBg, Palette::BoxBg);
            ImGui::PushStyleColor(ImGuiCol_Border, Palette::Accent);
            constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;
            if (ImGui::Begin("##MatchLedgerStandings", nullptr, flags)) {
                ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
                CardTitle(c.title, c.note);
                const double best = c.value(*everyone.front());
                for (std::size_t i = 0; i < everyone.size(); ++i)
                    RankRow(s, c, everyone[i], static_cast<int>(i) + 1, best, true);
            }
            ImGui::End();
            ImGui::PopStyleColor(2);
            ImGui::PopStyleVar(4);
            return {at, {at.x + width, at.y + height}};
        }

        void StatsTable(const Snapshot& s, ImVec2 size) {
            if (UiWidgets::BeginCard("stats", size, 0, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
                const auto cardPos = ImGui::GetCursorScreenPos();
                const float inner = ImGui::GetContentRegionAvail().x, font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight(), frame = ImGui::GetFrameHeight();
                statsFilter = std::clamp(statsFilter, 0, 5);

                const char* const groupLabels[] = {"All", "Fighting", "Helping", "Survival", "Aim", "Cheat check"};
                const char* const groupFilterNames[] = {nullptr, "Fighting", "Helping", "Staying alive", "Aim and activity"};
                const float filterWidth = (std::min)(inner * 0.72f, font * 38.0f);
                UiWidgets::Segmented("statsFilter", groupLabels, 6, &statsFilter, TitleWithControl("All stats", filterWidth), frame);
                ImGui::Dummy({inner, 3});

                const auto players = PlayersByTeam(s);
                const int firstTeam = Sides(s).first;
                auto* draw = ImGui::GetWindowDrawList();
                const float alpha = ImGui::GetStyle().Alpha;

                if (statsFilter == 5) {
                    const float teamGap = std::round(font * 0.8f);
                    const float colWidth = (std::max)(1.0f, (inner - teamGap) * 0.5f);
                    const float bannerH = std::round(font * 1.32f);
                    const float pRowH = (std::max)(line + 6.0f, std::round(font * 1.55f));
                    std::vector<const Player*> sides[2];
                    for (const auto* p : players)
                        sides[p->team == firstTeam ? 0 : 1].push_back(p);
                    const std::size_t rowsPerSide = (std::max)(sides[0].size(), sides[1].size());
                    const auto gridTop = ImGui::GetCursorScreenPos();
                    for (int side = 0; side < 2; ++side) {
                        const float colX = gridTop.x + static_cast<float>(side) * (colWidth + teamGap);
                        const ImU32 teamColor = side == 0 ? AllyColor : EnemyColor;
                        const ImVec2 bMin(colX, gridTop.y), bMax(colX + colWidth, gridTop.y + bannerH);
                        draw->AddRectFilled(bMin, bMax, UiColor::ScaleAlpha(UiColor::Lerp(Palette::BoxBg, teamColor, 0.14f), alpha), Metrics::ControlRounding);
                        draw->AddCircleFilled({bMin.x + 11, bMin.y + bannerH * 0.5f}, 3.5f, UiColor::ScaleAlpha(teamColor, alpha));
                        TextAt({bMin.x + 20, bMin.y + (bannerH - line * 0.82f) * 0.5f}, colWidth - 28, SideName(s, side == 0), Palette::Text, true, 0.82f);

                        for (std::size_t i = 0; i < sides[side].size(); ++i) {
                            const auto& p = *sides[side][i];
                            const float y = gridTop.y + bannerH + 4 + static_cast<float>(i) * (pRowH + 2);
                            const ImVec2 rMin(colX, y), rMax(colX + colWidth, y + pRowH);
                            const bool isSelected = p.id == selected;
                            const bool flagged = Flagged(p);
                            if (isSelected)
                                draw->AddRectFilled(rMin, rMax, UiColor::ScaleAlpha(UiColor::Lerp(Palette::BoxBg, Palette::Accent, 0.20f), alpha), Metrics::ControlRounding);
                            else if (flagged)
                                draw->AddRectFilled(rMin, rMax, UiColor::ScaleAlpha(UiColor::Lerp(Palette::WindowBg, DetectionColor(p.combat.detection), 0.10f), alpha), Metrics::ControlRounding);
                            else
                                draw->AddRectFilled(rMin, rMax, UiColor::ScaleAlpha(Palette::WindowBg, alpha * 0.55f), Metrics::ControlRounding);

                            ImGui::SetCursorScreenPos(rMin);
                            ImGui::PushID(p.id + 7000);
                            if (ImGui::InvisibleButton("##cheatPick", {colWidth, pRowH})) SelectPlayer(p);
                            const bool hovered = ImGui::IsItemHovered();
                            ImGui::PopID();
                            if (hovered) {
                                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                                if (!isSelected) draw->AddRect(rMin, rMax, UiColor::ScaleAlpha(Palette::Rim, alpha), Metrics::ControlRounding);
                                DetectionHelp(p.combat);
                            }

                            std::string pill;
                            ImU32 pillFg = Palette::TextMuted, pillBg = Palette::Raised;
                            float pillBgA = 0.32f;
                            if (flagged) {
                                pill = std::string(DetectionLabel(p.combat.detection)) + " / " + CheatKindLabel(p.combat);
                                pillFg = DetectionColor(p.combat.detection);
                                pillBg = pillFg;
                                pillBgA = 0.16f;
                            } else if (p.combat.detection == Detection::NoUnusualActivity) {
                                pill = "Clear";
                                pillFg = Palette::Success;
                                pillBg = Palette::Success;
                                pillBgA = 0.12f;
                            } else {
                                pill = "No data";
                            }
                            const float pillW = PillWidth(pill, flagged, 0.78f);
                            const float pillY = y + (pRowH - PillHeight(0.78f)) * 0.5f;
                            DrawPill({rMax.x - pillW - 6, pillY}, pill.c_str(), pillFg, pillBg, pillBgA, flagged, 0.78f);
                            PlayerCell(s, p, {colX + 6, y}, (std::max)(0.0f, colWidth - pillW - 18), pRowH);
                        }
                    }

                    const float gridHeight = bannerH + 4 + static_cast<float>(rowsPerSide) * (pRowH + 2);
                    ImGui::SetCursorScreenPos({gridTop.x, gridTop.y + gridHeight + 4});

                    const Player* chosen = nullptr;
                    if (const auto it = s.players.find(selected); it != s.players.end()) chosen = &it->second;
                    if (!chosen && !players.empty()) chosen = players.front();
                    if (chosen) {
                        const auto& c = chosen->combat;
                        const bool flagged = Flagged(*chosen);
                        const float boxPad = 8.0f;
                        const float boxH = (std::max)(PillHeight(0.82f), frame) + boxPad * 2.0f;
                        const auto bAt = ImGui::GetCursorScreenPos();
                        const ImU32 bgCol = flagged ? UiColor::Lerp(Palette::WindowBg, DetectionColor(c.detection), 0.10f) : Palette::WindowBg;
                        draw->AddRectFilled(bAt, {bAt.x + inner, bAt.y + boxH}, UiColor::ScaleAlpha(bgCol, alpha), Metrics::ControlRounding);
                        draw->AddRect(bAt, {bAt.x + inner, bAt.y + boxH}, UiColor::ScaleAlpha(Palette::Rim, alpha), Metrics::ControlRounding);

                        float x = bAt.x + boxPad;
                        const float row1Y = bAt.y + (boxH - PillHeight(0.82f)) * 0.5f;
                        float right = bAt.x + inner - boxPad;
                        if (const float report = ReportButton(*chosen, right, bAt.y + (boxH - frame) * 0.5f, frame)) right -= report + font * 0.7f;
                        if (flagged) {
                            const ImU32 col = DetectionColor(c.detection);
                            x += DrawPill({x, row1Y}, DetectionLabel(c.detection), col, col, 0.16f, true, 0.82f) + 6;
                            for (const auto& finding : c.findings) {
                                const ImU32 findingCol = DetectionColor(finding.level);
                                x += DrawPill({x, row1Y}, CheatLabel(finding.kind), findingCol, findingCol, 0.12f, true, 0.82f) + 6;
                            }
                            x += font * 0.7f - 6;
                        } else if (c.detection == Detection::NoUnusualActivity) {
                            x += DrawPill({x, row1Y}, "Nothing unusual", Palette::Success, Palette::Success, 0.14f, false, 0.82f) + font * 0.7f;
                        } else {
                            x += DrawPill({x, row1Y}, "Not enough to judge", Palette::TextMuted, Palette::Raised, 0.32f, false, 0.82f) + font * 0.7f;
                        }
                        TextAt({x, row1Y + (PillHeight(0.82f) - line * 0.90f) * 0.5f}, (std::max)(0.0f, right - x), PlayerName(s, *chosen) + "  (" + ChampionName(*chosen) + ")", Palette::Text, true, 0.90f);
                        ImGui::SetCursorScreenPos(bAt);
                        ImGui::Dummy({inner, boxH});
                    }
                    UiWidgets::EndCard();
                    return;
                }

                const float icon = std::round(font * 1.45f), headerHeight = icon + 3 + line * 0.80f + line * 0.70f + 5;
                const float rowHeight = std::round(font * 1.42f), groupHeight = std::round(font * 1.15f);
                const float teamBannerHeight = std::round(font * 1.32f);
                // The gutter is always kept, so the columns never move when the
                // list starts to scroll.
                const float tableWidth = inner - ScrollGutter();
                const float labelWidth = std::clamp(tableWidth * 0.145f, font * 8.5f, font * 11.5f), teamGap = std::round(font * 0.6f);
                const float cell = (tableWidth - labelWidth - teamGap) / static_cast<float>((std::max)(players.size(), std::size_t{1}));
                const auto columnX = [&](std::size_t i) { return labelWidth + static_cast<float>(i) * cell + (players[i]->team == firstTeam ? 0 : teamGap); };

                // Team header banners spanning their player columns.
                const auto bannerPos = ImGui::GetCursorScreenPos();
                TextAt({bannerPos.x + 6, bannerPos.y + (teamBannerHeight - line * 0.82f) * 0.5f}, labelWidth - 12, "Metric", Palette::TextMuted, true, 0.82f);
                for (bool firstSide : {true, false}) {
                    float left = FLT_MAX, right = -FLT_MAX;
                    int kills = 0, count = 0;
                    for (std::size_t i = 0; i < players.size(); ++i) {
                        if ((players[i]->team == firstTeam) != firstSide) continue;
                        const float x = bannerPos.x + columnX(i);
                        left = (std::min)(left, x);
                        right = (std::max)(right, x + cell);
                        kills += players[i]->scores.kills;
                        ++count;
                    }
                    if (count == 0) continue;
                    const ImU32 teamColor = firstSide ? AllyColor : EnemyColor;
                    const ImVec2 bMin(left + 2, bannerPos.y), bMax(right - 2, bannerPos.y + teamBannerHeight);
                    draw->AddRectFilled(bMin, bMax, UiColor::ScaleAlpha(UiColor::Lerp(Palette::BoxBg, teamColor, 0.14f), alpha), Metrics::ControlRounding);
                    draw->AddRectFilled({bMin.x + 6, bMax.y - 2}, {bMax.x - 6, bMax.y}, UiColor::ScaleAlpha(teamColor, alpha * 0.85f), 1);
                    const float textY = bMin.y + (teamBannerHeight - line * 0.82f) * 0.5f;
                    draw->AddCircleFilled({bMin.x + 12, bMin.y + teamBannerHeight * 0.5f}, 3.5f, UiColor::ScaleAlpha(teamColor, alpha));
                    const std::string killsText = std::to_string(kills) + (kills == 1 ? " kill" : " kills");
                    const float killsWidth = TextWidth(killsText, false, 0.78f) + 4;
                    TextAt({bMin.x + 22, textY}, (std::max)(0.0f, bMax.x - bMin.x - killsWidth - 32), SideName(s, firstSide), Palette::Text, true, 0.82f);
                    RightText(bMax.x - 10, bMin.y + (teamBannerHeight - line * 0.78f) * 0.5f, killsText, Palette::TextMuted, false, 0.78f);
                }
                ImGui::SetCursorScreenPos({bannerPos.x, bannerPos.y + teamBannerHeight + 3});

                const auto header = ImGui::GetCursorScreenPos();
                const float cardBottom = cardPos.y + size.y - Metrics::CardPadding * 2;
                const auto& io = ImGui::GetIO();
                int hoveredCol = -1;
                if (ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) && io.MousePos.x < header.x + tableWidth && io.MousePos.y >= header.y && io.MousePos.y <= cardBottom) {
                    for (std::size_t i = 0; i < players.size(); ++i) {
                        const float x = header.x + columnX(i);
                        if (io.MousePos.x >= x && io.MousePos.x < x + cell) {
                            hoveredCol = static_cast<int>(i);
                            break;
                        }
                    }
                }

                ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {ImGui::GetStyle().ItemSpacing.x, 0});
                for (std::size_t i = 0; i < players.size(); ++i) {
                    const auto& p = *players[i];
                    const float x = header.x + columnX(i);
                    const bool isSelected = p.id == selected;
                    const bool isHovered = static_cast<int>(i) == hoveredCol;
                    if (isSelected) {
                        draw->AddRectFilled({x + 2, header.y}, {x + cell - 2, header.y + headerHeight}, UiColor::ScaleAlpha(UiColor::Lerp(Palette::BoxBg, Palette::Accent, 0.20f), alpha), Metrics::ControlRounding, ImDrawFlags_RoundCornersTop);
                        draw->AddRectFilled({x + 6, header.y + 1}, {x + cell - 6, header.y + 3}, UiColor::ScaleAlpha(Palette::AccentBright, alpha), 1);
                    } else if (isHovered) {
                        draw->AddRectFilled({x + 2, header.y}, {x + cell - 2, header.y + headerHeight}, UiColor::ScaleAlpha(Palette::BoxHover, alpha), Metrics::ControlRounding, ImDrawFlags_RoundCornersTop);
                    }
                    ImGui::SetCursorScreenPos({x, header.y});
                    TeamPortrait(s, p, {x + (cell - icon) * 0.5f, header.y + 4}, icon);
                    if (Flagged(p)) draw->AddCircleFilled({x + (cell + icon) * 0.5f + 5, header.y + 8}, 3.5f, UiColor::ScaleAlpha(DetectionColor(p.combat.detection), alpha));
                    CenterText(x + 4, cell - 8, header.y + 4 + icon + 3, PlayerName(s, p), NameColor(p), true, 0.80f);
                    CenterText(x + 4, cell - 8, header.y + 4 + icon + 3 + line * 0.80f, ChampionName(p), Palette::TextMuted, false, 0.70f);
                    PlayerButton(p, cell, headerHeight);
                    if (ImGui::IsItemHovered()) UiWidgets::Tooltip((PlayerName(s, p) + "  (" + ChampionName(p) + ")" + (p.local ? "  /  You" : "")).c_str());
                }
                ImGui::SetCursorScreenPos({header.x, header.y + headerHeight});
                ImGui::PopStyleVar();

                if (BeginScrollList("rows")) {
                    auto* listDraw = ImGui::GetWindowDrawList();
                    const bool listHovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
                    int rowIndex = 0;
                    const auto drawRow = [&](const char* label, const char* help, const std::vector<std::string>& texts, const std::vector<std::string>& exactTexts, const std::vector<double>& values, const std::vector<bool>& best, const std::vector<int>& ranks, int eligibleCount, double scaleMax, bool showBars, bool summaryRow) {
                        const auto at = ImGui::GetCursorScreenPos();
                        const float textY = at.y + (rowHeight - line * 0.84f) * 0.5f - (showBars ? 2.0f : 0.0f);
                        const bool rowHovered = listHovered && io.MousePos.x >= at.x && io.MousePos.x < at.x + tableWidth && io.MousePos.y >= at.y && io.MousePos.y < at.y + rowHeight;
                        if (summaryRow) {
                            listDraw->AddRectFilled(at, {at.x + tableWidth, at.y + rowHeight}, UiColor::ScaleAlpha(UiColor::Lerp(Palette::BoxBg, Palette::Accent, 0.08f), alpha));
                        } else if (rowIndex % 2 == 1) {
                            listDraw->AddRectFilled(at, {at.x + tableWidth, at.y + rowHeight}, UiColor::ScaleAlpha(Palette::WindowBg, alpha * 0.45f));
                        }
                        for (std::size_t i = 0; i < players.size(); ++i) {
                            const float x = at.x + columnX(i);
                            if (players[i]->id == selected)
                                listDraw->AddRectFilled({x + 2, at.y}, {x + cell - 2, at.y + rowHeight}, UiColor::ScaleAlpha(UiColor::Lerp(Palette::BoxBg, Palette::Accent, 0.12f), alpha));
                            else if (static_cast<int>(i) == hoveredCol)
                                listDraw->AddRectFilled({x + 2, at.y}, {x + cell - 2, at.y + rowHeight}, UiColor::ScaleAlpha(Palette::Fill, alpha * 0.45f));
                        }
                        if (rowHovered) listDraw->AddRectFilled(at, {at.x + tableWidth, at.y + rowHeight}, UiColor::ScaleAlpha(Palette::BoxHover, alpha * 0.55f));
                        Hairline(at, tableWidth);
                        TextAt({at.x + 6, textY + (showBars ? 2.0f : 0.0f)}, labelWidth - 12, label, Palette::Text, summaryRow, 0.84f);
                        if (help) HoverTooltip(at, {labelWidth, rowHeight}, help);
                        for (std::size_t i = 0; i < players.size(); ++i) {
                            const auto& p = *players[i];
                            const float x = at.x + columnX(i);
                            const bool counted = texts[i] != "--";
                            if (best[i]) {
                                const ImU32 pillBg = UiColor::Lerp(Palette::BoxBg, TeamColor(s, p), 0.22f);
                                listDraw->AddRectFilled({x + 5, textY - 1}, {x + cell - 5, textY + line * 0.84f + 2}, UiColor::ScaleAlpha(pillBg, alpha), 4);
                            }
                            if (showBars && counted && scaleMax > 0) {
                                const float ratio = static_cast<float>(std::clamp(values[i] / scaleMax, 0.0, 1.0));
                                const float trackLeft = x + 8, trackWidth = (std::max)(0.0f, cell - 16), barY = at.y + rowHeight - 4.0f;
                                if (trackWidth > 4) {
                                    listDraw->AddRectFilled({trackLeft, barY}, {trackLeft + trackWidth, barY + 2.5f}, UiColor::ScaleAlpha(Palette::Fill, alpha * 0.55f), 1.5f);
                                    if (ratio > 0) listDraw->AddRectFilled({trackLeft, barY}, {trackLeft + (std::max)(3.0f, trackWidth * ratio), barY + 2.5f}, UiColor::ScaleAlpha(TeamColor(s, p), alpha * (best[i] ? 0.90f : 0.45f)), 1.5f);
                                }
                            }
                            CenterText(x + 4, cell - 8, textY, texts[i], best[i] ? Palette::Text : !counted ? Palette::TextFaint : Palette::TextMuted, best[i] || summaryRow, 0.84f);
                            ImGui::SetCursorScreenPos({x, at.y});
                            ImGui::PushID(rowIndex * 32 + static_cast<int>(i));
                            if (ImGui::InvisibleButton("##cell", {cell, rowHeight})) SelectPlayer(p);
                            if (ImGui::IsItemHovered()) {
                                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                                std::string tip = PlayerName(s, p) + "  (" + ChampionName(p) + ")\n" + label + ": " + (counted ? exactTexts[i] : "Not applicable");
                                if (counted && ranks[i] > 0 && eligibleCount > 1) tip += "  (#" + std::to_string(ranks[i]) + " of " + std::to_string(eligibleCount) + ")";
                                if (help) tip += std::string("\n") + help;
                                UiWidgets::Tooltip(tip.c_str());
                            }
                            ImGui::PopID();
                        }
                        ImGui::SetCursorScreenPos({at.x, at.y + rowHeight});
                        ++rowIndex;
                    };

                    std::vector<std::string> texts(players.size()), exactTexts(players.size());
                    std::vector<double> values(players.size());
                    std::vector<bool> best(players.size());
                    std::vector<int> ranks(players.size());

                    if (statsFilter == 0) {
                        double top = 0;
                        for (std::size_t i = 0; i < players.size(); ++i) {
                            values[i] = OverallScore(s, *players[i]);
                            top = (std::max)(top, values[i]);
                        }
                        for (std::size_t i = 0; i < players.size(); ++i) {
                            texts[i] = Number(values[i]);
                            exactTexts[i] = texts[i];
                            best[i] = values[i] > 0 && values[i] == top;
                            int better = 1;
                            for (std::size_t j = 0; j < players.size(); ++j)
                                if (values[j] > values[i]) ++better;
                            ranks[i] = better;
                        }
                        drawRow("Overall", "Average of each player's four strongest values against the best in the match, so tanks and supports count too.", texts, exactTexts, values, best, ranks, static_cast<int>(players.size()), top, true, true);

                        // Compact Cheat check summary row inside All stats; clicking jumps straight to the Cheat check view.
                        const auto cheatAt = ImGui::GetCursorScreenPos();
                        const float cheatTextY = cheatAt.y + (rowHeight - line * 0.84f) * 0.5f;
                        const bool cheatHovered = listHovered && io.MousePos.x >= cheatAt.x && io.MousePos.x < cheatAt.x + tableWidth && io.MousePos.y >= cheatAt.y && io.MousePos.y < cheatAt.y + rowHeight;
                        if (cheatHovered) listDraw->AddRectFilled(cheatAt, {cheatAt.x + tableWidth, cheatAt.y + rowHeight}, UiColor::ScaleAlpha(Palette::BoxHover, alpha * 0.55f));
                        Hairline(cheatAt, tableWidth);
                        TextAt({cheatAt.x + 6, cheatTextY}, labelWidth - 12, "Cheat check", Palette::Text, false, 0.84f);
                        HoverTooltip(cheatAt, {labelWidth, rowHeight}, "What the check found per player. Click one to see every finding.");
                        for (std::size_t i = 0; i < players.size(); ++i) {
                            const auto& p = *players[i];
                            const float x = cheatAt.x + columnX(i);
                            const bool flagged = Flagged(p);
                            if (p.id == selected)
                                listDraw->AddRectFilled({x + 2, cheatAt.y}, {x + cell - 2, cheatAt.y + rowHeight}, UiColor::ScaleAlpha(UiColor::Lerp(Palette::BoxBg, Palette::Accent, 0.12f), alpha));
                            else if (static_cast<int>(i) == hoveredCol)
                                listDraw->AddRectFilled({x + 2, cheatAt.y}, {x + cell - 2, cheatAt.y + rowHeight}, UiColor::ScaleAlpha(Palette::Fill, alpha * 0.45f));
                            std::string tag = "--";
                            ImU32 fg = Palette::TextFaint;
                            if (flagged) {
                                tag = CheatKindLabel(p.combat, true);
                                fg = DetectionColor(p.combat.detection);
                                listDraw->AddRectFilled({x + 5, cheatTextY - 1}, {x + cell - 5, cheatTextY + line * 0.84f + 2}, UiColor::ScaleAlpha(UiColor::Lerp(Palette::BoxBg, fg, 0.22f), alpha), 4);
                            } else if (p.combat.detection == Detection::NoUnusualActivity) {
                                tag = "Clear";
                                fg = Palette::Success;
                            }
                            CenterText(x + 4, cell - 8, cheatTextY, tag, fg, flagged, 0.84f);
                            ImGui::SetCursorScreenPos({x, cheatAt.y});
                            ImGui::PushID(9000 + static_cast<int>(i));
                            if (ImGui::InvisibleButton("##cheatRowCell", {cell, rowHeight})) {
                                if (flagged)
                                    OpenCheatCheck(p.id);
                                else
                                    SelectPlayer(p);
                            }
                            if (ImGui::IsItemHovered()) {
                                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                                DetectionHelp(p.combat);
                            }
                            ImGui::PopID();
                        }
                        ImGui::SetCursorScreenPos({cheatAt.x, cheatAt.y + rowHeight});
                        ++rowIndex;
                    }

                    const char* group = nullptr;
                    const char* onlyGroup = statsFilter >= 1 && statsFilter <= 4 ? groupFilterNames[statsFilter] : nullptr;
                    for (const auto& c : Categories()) {
                        if (onlyGroup && std::string_view(c.group) != onlyGroup) continue;
                        // A view of one group is already named by its segment.
                        if (!onlyGroup && (!group || std::string_view(group) != c.group)) {
                            group = c.group;
                            const auto title = ImGui::GetCursorScreenPos();
                            TextAt({title.x + 6, title.y + (groupHeight - line * 0.80f) * 0.5f + 1}, tableWidth - 12, group, Palette::TextMuted, true, 0.80f);
                            listDraw->AddLine({title.x + 6, title.y + groupHeight - 2}, {title.x + tableWidth - 6, title.y + groupHeight - 2}, UiColor::ScaleAlpha(Palette::Divider, alpha));
                            ImGui::SetCursorScreenPos({title.x, title.y + groupHeight});
                        }
                        const auto ranked = Ranked(s, c, MaximumPlayers, false);
                        const double bestValue = ranked.empty() ? 0 : c.value(*ranked.front());
                        double scaleMax = 0;
                        int eligibleCount = 0;
                        for (std::size_t i = 0; i < players.size(); ++i) {
                            const auto& p = *players[i];
                            const bool counted = !c.eligible || c.eligible(p);
                            values[i] = counted ? c.value(p) : 0.0;
                            if (counted) {
                                scaleMax = (std::max)(scaleMax, values[i]);
                                ++eligibleCount;
                            }
                            texts[i] = counted ? CategoryText(c, p, false) : "--";
                            exactTexts[i] = counted ? CategoryText(c, p, true) : "--";
                            best[i] = counted && !ranked.empty() && values[i] == bestValue;
                            ranks[i] = 0;
                            if (counted) {
                                const auto found = std::find(ranked.begin(), ranked.end(), &p);
                                if (found != ranked.end()) ranks[i] = static_cast<int>(found - ranked.begin()) + 1;
                            }
                        }
                        drawRow(c.title, c.note, texts, exactTexts, values, best, ranks, eligibleCount, scaleMax, !c.lowerIsBetter, false);
                    }
                    ImGui::Dummy({tableWidth, 4});
                }
                EndScrollList();
            }
            UiWidgets::EndCard();
        }

    } // namespace

    void RankingsPage(const Snapshot& s) {
        struct Hover {
            int pending = -1;
            float seconds = 0;
            int revealed = -1;
            ImVec2 origin{};
            ImRect layer;
        };
        static Hover hover;

        UiWidgets::SectionHeader(s.active ? "Live rankings" : "Final rankings");
        ImGui::Spacing();
        const auto categories = RankingCategories();
        const float gap = ImGui::GetStyle().ItemSpacing.x;
        const float width = ImGui::GetContentRegionAvail().x;
        const int columns = std::clamp(static_cast<int>((width + gap) / (ImGui::GetFontSize() * 15 + gap)), 1, 4);
        const float cell = (width - gap * static_cast<float>(columns - 1)) / static_cast<float>(columns);
        // The standings stay open while the pointer is over their layer.
        const bool overLayer = hover.pending >= 0 && hover.pending == hover.revealed && ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows) && hover.layer.Contains(ImGui::GetMousePos());
        int hovered = overLayer ? hover.revealed : -1;
        ImVec2 origin = hover.origin;
        for (int i = 0; i < static_cast<int>(categories.size()); ++i) {
            if (i % columns) ImGui::SameLine(0, gap);
            RankingCard(s, categories[i].stat, cell);
            if (overLayer || !ImGui::IsItemHovered()) continue;
            hovered = i;
            origin = ImGui::GetItemRectMin();
        }

        // They open only once the pointer rests on a card, so passing over does nothing.
        constexpr float StandingsDelay = 0.4f;
        if (hovered != hover.pending) {
            hover.pending = hovered;
            hover.seconds = 0;
        } else if (hovered >= 0) {
            hover.seconds += ImGui::GetIO().DeltaTime;
        }
        const bool expanded = hovered >= 0 && hover.seconds >= StandingsDelay;
        if (expanded) {
            hover.revealed = hovered;
            hover.origin = origin;
        }
        const float reveal = SmoothAnimation(ImGui::GetID("standingsReveal"), expanded ? 1.0f : 0.0f, 18.0f);
        if (hover.revealed >= 0 && reveal > 0.02f)
            hover.layer = RankingLayer(s, categories[hover.revealed].stat, hover.origin, cell, reveal > 0.97f ? 1.0f : reveal);
        else if (!expanded)
            hover.revealed = -1;
    }

    void StatsPage(const Snapshot& s) {
        const float width = ImGui::GetContentRegionAvail().x, height = PageHeight();
        const auto columns = Columns(ImGui::GetCursorScreenPos().x, width, {0.71f, 0.29f});
        StatsTable(s, {columns[0].width, height});
        ImGui::SameLine(0, ColumnGap());
        PlayerInspector(s, selected, {columns[1].width, height});
    }

} // namespace MatchLedger::Ui::Detail::Legacy
