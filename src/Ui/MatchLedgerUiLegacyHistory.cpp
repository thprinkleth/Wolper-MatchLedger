#include "Ui/MatchLedgerUiLegacy.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "src/State/StreamerMode.h"

namespace MatchLedger::Ui::Detail::Legacy {
    namespace {
        constexpr std::size_t TrendMatches = 25;

        void EmptyLine(float width, const char* text) {
            TextAt(ImGui::GetCursorScreenPos(), width, text, Palette::TextMuted, false, 0.88f);
            ImGui::Dummy({width, ImGui::GetTextLineHeight()});
        }

        std::vector<const Archive::MetPlayer*> repeated;
        std::vector<Archive::WinRecord> maps;

        // Only a new archive changes either list, even when the player switches between Map and After.
        void RefreshLists() {
            static std::weak_ptr<const Archive::Summary> from;

            if (from.lock() == archive) return;
            from = archive;
            repeated.clear();
            for (const auto& [id, person] : archive->met)
                if (person.games > 1) repeated.push_back(&person);
            std::stable_sort(repeated.begin(), repeated.end(), [](const Archive::MetPlayer* a, const Archive::MetPlayer* b) { return a->games > b->games; });

            // A reworked map has its own internal name but reads as the same place.
            maps.clear();
            for (const auto& record : archive->maps) {
                const std::string name = DisplayMapName(record.name);
                const auto same = std::find_if(maps.begin(), maps.end(), [&name](const Archive::WinRecord& entry) { return entry.name == name; });
                if (same == maps.end()) {
                    maps.push_back({name, record.wins, record.losses});
                } else {
                    same->wins += record.wins;
                    same->losses += record.losses;
                }
            }
            std::stable_sort(maps.begin(), maps.end(), [](const Archive::WinRecord& a, const Archive::WinRecord& b) { return a.wins + a.losses > b.wins + b.losses; });
        }

        void RecordCard() {
            const auto& summary = *archive;
            const int played = summary.wins + summary.losses;
            const float font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight(), height = std::round(font * 4.6f);
            // The card keeps its height whether or not there is a record yet, so
            // the lists below never move.
            if (UiWidgets::BeginCard("record", {0, height + Metrics::CardPadding * 2}, 0, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
                const float inner = ImGui::GetContentRegionAvail().x;
                if (!played) {
                    EmptyLine(inner, "Your record and your damage per minute show once a match has a result.");
                    UiWidgets::EndCard();
                    return;
                }
                const auto at = ImGui::GetCursorScreenPos();
                auto* draw = ImGui::GetWindowDrawList();
                const float alpha = ImGui::GetStyle().Alpha;
                const std::string record = std::to_string(summary.wins) + " : " + std::to_string(summary.losses);
                const float leftWidth = (std::max)(TextWidth(record, true, 2) + 4, font * 11.5f);
                TextAt({at.x, at.y}, leftWidth, record, Palette::Text, true, 2);
                const float winRatio = static_cast<float>(summary.wins) / static_cast<float>(played);
                const float barY = at.y + font * 2.55f, winBarW = (std::min)(leftWidth - font * 1.2f, font * 9.5f);
                draw->AddRectFilled({at.x, barY}, {at.x + winBarW, barY + 4}, UiColor::ScaleAlpha(EnemyColor, alpha * 0.75f), 2);
                if (winRatio > 0) draw->AddRectFilled({at.x, barY}, {at.x + winBarW * winRatio, barY + 4}, UiColor::ScaleAlpha(AllyColor, alpha), 2);
                TextAt({at.x, at.y + font * 3.1f}, leftWidth, Percent(100.0 * winRatio) + " of " + Counted(static_cast<std::uint64_t>(played), "match", "matches") + " won", Palette::TextMuted, false, 0.88f);

                const auto trend = std::span(summary.trend).last((std::min)(summary.trend.size(), TrendMatches));
                const float chartX = at.x + leftWidth + font * 1.5f, chartWidth = at.x + inner - chartX;
                TextAt({chartX, at.y}, chartWidth * 0.7f, "Your damage per minute, last " + std::to_string(trend.size()) + " matches", Palette::TextMuted, false, 0.85f);
                float legendX = chartX + chartWidth;
                for (const auto& [name, color] : {std::pair{"Loss", EnemyColor}, std::pair{"Win", AllyColor}}) {
                    const float nameWidth = TextWidth(name, false, 0.85f) + 2;
                    legendX -= nameWidth;
                    TextAt({legendX, at.y}, nameWidth, name, Palette::TextMuted, false, 0.85f);
                    legendX -= 11;
                    draw->AddCircleFilled({legendX + 3, at.y + line * 0.5f}, 3.5f, UiColor::ScaleAlpha(color, alpha));
                    legendX -= 10;
                }
                double top = 1, sumDpm = 0;
                for (const auto& bar : trend) {
                    top = (std::max)(top, bar.damagePerMinute);
                    sumDpm += bar.damagePerMinute;
                }
                const double avgDpm = trend.empty() ? 0 : sumDpm / static_cast<double>(trend.size());
                const float chartTop = at.y + line + 5, chartHeight = height - line - 5;
                const float padX = 8.0f, padY = 6.0f;
                draw->AddRectFilled({chartX, chartTop}, {chartX + chartWidth, chartTop + chartHeight}, UiColor::ScaleAlpha(Palette::WindowBg, alpha), Metrics::ControlRounding);
                draw->AddLine({chartX + padX, chartTop + chartHeight * 0.5f}, {chartX + chartWidth - padX, chartTop + chartHeight * 0.5f}, UiColor::ScaleAlpha(Palette::Divider, alpha * 0.6f));
                const float innerW = (std::max)(1.0f, chartWidth - padX * 2), innerH = (std::max)(4.0f, chartHeight - padY * 2);
                const float gap = 4, barWidth = (innerW - gap * static_cast<float>(TrendMatches - 1)) / static_cast<float>(TrendMatches);
                const auto& io = ImGui::GetIO();
                const bool cardHovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
                for (std::size_t i = 0; i < trend.size(); ++i) {
                    const auto& bar = trend[i];
                    const float x = chartX + padX + static_cast<float>(i) * (barWidth + gap);
                    const bool hovered = cardHovered && io.MousePos.x >= x - 1 && io.MousePos.x <= x + barWidth + 1 && io.MousePos.y >= chartTop && io.MousePos.y <= chartTop + chartHeight;
                    if (hovered) draw->AddRectFilled({x - 1, chartTop + 2}, {x + barWidth + 1, chartTop + chartHeight - 2}, UiColor::ScaleAlpha(Palette::Fill, alpha), 3);
                    const float barHeight = (std::max)(3.0f, innerH * static_cast<float>(bar.damagePerMinute / top));
                    draw->AddRectFilled({x, chartTop + chartHeight - padY - barHeight}, {x + barWidth, chartTop + chartHeight - padY}, UiColor::ScaleAlpha(summary.matches[bar.match].result == Result::Win ? AllyColor : EnemyColor, alpha * (hovered ? 1.0f : 0.85f)), 2);
                    HoverTooltip({x - 1, chartTop}, {barWidth + 2, chartHeight}, Number(bar.damagePerMinute) + " per minute, " + (summary.matches[bar.match].result == Result::Win ? "win" : "loss"));
                }
                if (avgDpm > 0) {
                    const float avgY = chartTop + chartHeight - padY - innerH * static_cast<float>(avgDpm / top);
                    draw->AddLine({chartX + padX, avgY}, {chartX + chartWidth - padX, avgY}, UiColor::ScaleAlpha(Palette::TextFaint, alpha * 0.75f));
                    const std::string avgLabel = "Avg " + Number(avgDpm);
                    RightText(chartX + chartWidth - padX, (std::max)(chartTop + 2, avgY - line * 0.78f - 1), avgLabel, Palette::TextMuted, false, 0.76f);
                }
                ImGui::Dummy({inner, height});
            }
            UiWidgets::EndCard();
        }

        void ChampionsCard(ImVec2 size) {
            if (BeginScrollCard("champions", size)) {
                const float inner = ImGui::GetContentRegionAvail().x, font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight();
                const auto& sources = DamageSourceSlots;
                auto* draw = ImGui::GetWindowDrawList();
                const float alpha = ImGui::GetStyle().Alpha;
                const bool abilities = inner >= font * 30;
                const auto title = ImGui::GetCursorScreenPos();
                CardTitle("Your champions");
                if (archive->champions.empty()) {
                    EmptyLine(inner, "Your champions show up here once a match has a result.");
                    EndScrollCard();
                    return;
                }
                if (abilities) {
                    float legendX = title.x + inner;
                    for (auto source = std::rbegin(sources); source != std::rend(sources); ++source) {
                        const float labelWidth = TextWidth(source->name, false, 0.82f) + 2;
                        legendX -= labelWidth;
                        TextAt({legendX, title.y}, labelWidth, source->name, Palette::TextFaint, false, 0.82f);
                        legendX -= 11;
                        draw->AddRectFilled({legendX, title.y + line * 0.5f - 3.5f}, {legendX + 7, title.y + line * 0.5f + 3.5f}, UiColor::ScaleAlpha(source->color, alpha), 2);
                        legendX -= font * 0.6f;
                    }
                }
                const float number = font * 2.7f, perWidth = font * 4.2f, abilityWidth = abilities ? (std::max)(font * 7, inner * 0.24f) : 0, abilityGap = abilities ? font * 0.8f : 0;
                const float rateWidth = (std::max)(font * 4.6f, inner * 0.16f), nameWidth = inner - number * 2 - perWidth - rateWidth - abilityWidth - abilityGap - font * 1.2f;
                const float gamesRight = nameWidth + number, rateLeft = gamesRight + font * 0.6f, kdaRight = rateLeft + rateWidth + font * 0.6f + number, perRight = kdaRight + perWidth, abilityLeft = perRight + abilityGap;
                const auto header = ImGui::GetCursorScreenPos();
                TextAt(header, nameWidth, "Champion", Palette::TextFaint, true, 0.85f);
                RightText(header.x + gamesRight, header.y, "Games", Palette::TextFaint, true, 0.85f);
                TextAt({header.x + rateLeft, header.y}, rateWidth, "Win rate", Palette::TextFaint, true, 0.85f);
                RightText(header.x + kdaRight, header.y, "KDA", Palette::TextFaint, true, 0.85f);
                RightText(header.x + perRight, header.y, "Per minute", Palette::TextFaint, true, 0.85f);
                if (abilities) TextAt({header.x + abilityLeft, header.y}, abilityWidth, "Damage by ability", Palette::TextFaint, true, 0.85f);
                ImGui::Dummy({inner, line});
                const float rowHeight = std::round(font * 1.9f);
                for (std::size_t row = 0; row < archive->champions.size(); ++row) {
                    const auto& record = archive->champions[row];
                    const auto at = ImGui::GetCursorScreenPos();
                    Hairline(at, inner);
                    const float textY = at.y + (rowHeight - line) * 0.5f;
                    ChampionCell(record.champion, record.champion, at, nameWidth, rowHeight);
                    RightText(at.x + gamesRight, textY, std::to_string(record.games), Palette::Text);
                    const int played = record.wins + record.losses;
                    const std::string rate = played ? Percent(100.0 * record.wins / played) : "--";
                    const float rateText = font * 2.6f;
                    Bar({at.x + rateLeft, at.y + (rowHeight - 6) * 0.5f}, rateWidth - rateText, record.wins, played, Palette::Success, 6);
                    RightText(at.x + rateLeft + rateWidth, textY, rate, Palette::TextMuted, false, 0.88f);
                    char kda[32];
                    std::snprintf(kda, sizeof(kda), "%.2f", static_cast<double>(record.kills + record.assists) / static_cast<double>((std::max)(std::int64_t{1}, record.deaths)));
                    RightText(at.x + kdaRight, textY, kda, Palette::Text);
                    RightText(at.x + perRight, textY, record.seconds > 0 ? Number(record.damage * 60.0 / record.seconds) : "--", Palette::Text);
                    double total = 0, named = 0;
                    for (const double damage : record.damageByAbility)
                        total += damage;
                    if (abilities && total > 0) {
                        const float barHeight = 10, gap = 2, barY = at.y + (rowHeight - barHeight) * 0.5f, usable = abilityWidth - gap * static_cast<float>(std::size(sources));
                        float x = at.x + abilityLeft;
                        for (const auto& source : sources) {
                            const double damage = record.damageByAbility[source.slot];
                            named += damage;
                            if (damage <= 0) continue;
                            const float part = usable * static_cast<float>(damage / total);
                            draw->AddRectFilled({x, barY}, {x + part, barY + barHeight}, UiColor::ScaleAlpha(source.color, alpha), 2);
                            HoverTooltip({x, barY}, {part, barHeight}, std::string(source.name) + ": " + Percent(100.0 * damage / total));
                            x += part + gap;
                        }
                        if (total > named) draw->AddRectFilled({x, barY}, {x + usable * static_cast<float>((total - named) / total), barY + barHeight}, UiColor::ScaleAlpha(Palette::TextFaint, alpha), 2);
                    } else if (abilities) {
                        TextAt({at.x + abilityLeft, textY}, abilityWidth, "--", Palette::TextFaint);
                    }
                    ImGui::SetCursorScreenPos({at.x, at.y + rowHeight});
                }
                ImGui::Dummy({inner, 0});
            }
            EndScrollCard();
        }

        void MetPlayersCard(ImVec2 size) {
            if (BeginScrollCard("metPlayers", size)) {
                const float inner = ImGui::GetContentRegionAvail().x, font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight();
                const auto& summary = *archive;
                const std::string note = std::to_string(summary.metRepeatedly) + " of " + std::to_string(summary.met.size()) + " met more than once";
                CardTitle("Players you keep meeting", repeated.empty() ? nullptr : note.c_str());
                if (repeated.empty()) {
                    EmptyLine(inner, "Players you meet in more than one match show up here.");
                    EndScrollCard();
                    return;
                }
                const float number = font * 2.8f, column = font * 3.4f, duelColumn = font * 5.2f, nameWidth = inner - number - column * 2 - duelColumn;
                const float withRight = nameWidth + number + column, againstRight = withRight + column;
                const auto header = ImGui::GetCursorScreenPos();
                TextAt(header, nameWidth, "Player", Palette::TextFaint, true, 0.85f);
                RightText(header.x + nameWidth + number, header.y, "Games", Palette::TextFaint, true, 0.85f);
                RightText(header.x + withRight, header.y, "With", Palette::TextFaint, true, 0.85f);
                RightText(header.x + againstRight, header.y, "Against", Palette::TextFaint, true, 0.85f);
                RightText(header.x + inner, header.y, "Kills : deaths", Palette::TextFaint, true, 0.85f);
                ImGui::Dummy({inner, line});
                const float rowHeight = std::round(font * 1.9f);
                constexpr std::size_t MetRows = 40;
                for (std::size_t i = 0; i < (std::min)(repeated.size(), MetRows); ++i) {
                    const auto& person = *repeated[i];
                    const auto at = ImGui::GetCursorScreenPos();
                    Hairline(at, inner);
                    const float textY = at.y + (rowHeight - line) * 0.5f;
                    ChampionCell(person.champion, StreamerMode::PlayerName(person.name), at, nameWidth - 8, rowHeight);
                    RightText(at.x + nameWidth + number, textY, std::to_string(person.games), Palette::Text);
                    const auto pair = [](auto a, auto b) { return std::to_string(a) + " : " + std::to_string(b); };
                    RightText(at.x + withRight, textY, pair(person.winsWith, person.lossesWith), Palette::TextMuted);
                    RightText(at.x + againstRight, textY, pair(person.winsAgainst, person.lossesAgainst), Palette::TextMuted);
                    RightText(at.x + inner, textY, pair(person.killsOn, person.deathsTo), Palette::TextMuted);
                    ImGui::SetCursorScreenPos({at.x, at.y + rowHeight});
                }
                ImGui::Dummy({inner, 0});
            }
            EndScrollCard();
        }

        void WinsCard(ImVec2 size) {
            if (BeginScrollCard("wins", size)) {
                const float inner = ImGui::GetContentRegionAvail().x, font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight();
                static int winsTab = 0;
                const char* tabs[] = {"Map", "After"};
                UiWidgets::Segmented("winsTab", tabs, 2, &winsTab, TitleWithControl("Where you win", font * 9));
                ImGui::Spacing();
                const auto& rows = winsTab == 0 ? maps : archive->afterResults;
                const float rowHeight = std::round(font * 1.8f), nameWidth = (std::min)(inner * 0.38f, font * 16), gamesWidth = font * 4.4f, rateWidth = font * 3.5f;
                if (rows.empty()) EmptyLine(inner, "No results yet.");
                for (std::size_t i = 0; i < rows.size(); ++i) {
                    const auto& row = rows[i];
                    const int played = row.wins + row.losses;
                    const auto at = ImGui::GetCursorScreenPos();
                    Hairline(at, inner);
                    const float textY = at.y + (rowHeight - line) * 0.5f;
                    TextAt({at.x, textY}, nameWidth - 8, row.name, Palette::Text, true);
                    TextAt({at.x + nameWidth, textY}, gamesWidth, Counted(static_cast<std::uint64_t>(played), "game", "games"), Palette::TextMuted, false, 0.88f);
                    const float barX = at.x + nameWidth + gamesWidth;
                    Bar({barX, at.y + (rowHeight - 6) * 0.5f}, inner - nameWidth - gamesWidth - rateWidth, row.wins, played, Palette::Success, 6);
                    RightText(at.x + inner, textY, played ? Percent(100.0 * row.wins / played) : "--", Palette::Text);
                    ImGui::SetCursorScreenPos({at.x, at.y + rowHeight});
                }
                ImGui::Dummy({inner, 0});
            }
            EndScrollCard();
        }

    } // namespace

    void HistoryPage() {
        const float top = ImGui::GetCursorScreenPos().y, height = PageHeight(), width = ImGui::GetContentRegionAvail().x, spacing = ImGui::GetStyle().ItemSpacing.y;
        // The record keeps its room whether or not there is one yet, so the
        // lists below never move.
        RefreshLists();
        RecordCard();
        const float rest = HeightLeft(top, height);
        const auto columns = Columns(ImGui::GetCursorScreenPos().x, width, {0.52f, 0.48f});
        SavedMatchesCard({columns[0].width, rest});
        ImGui::SameLine(0, ColumnGap());
        ImGui::BeginGroup();
        const float upper = std::floor((rest - spacing) * 0.5f), lower = rest - upper - spacing;
        ChampionsCard({columns[1].width, upper});
        const auto halves = Columns(columns[1].x, columns[1].width, {0.58f, 0.42f});
        MetPlayersCard({halves[0].width, lower});
        ImGui::SameLine(0, ColumnGap());
        WinsCard({halves[1].width, lower});
        ImGui::EndGroup();
    }

} // namespace MatchLedger::Ui::Detail::Legacy
