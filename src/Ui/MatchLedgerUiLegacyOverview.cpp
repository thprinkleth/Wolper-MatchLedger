#include "Ui/MatchLedgerUiLegacy.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <numeric>
#include <span>
#include <string>
#include <vector>

#include "Model/MatchLedgerCombat.h"
#include "src/Overlay/UiFeedback.h"

namespace MatchLedger::Ui::Detail::Legacy {

    void PlayerButton(const Player& p, float width, float height) {
        ImGui::PushID(p.id);
        if (ImGui::InvisibleButton("##choose", {width, height})) SelectPlayer(p);
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImGui::PopID();
    }

    void OpenCheatCheck(int playerId) {
        selected = playerId;
        statsFilter = 5;
        page = AllStats;
    }

    void DetectionHelp(const CombatStats& combat) {
        if (!ImGui::IsItemHovered()) return;
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 26);
        if (combat.detection > Detection::NoUnusualActivity) {
            for (const auto& finding : combat.findings) {
                const std::vector<UiWidgets::Fact> facts{{DetectionLabel(finding.level), DetectionColor(finding.level), true}, {CheatLabel(finding.kind), Palette::Text}};
                const float width = UiWidgets::FactLineWidth(facts);
                UiWidgets::FactLine(ImGui::GetCursorScreenPos(), width, facts);
                ImGui::Dummy({width, ImGui::GetTextLineHeight()});
            }
            ImGui::Spacing();
        }

        ImGui::TextUnformatted("Checks ability use and aim.");
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }

    float DetectionPills(const Player& p, const char* noData, float right, float y, float scale) {
        if (!Flagged(p)) {
            const bool clear = p.combat.detection == Detection::NoUnusualActivity;
            const char* label = clear ? "Clear" : noData;
            const float width = PillWidth(label, false, scale);
            DrawPill({right - width, y}, label, clear ? Palette::Success : Palette::TextMuted, clear ? Palette::Success : Palette::Raised, clear ? 0.12f : 0.32f, false, scale);
            return width;
        }

        const ImU32 color = DetectionColor(p.combat.detection);
        const char* level = DetectionLabel(p.combat.detection);
        const char* kind = CheatKindLabel(p.combat);
        const float gap = ImGui::GetFontSize() * 0.3f;
        const float kindX = right - PillWidth(kind, true, scale);
        const float levelX = kindX - gap - PillWidth(level, true, scale);
        DrawPill({levelX, y}, level, color, color, 0.16f, true, scale);
        DrawPill({kindX, y}, kind, Palette::Text, Palette::Raised, 0.32f, true, scale);
        return right - levelX;
    }

    namespace {
        ImU32 CheckDot(Detection detection) {
            if (detection == Detection::NoUnusualActivity) return Palette::Success;
            return detection == Detection::Unavailable ? Palette::TextFaint : DetectionColor(detection);
        }

        void TeamHeading(const Snapshot& s, bool firstSide, float width) {
            const auto at = ImGui::GetCursorScreenPos();
            const float line = ImGui::GetTextLineHeight();
            ImGui::GetWindowDrawList()->AddCircleFilled({at.x + 4, at.y + line * 0.5f}, 4, UiColor::ScaleAlpha(firstSide ? AllyColor : EnemyColor, ImGui::GetStyle().Alpha));
            TextAt({at.x + 14, at.y}, width - 14, SideName(s, firstSide), Palette::TextMuted, true, 0.85f);
            ImGui::Dummy({width, line});
        }

        void Identity(const Snapshot& s, const Player& p, float reserved) {
            const auto origin = ImGui::GetCursorScreenPos();
            const float width = ImGui::GetContentRegionAvail().x, icon = std::round(ImGui::GetFontSize() * 2.8f);
            const float textX = origin.x + icon + 12, textWidth = width - icon - 12 - reserved;
            const float line = ImGui::GetTextLineHeight(), center = origin.y + icon * 0.5f;
            TeamPortrait(s, p, origin, icon);
            const std::string name = PlayerName(s, p);
            const float nameWidth = (std::min)(textWidth - 12, TextWidth(name, true, 1.12f) + 2);
            TextAt({textX, center - line * 1.15f - 1}, nameWidth, name, NameColor(p), true, 1.12f);
            if (Flagged(p)) ImGui::GetWindowDrawList()->AddCircleFilled({textX + nameWidth + 6, center - line * 0.55f}, 3.5f, UiColor::ScaleAlpha(DetectionColor(p.combat.detection), ImGui::GetStyle().Alpha));
            UiWidgets::FactLine({textX, center + 2}, textWidth, {{ChampionName(p), Palette::Text}, {VersusAverage(s, p), Palette::TextMuted}}, 0.88f);
            ImGui::Dummy({width, icon});
        }

        void BeginPlayerRow(float width, float height) {
            const auto at = ImGui::GetCursorScreenPos();
            if (ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(at, {at.x + width, at.y + height})) ImGui::GetWindowDrawList()->AddRectFilled({at.x - 4, at.y - 2}, {at.x + width + 4, at.y + height + 2}, UiColor::ScaleAlpha(Palette::BoxHover, ImGui::GetStyle().Alpha), Metrics::ControlRounding);
        }

        float TableRow() {
            return std::round(ImGui::GetFontSize() * 2.0f);
        }

        float ListRow() {
            return std::round(ImGui::GetFontSize() * 2.4f);
        }

        void SupportHealing(const Snapshot& s, const Player& support, float width, float rowSpacing) {
            const float font = ImGui::GetFontSize();
            const float supportHeight = BlockRowHeight(), recipientHeight = LineIcon();
            const auto top = ImGui::GetCursorScreenPos();
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {ImGui::GetStyle().ItemSpacing.x, rowSpacing});
            struct PopSpacing {
                ~PopSpacing() {
                    ImGui::PopStyleVar();
                }
            } popSpacing;
            BeginPlayerRow(width, supportHeight);
            const std::string total = Compact(support.scores.healing) + " healing";
            const float totalWidth = TextWidth(total, false, 0.88f) + 2;
            PlayerCell(s, support, top, width - totalWidth - 10, supportHeight);
            TextAt({top.x + width - totalWidth, top.y + (supportHeight - ImGui::GetTextLineHeight()) * 0.5f}, totalWidth + 1, total, Palette::TextMuted, false, 0.88f);
            PlayerButton(support, width, supportHeight);
            const auto recipients = Recipients(s, support);
            // A narrow card spends its width on the names.
            const float indent = width < font * 20 ? 0 : BlockIcon() + IconGap;
            if (recipients.empty()) {
                TextAt({top.x + indent, ImGui::GetCursorScreenPos().y}, width - indent, "No healing on allies yet.", Palette::TextMuted, false, 0.85f);
                ImGui::Dummy({width, ImGui::GetTextLineHeightWithSpacing()});
                return;
            }

            double sum = 0;
            for (const auto& recipient : recipients)
                sum += recipient.healing;
            const float valueWidth = font * 6.5f;
            for (std::size_t i = 0; i < (std::min)(recipients.size(), std::size_t{4}); ++i) {
                const auto& [player, healing] = recipients[i];
                const auto at = ImGui::GetCursorScreenPos();
                const float x = at.x + indent;
                ImGui::SetCursorScreenPos({x, at.y});
                BeginPlayerRow(width - indent, recipientHeight);
                // Below that width the name takes the bar's room.
                const bool room = width - indent - valueWidth >= font * 11;
                const float cellWidth = (width - indent - valueWidth) * (room ? 0.62f : 1.0f);
                const float textY = at.y + (recipientHeight - ImGui::GetTextLineHeight()) * 0.5f;
                PlayerCell(s, *player, {x, at.y}, cellWidth - 8, recipientHeight);
                const float barX = x + cellWidth;
                if (room) Bar({barX, at.y + recipientHeight * 0.5f - 2}, at.x + width - valueWidth - barX - 8, healing, recipients.front().healing, Palette::Success);
                char share[24];
                std::snprintf(share, sizeof(share), "%.0f%%", 100.0 * healing / sum);
                const std::string value = Compact(healing) + "  " + share;
                const float textWidth = (std::min)(valueWidth, TextWidth(value, true) + 2);
                TextAt({at.x + width - textWidth, textY}, textWidth + 1, value, Palette::Text, true);
                PlayerButton(*player, width - indent, recipientHeight);
            }
        }

        void HealingCard(const Snapshot& s, const Player* focus, ImVec2 size) {
            if (BeginScrollCard("nowHealing", size)) {
                CardTitle("Who healed whom");
                const float inner = ImGui::GetContentRegionAvail().x, font = ImGui::GetFontSize();
                const auto supports = Supports(s, focus ? focus->team : -1);
                if (supports.empty()) {
                    TextAt(ImGui::GetCursorScreenPos(), inner, "No supports in this match.", Palette::TextMuted, false, 0.88f);
                    ImGui::Dummy({inner, ImGui::GetTextLineHeightWithSpacing()});
                }
                const float spacing = ImGui::GetStyle().ItemSpacing.y;
                const float rowSpacing = (std::max)(spacing, ListRow() - LineIcon());
                const int firstTeam = Sides(s).first;
                int team = -2;
                for (const auto* support : supports) {
                    if (support->team != team) {
                        if (team != -2) ImGui::Dummy({inner, std::round(font * 0.4f)});
                        team = support->team;
                        TeamHeading(s, team == firstTeam, inner);
                    }
                    ImGui::PushID(support->id);
                    SupportHealing(s, *support, inner, rowSpacing);
                    ImGui::PopID();
                    ImGui::Spacing();
                }
            }

            EndScrollCard();
        }

        void CalibrationBody(const Snapshot& s, const Player& local, float width) {
            const auto& c = s.calibration;
            if (tripSession != s.session || local.horizontalDistance < tripBase) {
                tripSession = s.session;
                tripBase = local.horizontalDistance;
            }

            char scale[48];
            std::snprintf(scale, sizeof(scale), "1 m = %.1f units", 1.0 / MetresPerUnit);
            TextAt(ImGui::GetCursorScreenPos(), width, scale, Palette::TextFaint, false, 0.88f);
            ImGui::Dummy({width, ImGui::GetTextLineHeight()});
            Stats({{"Height", Units(c.collisionHeight)}, {"Eye height", Units(c.eyeHeight)}, {"Width", Units(c.collisionRadius * 2)}, {"Last jump", Units(c.lastJump)}, {"Run speed", Speed(c.groundSpeed)}, {"Speed now", Speed(c.speed)}, {"Trip, horizontal", Units(local.horizontalDistance - tripBase)}}, 2, width);
            if (UiWidgets::Button("Reset trip", {width, ImGui::GetFrameHeight()})) tripBase = local.horizontalDistance;
        }

        void NowCheatLine(const Snapshot& s) {
            const float font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight(), frame = ImGui::GetFrameHeight(), height = frame + std::round(font * 0.6f);
            const auto at = ImGui::GetCursorScreenPos();
            const float width = ImGui::GetContentRegionAvail().x, pad = Metrics::CardPadding;
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            const Player* worst = nullptr;
            std::size_t checked = 0, flagged = 0;
            for (const auto& [id, p] : s.players) {
                checked += p.combat.detection != Detection::Unavailable;
                if (!Flagged(p)) continue;
                ++flagged;
                if (!worst || p.combat.detection > worst->combat.detection) worst = &p;
            }
            const ImU32 cardBg = worst ? UiColor::Lerp(Palette::BoxBg, DetectionColor(worst->combat.detection), 0.08f) : Palette::BoxBg;
            draw->AddRectFilled(at, {at.x + width, at.y + height}, UiColor::ScaleAlpha(cardBg, alpha), Metrics::CardRounding);
            draw->AddRect(at, {at.x + width, at.y + height}, UiColor::ScaleAlpha(Palette::Rim, alpha), Metrics::CardRounding);
            const float textY = at.y + (height - line) * 0.5f;
            const float titleWidth = TextWidth("Cheat check", true) + 2;
            TextAt({at.x + pad, textY}, titleWidth, "Cheat check", Palette::Text, true);
            const float openWidth = font * 4.4f, buttonY = at.y + (height - frame) * 0.5f;
            float end = at.x + width - pad - openWidth - font;
            float x = at.x + pad + titleWidth + font;
            ImGui::SetCursorScreenPos({at.x + width - pad - openWidth, buttonY});
            if (UiWidgets::Button("Open", {openWidth, frame})) OpenCheatCheck(worst ? worst->id : selected);
            if (ImGui::IsItemHovered()) UiWidgets::Tooltip("Open the Cheat check view inside Stats.");
            if (worst) {
                if (const float report = ReportButton(*worst, end + font * 0.5f, buttonY, frame)) end -= report + font * 0.5f;
            }
            const float pillY = at.y + (height - PillHeight(0.82f)) * 0.5f;
            if (worst) {
                const ImU32 color = DetectionColor(worst->combat.detection);
                const float sevStart = x;
                x += DrawPill({x, pillY}, DetectionLabel(worst->combat.detection), color, color, 0.16f, true, 0.82f, color) + font * 0.4f;
                x += DrawPill({x, pillY}, CheatKindLabel(worst->combat), color, color, 0.12f, true, 0.82f) + font * 0.65f;
                ImGui::SetCursorScreenPos({sevStart, pillY});
                if (ImGui::InvisibleButton("##nowCheatJump", {(std::max)(1.0f, x - sevStart - font * 0.65f), PillHeight(0.82f)})) OpenCheatCheck(worst->id);
                if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                DetectionHelp(worst->combat);
                // A fixed cell keeps any "+N more" note aligned regardless of player name width.
                const float cellStart = x, cellWidth = (std::min)(font * 12.5f, (std::max)(font * 6.0f, end - cellStart));
                PlayerCell(s, *worst, {cellStart, at.y}, cellWidth, (std::min)(height, BlockRowHeight() - 1));
                x += cellWidth + font * 0.5f;
                if (flagged > 1 && end > x) TextAt({x, textY}, end - x, "+" + std::to_string(flagged - 1) + " more", Palette::TextMuted);
                ImGui::SetCursorScreenPos({cellStart, at.y});
                if (end > cellStart) PlayerButton(*worst, end - cellStart, height);
                DetectionHelp(worst->combat);
            } else if (checked) {
                x += DrawPill({x, pillY}, "Nothing unusual", Palette::Success, Palette::Success, 0.14f, false, 0.82f, Palette::Success) + font * 0.7f;
                TextAt({x, textY}, end - x, std::to_string(checked) + " of " + std::to_string(s.players.size()) + " players checked", Palette::TextMuted);
            } else {
                DrawPill({x, pillY}, "No data yet", Palette::TextMuted, Palette::Raised, 0.35f, false, 0.82f);
            }
            ImGui::SetCursorScreenPos(at);
            ImGui::Dummy({width, height});
        }

        struct NowColumn {
            const char* label;
            double (*value)(const Player&);
            std::string (*text)(const Player&);
            std::string (*teamTotal)(const Snapshot&, int team); // Empty for a value that does not add up.
            float widthShare;
            bool wideOnly;
        };

        int TeamScore(const Snapshot& s, int team, int Scores::* score) {
            int total = 0;
            for (const auto& [id, p] : s.players)
                if (p.team == team) total += p.scores.*score;
            return total;
        }

        const NowColumn nowColumns[] = {
            {"K / D / A", [](const Player& p) { return static_cast<double>(p.scores.kills); }, [](const Player& p) { return Kda(p); }, [](const Snapshot& s, int team) { return std::to_string(TeamScore(s, team, &Scores::kills)) + " / " + std::to_string(TeamScore(s, team, &Scores::deaths)) + " / " + std::to_string(TeamScore(s, team, &Scores::assists)); }, 1.45f, false},
            {"Damage", [](const Player& p) { return static_cast<double>(p.scores.damage); }, [](const Player& p) { return Number(p.scores.damage); }, [](const Snapshot& s, int team) { return Compact(TeamScore(s, team, &Scores::damage)); }, 1, false},
            // Only supports rank here, since other champions mostly heal themselves.
            {"Healing", [](const Player& p) { return Healer(p) ? static_cast<double>(p.scores.healing) : 0.0; }, [](const Player& p) { return Healer(p) && p.scores.healing ? Compact(p.scores.healing) : std::string("--"); }, [](const Snapshot& s, int team) { return Compact(TeamScore(s, team, &Scores::healing)); }, 1, false},
            {"Shielding", [](const Player& p) { return static_cast<double>(p.scores.shielding); }, [](const Player& p) { return p.scores.shielding ? Compact(p.scores.shielding) : std::string("--"); }, [](const Snapshot& s, int team) { return Compact(TeamScore(s, team, &Scores::shielding)); }, 1, true},
            {"On shields", [](const Player& p) { return p.damageToShields; }, [](const Player& p) { return p.damageToShields > 0 ? Compact(p.damageToShields) : std::string("--"); },
             [](const Snapshot& s, int team) {
                 double total = 0;
                 for (const auto& [id, p] : s.players)
                     if (p.team == team) total += p.damageToShields;
                 return Compact(total);
             },
             1.1f, true},
            {"Hit rate",
             [](const Player& p) {
                 const auto [hits, shots] = HitCounts(p);
                 return shots ? static_cast<double>(hits) / static_cast<double>(shots) : 0.0;
             },
             [](const Player& p) {
                 const auto [hits, shots] = HitCounts(p);
                 return Rate(hits, shots);
             },
             nullptr, 1, false},
            {"Abilities", [](const Player& p) { return static_cast<double>(p.abilities); }, [](const Player& p) { return Number(static_cast<double>(p.abilities)); },
             [](const Snapshot& s, int team) {
                 double total = 0;
                 for (const auto& [id, p] : s.players)
                     if (p.team == team) total += static_cast<double>(p.abilities);
                 return Number(total);
             },
             1, true},
        };

        constexpr int NowDamageColumn = 1;

        void NowTableCard(const Snapshot& s, ImVec2 size) {
            static int nowSort = NowDamageColumn;
            if (BeginScrollCard("nowTable", size)) {
                // The rows stop short of the scroll bar.
                const float inner = ImGui::GetContentRegionAvail().x - ScrollGutter(), font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight();
                const float preferredName = std::clamp(inner * 0.3f, font * 7.5f, font * 13);
                std::array<float, std::size(nowColumns)> labelRoom{};
                for (std::size_t i = 0; i < std::size(nowColumns); ++i)
                    labelRoom[i] = TextWidth(nowColumns[i].label, true, 0.85f) + font * 0.75f;
                std::vector<int> shown;
                float needed = 0;
                for (int i = 0; i < static_cast<int>(std::size(nowColumns)); ++i) {
                    shown.push_back(i);
                    needed += labelRoom[i];
                }
                // Optional columns give way from the right until every label has room.
                while (needed > inner - preferredName) {
                    const auto optional = std::find_if(shown.rbegin(), shown.rend(), [](int i) { return nowColumns[i].wideOnly; });
                    if (optional == shown.rend()) break;
                    needed -= labelRoom[*optional];
                    shown.erase(std::next(optional).base());
                }
                if (std::find(shown.begin(), shown.end(), nowSort) == shown.end()) nowSort = NowDamageColumn;
                float shares = 0;
                for (const int i : shown)
                    shares += nowColumns[i].widthShare;
                // Then names give up room, and only past their minimum do the columns squeeze.
                const float nameWidth = std::clamp(inner - needed, font * 7.5f, preferredName);
                const float squeeze = (std::min)(1.0f, (inner - nameWidth) / needed);
                const float spare = (std::max)(0.0f, inner - nameWidth - needed);
                const auto columnWidthOf = [&](int i) { return labelRoom[i] * squeeze + spare * nowColumns[i].widthShare / shares; };
                const auto header = ImGui::GetCursorScreenPos();
                auto* draw = ImGui::GetWindowDrawList();
                const float alpha = ImGui::GetStyle().Alpha;
                TextAt({header.x + 6, header.y}, nameWidth - 6, "Player", Palette::TextFaint, true, 0.85f);
                float right = header.x + nameWidth;
                for (const int i : shown) {
                    const float columnWidth = columnWidthOf(i);
                    right += columnWidth;
                    const bool sorted = nowSort == i;
                    RightText(right - 4, header.y, nowColumns[i].label, sorted ? Palette::AccentBright : Palette::TextFaint, true, 0.85f);
                    if (sorted && columnWidth >= TextWidth(nowColumns[i].label, true, 0.85f) + 20) {
                        const float arrowX = right - TextWidth(nowColumns[i].label, true, 0.85f) - 14, arrowY = header.y + line * 0.5f;
                        draw->AddTriangleFilled({arrowX - 3.5f, arrowY - 2}, {arrowX + 3.5f, arrowY - 2}, {arrowX, arrowY + 3}, UiColor::ScaleAlpha(Palette::AccentBright, alpha));
                    }
                    ImGui::SetCursorScreenPos({right - columnWidth, header.y - 2});
                    ImGui::PushID(i);
                    if (ImGui::InvisibleButton("##sort", {columnWidth, line + 4})) {
                        nowSort = i;
                        UiFeedback::Play(UiFeedback::Sound::Click);
                    }
                    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    ImGui::PopID();
                }
                ImGui::SetCursorScreenPos({header.x, header.y + line + 6});
                const auto& sort = nowColumns[nowSort];
                std::vector<const Player*> rows;
                for (const auto& [id, p] : s.players)
                    rows.push_back(&p);
                std::stable_sort(rows.begin(), rows.end(), [&sort](const Player* a, const Player* b) { return sort.value(*a) > sort.value(*b); });
                const double best = rows.empty() ? 0 : sort.value(*rows.front());
                const auto [firstTeam, secondTeam] = Sides(s);
                const float footHeight = std::round(font * 1.6f), rowHeight = TableRow();
                const auto& io = ImGui::GetIO();
                const bool cardHovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
                for (const auto* p : rows) {
                    const auto at = ImGui::GetCursorScreenPos();
                    Hairline(at, inner);
                    const bool rowHovered = cardHovered && io.MousePos.x >= at.x && io.MousePos.x < at.x + inner && io.MousePos.y >= at.y && io.MousePos.y < at.y + rowHeight;
                    if (selected == p->id)
                        draw->AddRectFilled({at.x, at.y + 1}, {at.x + inner, at.y + rowHeight - 1}, UiColor::ScaleAlpha(UiColor::Lerp(Palette::BoxBg, Palette::Accent, 0.14f), alpha), Metrics::ControlRounding);
                    else if (rowHovered)
                        draw->AddRectFilled({at.x, at.y + 1}, {at.x + inner, at.y + rowHeight - 1}, UiColor::ScaleAlpha(Palette::BoxHover, alpha), Metrics::ControlRounding);
                    PlayerCell(s, *p, {at.x + 6, at.y}, nameWidth - 12, rowHeight);
                    float cellRight = at.x + nameWidth;
                    for (const int i : shown) {
                        const auto& column = nowColumns[i];
                        const float columnWidth = columnWidthOf(i);
                        cellRight += columnWidth;
                        const std::string text = column.text(*p);
                        const float textY = at.y + (rowHeight - line) * 0.5f;
                        if (nowSort != i || text == "--") {
                            RightText(cellRight - 4, textY, text, text == "--" ? Palette::TextFaint : Palette::TextMuted);
                            continue;
                        }
                        // Lifted by the bar under it, which needs a row of some height.
                        const bool bar = rowHeight >= font * 1.9f;
                        RightText(cellRight - 4, bar ? textY - 3 : textY, text, Palette::Text, true);
                        if (bar) {
                            const float barWidth = (std::min)(columnWidth - font * 0.6f, font * 3.4f);
                            Bar({cellRight - 4 - barWidth, textY + line - 1}, barWidth, column.value(*p), best, TeamColor(s, *p), 3);
                        }
                    }
                    ImGui::SetCursorScreenPos(at);
                    PlayerButton(*p, inner, rowHeight);
                    if (ImGui::IsItemHovered()) {
                        std::string tip = PlayerName(s, *p) + "  (" + ChampionName(*p) + ")\nK / D / A: " + Kda(*p) + "   Damage: " + Number(p->scores.damage);
                        if (Healer(*p) && p->scores.healing > 0) tip += "\nHealing: " + Number(p->scores.healing);
                        if (p->scores.shielding > 0) tip += "\nShielding: " + Number(p->scores.shielding);
                        UiWidgets::Tooltip(tip.c_str());
                    }
                    ImGui::SetCursorScreenPos({at.x, at.y + rowHeight});
                }
                for (const auto& [team, firstSide] : {std::pair{firstTeam, true}, std::pair{secondTeam, false}}) {
                    if (team < 0) continue;
                    const auto at = ImGui::GetCursorScreenPos();
                    Hairline(at, inner);
                    const float textY = at.y + (footHeight - line * 0.85f) * 0.5f;
                    draw->AddCircleFilled({at.x + 10, at.y + footHeight * 0.5f}, 4, UiColor::ScaleAlpha(firstSide ? AllyColor : EnemyColor, alpha));
                    TextAt({at.x + 20, textY}, nameWidth - 24, SideName(s, firstSide), Palette::TextMuted, false, 0.85f);
                    float cellRight = at.x + nameWidth;
                    for (const int i : shown) {
                        cellRight += columnWidthOf(i);
                        if (nowColumns[i].teamTotal) RightText(cellRight - 4, textY, nowColumns[i].teamTotal(s, team), Palette::TextMuted, false, 0.85f);
                    }
                    ImGui::SetCursorScreenPos({at.x, at.y + footHeight});
                }
                ImGui::Dummy({inner, 0});
            }
            EndScrollCard();
        }

        struct ActivityCell {
            const char* label;
            const char* name;
            double (*value)(const Player&);
        };

        const ActivityCell activityCells[] = {
            {"Alt fire", "Alternate fire", [](const Player& p) { return static_cast<double>(p.abilityUses[16]); }}, {"Q", "Ability 1", [](const Player& p) { return static_cast<double>(p.abilityUses[3]); }}, {"F", "Ability 2", [](const Player& p) { return static_cast<double>(p.abilityUses[4]); }},
            {"Ultimate", "Ultimate", [](const Player& p) { return static_cast<double>(p.abilityUses[2]); }},        {"Reloads", "Reloads", [](const Player& p) { return static_cast<double>(p.reloads); }},
        };

        void NowActivity(const Snapshot& s, const Player& p, float width) {
            const float font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight(), gap = std::round(font * 0.7f);
            const float cell = (width - gap * static_cast<float>(std::size(activityCells) - 1)) / static_cast<float>(std::size(activityCells));
            const auto at = ImGui::GetCursorScreenPos();
            for (std::size_t i = 0; i < std::size(activityCells); ++i) {
                const auto& c = activityCells[i];
                double best = 0;
                for (const auto& [id, other] : s.players)
                    best = (std::max)(best, c.value(other));
                const double value = c.value(p);
                const float x = at.x + static_cast<float>(i) * (cell + gap);
                TextAt({x, at.y}, cell, c.label, Palette::TextMuted, false, 0.85f);
                TextAt({x, at.y + line}, cell, Number(value), Palette::Text, true);
                Bar({x, at.y + line * 2.15f}, cell, value, best, TeamColor(s, p), 3);
                HoverTooltip({x, at.y}, {cell, line * 2.4f}, std::string(c.name) + ": " + Number(value) + ". Most in the match: " + Number(best));
            }
            ImGui::Dummy({width, line * 2.15f + 3});
        }

        // A heading, then one bar split by source, with what the named slots leave as Other. With healing's ranges, a
        // source's share shows as a range and the bar fades its unsure part. Help shows over the heading.
        void NowSources(const char* title, std::span<const SourceSlot> slots, const std::array<double, EquipSlots>& bySlot, double total, float width, const HealingBySource* ranges = nullptr, const char* help = nullptr) {
            struct Source {
                const char* name;
                double amount;
                double unsure;
                double couldAdd;
                ImU32 color;
            };

            if (total <= 0) return;
            double named = 0;
            std::vector<Source> sources;
            for (const auto& entry : slots) {
                const auto slot = static_cast<std::size_t>(entry.slot);
                const double amount = bySlot[slot];
                sources.push_back({entry.name, amount, ranges ? (std::min)(ranges->unsure[slot], amount) : 0.0, ranges ? ranges->couldAdd[slot] : 0.0, entry.color});
                named += amount;
            }
            total = (std::max)(total, named);
            sources.push_back({"Other", total - named, 0, 0, Palette::TextFaint});
            std::erase_if(sources, [](const Source& source) { return source.amount <= 0; });
            const auto share = [total](const Source& source) {
                const long low = std::lround(100.0 * (source.amount - source.unsure) / total);
                const long high = (std::min)(100L, std::lround(100.0 * (source.amount + source.couldAdd) / total));
                // A range narrower than 2 points reads as the single share.
                return high - low >= 2 ? std::to_string(low) + "-" + std::to_string(high) + "%" : Percent(100.0 * source.amount / total);
            };
            const float font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight();
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            auto at = ImGui::GetCursorScreenPos();
            UiWidgets::SubHeader(title);
            if (help) HoverTooltip(at, ImGui::GetItemRectSize(), help);
            at = ImGui::GetCursorScreenPos();
            float legendX = at.x;
            for (const auto& source : sources) {
                const std::string label = std::string(source.name) + " " + share(source);
                const float labelWidth = TextWidth(label, false, 0.82f) + 2;
                if (legendX + 11 + labelWidth > at.x + width) break;
                draw->AddRectFilled({legendX, at.y + line * 0.5f - 3.5f}, {legendX + 7, at.y + line * 0.5f + 3.5f}, UiColor::ScaleAlpha(source.color, alpha), 2);
                TextAt({legendX + 11, at.y}, labelWidth, label, Palette::TextFaint, false, 0.82f);
                legendX += 11 + labelWidth + font * 0.6f;
            }
            ImGui::Dummy({width, line});
            at = ImGui::GetCursorScreenPos();
            const float gap = 2, height = 9, usable = width - gap * static_cast<float>(sources.size() - 1);
            float x = at.x;
            for (const auto& source : sources) {
                const float part = usable * static_cast<float>(source.amount / total);
                const float sure = part * static_cast<float>((source.amount - source.unsure) / source.amount);
                if (sure > 0) draw->AddRectFilled({x, at.y}, {x + sure, at.y + height}, UiColor::ScaleAlpha(source.color, alpha), 2, sure < part ? ImDrawFlags_RoundCornersLeft : ImDrawFlags_RoundCornersAll);
                if (sure < part) draw->AddRectFilled({x + sure, at.y}, {x + part, at.y + height}, UiColor::ScaleAlpha(source.color, alpha * 0.4f), 2, sure > 0 ? ImDrawFlags_RoundCornersRight : ImDrawFlags_RoundCornersAll);
                HoverTooltip({x, at.y}, {part, height}, std::string(source.name) + ": " + Number(source.amount) + ", " + share(source));
                x += part + gap;
            }
            ImGui::Dummy({width, height});
        }

        void NowLives(const Snapshot& s, const Player& p, float width) {
            if (p.lives.empty()) return;
            const float font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight(), height = std::round(font * 1.4f), gap = 2;
            const auto top = ImGui::GetCursorScreenPos();
            UiWidgets::SubHeader("Lives");
            RightText(top.x + width, top.y, "Width: how long. Number: kills", Palette::TextFaint, false, 0.82f);
            const auto at = ImGui::GetCursorScreenPos();
            double total = 0;
            for (const auto& life : p.lives)
                total += (std::max)(1.0, life.end - life.start);
            const float usable = width - gap * static_cast<float>(p.lives.size() - 1);
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            float x = at.x;
            for (std::size_t i = 0; i < p.lives.size(); ++i) {
                const auto& life = p.lives[i];
                const double seconds = (std::max)(1.0, life.end - life.start);
                const float part = usable * static_cast<float>(seconds / total);
                draw->AddRectFilled({x, at.y}, {x + part, at.y + height}, UiColor::ScaleAlpha(life.kills >= 3 ? Palette::Raised : Palette::Fill, alpha), 4);
                if (life.kills > 0 && part >= font) CenterText(x, part, at.y + (height - line * 0.85f) * 0.5f, std::to_string(life.kills), Palette::Text, life.kills >= 3, 0.85f);
                std::string tip = "Life " + std::to_string(i + 1) + ", " + Duration(seconds) + ", " + Counted(static_cast<std::uint64_t>(life.kills), "kill", "kills");
                if (const auto killer = s.players.find(life.killer); killer != s.players.end()) tip += ", ended by " + PlayerName(s, killer->second);
                HoverTooltip({x, at.y}, {part, height}, tip);
                x += part + gap;
            }
            ImGui::Dummy({width, height});
        }

        void NowFights(const Snapshot& s, const Player& p, float width) {
            auto rows = Matchups(s, p);
            std::stable_sort(rows.begin(), rows.end(), [](const Matchup& a, const Matchup& b) { return a.dealt.damage > b.dealt.damage; });
            const float font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight(), number = font * 2.6f, gap = std::round(font * 0.4f);
            // A narrow card keeps the name, what was dealt and the kills. The rest moves to the tooltip.
            const bool narrow = width < font * 20;
            const float nameWidth = narrow ? width - number * 2 - gap * 2 : (std::min)(std::clamp(width * 0.33f, font * 8, font * 11), width - number * 4 - gap * 6);
            const float rowHeight = TableRow();
            const float barWidth = narrow ? 0 : (std::max)(0.0f, (width - nameWidth - number * 4 - gap * 6) * 0.5f), barHeight = std::round(font * 0.45f);
            const float takenRight = nameWidth + gap + number, leftBar = takenRight + gap, rightBar = leftBar + barWidth + 2;
            const float dealtLeft = narrow ? nameWidth + gap : rightBar + barWidth + gap, killsRight = narrow ? width : dealtLeft + number + gap + number, hitRight = width;
            const auto header = ImGui::GetCursorScreenPos();
            TextAt(header, nameWidth, "Opponent", Palette::TextFaint, true, 0.85f);
            if (!narrow) RightText(header.x + takenRight, header.y, "Taken", Palette::TextFaint, true, 0.85f);
            TextAt({header.x + dealtLeft, header.y}, number, "Dealt", Palette::TextFaint, true, 0.85f);
            RightText(header.x + killsRight, header.y, "Kills", Palette::TextFaint, true, 0.85f);
            if (!narrow) RightText(header.x + hitRight, header.y, "Hit", Palette::TextFaint, true, 0.85f);
            ImGui::Dummy({width, line});
            if (rows.empty()) {
                TextAt(ImGui::GetCursorScreenPos(), width, "No opponents recorded yet.", Palette::TextMuted, false, 0.88f);
                ImGui::Dummy({width, line});
                return;
            }

            double largest = 1;
            for (const auto& row : rows)
                largest = (std::max)({largest, row.dealt.damage, row.taken.damage});
            for (const auto& row : rows) {
                const auto at = ImGui::GetCursorScreenPos();
                const float y = at.y + (rowHeight - line) * 0.5f, barY = at.y + (rowHeight - barHeight) * 0.5f;
                Hairline(at, width);
                BeginPlayerRow(width, rowHeight);
                const auto& other = *row.opponent;
                PlayerCell(s, other, at, nameWidth - 4, rowHeight);
                if (!narrow) RightText(at.x + takenRight, y, Compact(row.taken.damage), Palette::TextMuted, false, 0.92f);
                if (barWidth >= font) {
                    Bar({at.x + leftBar, barY}, barWidth, row.taken.damage, largest, TeamColor(s, other), barHeight, true);
                    Bar({at.x + rightBar, barY}, barWidth, row.dealt.damage, largest, TeamColor(s, p), barHeight);
                }
                TextAt({at.x + dealtLeft, y}, number, Compact(row.dealt.damage), Palette::Text, true, 0.92f);
                const auto balance = row.KillBalance();
                RightText(at.x + killsRight, y, std::to_string(row.dealt.kills) + " : " + std::to_string(row.taken.kills), balance > 0 ? Palette::Success : balance < 0 ? Palette::Danger : Palette::TextMuted, true, 0.92f);
                // A projectile hit rate only exists in total, not per opponent.
                const bool hasRate = !p.ProjectileWeapon() && row.dealt.aim.shots >= 10;
                const std::string rate = hasRate ? Rate(row.dealt.aim.hits, row.dealt.aim.shots) : "--";
                if (!narrow) RightText(at.x + hitRight, y, rate, hasRate ? Palette::TextMuted : Palette::TextFaint, false, 0.92f);
                const auto average = row.dealt.AverageDamagePerKill();
                std::string tip = "Average damage per kill: " + (average ? Number(*average) : std::string("--")) + "\nAssists: " + std::to_string(row.dealt.assists);
                if (narrow) tip = "Taken: " + Number(row.taken.damage) + "\nHit rate: " + rate + "\n" + tip;
                HoverTooltip(at, {width, rowHeight}, tip);
                ImGui::SetCursorScreenPos(at);
                PlayerButton(other, width, rowHeight);
                ImGui::SetCursorScreenPos({at.x, at.y + rowHeight});
            }
            ImGui::Dummy({width, 0});
        }

    } // namespace

    void PlayerInspector(const Snapshot& s, int id, ImVec2 size) {
        static int shown = 0;
        if (BeginScrollCard("inspector", size)) {
            // A new player starts at the top of the card.
            if (shown != id) {
                shown = id;
                ImGui::SetScrollY(0);
            }
            const float inner = ImGui::GetContentRegionAvail().x, line = ImGui::GetTextLineHeight(), font = ImGui::GetFontSize(), room = std::round(font * 0.42f);
            const auto chosen = s.players.find(id);
            if (chosen == s.players.end()) {
                CardTitle("No player chosen");
                TextAt(ImGui::GetCursorScreenPos(), inner, "Choose a player anywhere in the match.", Palette::TextMuted, false, 0.88f);
                ImGui::Dummy({inner, line});
                EndScrollCard();
                return;
            }
            const Player& p = chosen->second;
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {ImGui::GetStyle().ItemSpacing.x, 3});
            const auto identityAt = ImGui::GetCursorScreenPos();
            const float report = ReportButton(p, identityAt.x + inner, identityAt.y, ImGui::GetFrameHeight());
            ImGui::SetCursorScreenPos(identityAt);
            Identity(s, p, report ? report + font * 0.6f : 0);
            // One line is kept for who they are to you, so the stats below
            // stay where they are whether or not you have met them.
            if (const auto* person = p.local ? nullptr : KnownPlayer(p)) {
                const auto flagged = FlaggedBefore(*person);
                TextAt(ImGui::GetCursorScreenPos(), inner, flagged.empty() ? KnownPlayerText(*person) : flagged + ". " + KnownPlayerText(*person), flagged.empty() ? Palette::TextMuted : Palette::Warning, false, 0.85f);
            }
            ImGui::Dummy({inner, line});
            ImGui::Dummy({inner, room * 0.45f});
            const auto [hits, shots] = HitCounts(p);
            // Headshot rate needs enough hits that a lucky few cannot top it.
            const bool headshotsCount = !p.ProjectileWeapon() && p.aim.hits >= 10;
            // Makoa's cannon has no headshots, so his hook's aim stands in.
            const bool hooks = p.champion == "Makoa";
            const char* const aimLabel = hooks ? "Hook hit rate" : "Headshot rate";
            const std::string aimRate = hooks ? (p.hookThrows ? Rate(p.hookHits, p.hookThrows) : "--") : headshotsCount ? Rate(p.aim.headshots, p.aim.hits) : "--";
            Stats({{"Kills", std::to_string(p.scores.kills)}, {"Deaths", std::to_string(p.scores.deaths)}, {"Assists", std::to_string(p.scores.assists)}, {"Damage", Compact(p.scores.damage)}, {"Healing", Compact(p.scores.healing)}, {"Shielding", Compact(p.scores.shielding)}, {"Hit rate", Rate(hits, shots)}, {aimLabel, aimRate}, {"Overall", Number(OverallScore(s, p)), {}, Palette::AccentBright}}, 4, inner);
            ImGui::Dummy({inner, room * 0.45f});
            // Single-line compact Cheat check strip; clicking opens Stats -> Cheat check.
            {
                const bool canJump = page != AllStats || statsFilter != 5;
                const float boxHeight = ImGui::GetFrameHeight() + 4.0f;
                const auto boxAt = ImGui::GetCursorScreenPos();
                auto* draw = ImGui::GetWindowDrawList();
                const float alpha = ImGui::GetStyle().Alpha;
                const float stripEnd = boxAt.x + inner;
                const bool clicked = ImGui::InvisibleButton("##inspectorCheat", {stripEnd - boxAt.x, boxHeight});
                const bool hovered = ImGui::IsItemHovered();
                if (hovered && canJump) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    draw->AddRect(boxAt, {boxAt.x + inner, boxAt.y + boxHeight}, UiColor::ScaleAlpha(Palette::Rim, alpha), Metrics::ControlRounding);
                }
                if (clicked && canJump) OpenCheatCheck(p.id);
                DetectionHelp(p.combat);

                draw->AddCircleFilled({boxAt.x + 12, boxAt.y + boxHeight * 0.5f}, 3.5f, UiColor::ScaleAlpha(CheckDot(p.combat.detection), alpha));
                const float labelY = boxAt.y + (boxHeight - line * 0.88f) * 0.5f;
                const float pillY = boxAt.y + (boxHeight - PillHeight(0.80f)) * 0.5f;
                const float pillsWidth = DetectionPills(p, "Not enough data", stripEnd - 8, pillY, 0.80f);
                TextAt({boxAt.x + 22, labelY}, (std::max)(0.0f, stripEnd - boxAt.x - pillsWidth - 34), "Cheat check", Palette::Text, true, 0.88f);
            }
            ImGui::Dummy({inner, room * 0.45f});
            UiWidgets::SubHeader("Abilities");
            NowActivity(s, p, inner);
            ImGui::Dummy({inner, room * 0.45f});
            NowSources("Damage by source", DamageSourceSlots, p.damageByAbility, std::accumulate(p.damageByAbility.begin(), p.damageByAbility.end(), 0.0), inner);
            ImGui::Dummy({inner, room * 0.45f});
            const auto& healing = p.healingBySource;
            if (std::any_of(healing.likeliest.begin(), healing.likeliest.end(), [](double amount) { return amount > 0; })) {
                NowSources("Healing by source (inferred)", HealingSourceSlots, healing.likeliest, p.healingDone - p.selfHealing, inner, &healing,
                           "Healing on teammates, as the scoreboard counts it. The game doesn't say which ability a heal came from. Each heal is put to what the healer used just before it. Where two abilities fit a heal about as well, their shares show as ranges and the bar fades the part that could be either. Heals that fit none of them are Other.");
                ImGui::Dummy({inner, room * 0.45f});
            }
            NowLives(s, p, inner);
            ImGui::Dummy({inner, room * 0.45f});
            UiWidgets::SubHeader("Against");
            NowFights(s, p, inner);
            if (HealsAllies(s, p)) {
                ImGui::Dummy({inner, room * 0.45f});
                UiWidgets::SubHeader("Who they healed");
                SupportHealing(s, p, inner, (std::max)(ImGui::GetStyle().ItemSpacing.y, ListRow() - LineIcon()));
            }
            if (p.local && !archived && s.practice && s.calibration.valid) {
                ImGui::Dummy({inner, room * 0.45f});
                UiWidgets::SubHeader("Calibration");
                CalibrationBody(s, p, inner);
            }
            ImGui::PopStyleVar();
        }

        EndScrollCard();
    }

    void OverviewPage(const Snapshot& s) {
        const float width = ImGui::GetContentRegionAvail().x, height = PageHeight(), top = ImGui::GetCursorScreenPos().y;
        // The cheat line is always here, so the columns below never move.
        NowCheatLine(s);
        const float rest = HeightLeft(top, height);
        const auto columns = Columns(ImGui::GetCursorScreenPos().x, width, {0.40f, 0.30f, 0.30f});
        NowTableCard(s, {columns[0].width, rest});
        ImGui::SameLine(0, ColumnGap());
        HealingCard(s, LocalPlayer(s), {columns[1].width, rest});
        ImGui::SameLine(0, ColumnGap());
        PlayerInspector(s, selected, {columns[2].width, rest});
    }

} // namespace MatchLedger::Ui::Detail::Legacy
