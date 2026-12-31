#include "Ui/MatchLedgerUiLegacy.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iomanip>
#include <sstream>
#include <string>

#include "src/State/StreamerMode.h"

namespace MatchLedger::Ui::Detail::Legacy {
    namespace {
        constexpr Page Pages[] = {Scoreboard, LegacyRankings, AllStats, Replay,
#ifdef _WIN32
                                  Streaming,
#endif
                                  History,    Options};
        constexpr const char* Names[] = {"Overview",  "Rankings", "Stats", "Replay",
#ifdef _WIN32
                                         "Streaming",
#endif
                                         "History",   "Settings"};
        static_assert(std::size(Names) == std::size(Pages));
        constexpr int MatchCount = 4;
        constexpr int OtherCount = static_cast<int>(std::size(Pages)) - MatchCount;

        int ViewIndex() {
            const auto view = std::find(std::begin(Pages), std::end(Pages), page);
            return view == std::end(Pages) ? 0 : static_cast<int>(view - std::begin(Pages));
        }

        std::string Quote(const std::string& text) {
            std::string result = "\"";
            for (char c : text) {
                if (c == '"') result += '"';
                result += c;
            }
            return result + '"';
        }

        std::string ToCsv(const Snapshot& s) {
            std::ostringstream out;
            const auto playerId = [](const Player& player) { return StreamerMode::Hides(player.name, player.local) ? std::string{} : std::to_string(player.id); };
            out << std::fixed << std::setprecision(2);
            out << "session,map,observation_seconds,game_seconds,late_start,replay\n" << s.session << ',' << Quote(s.map) << ',' << s.seconds << ',' << s.gameSeconds << ',' << s.lateStart << ',' << s.replay << "\n\n";

            const auto rates = [&out](const AimCounts& aim) {
                out << aim.shots << ',' << aim.hits << ',' << aim.headshots << ',';
                if (aim.shots) out << 100.0 * aim.hits / aim.shots;
                out << ',';
                if (aim.hits) out << 100.0 * aim.headshots / aim.hits;
            };

            out << "player_id,name,champion,team,score_damage,score_healing,estimated_total_taken,raw_taken_per_life,kills,deaths,assists,observed_damage_received,observed_healing_received,primary_fires,ability_uses,reloads,apm,observed_seconds,distance_units,distance_m,horizontal_distance_units,horizontal_distance_m,dropped_events,unresolved_events,aimed_shots,hit_shots,headshot_shots,hit_rate,headshot_rate,primary_hits,hook_throws,hook_hits,detection,findings\n";
            for (const auto& [id, p] : s.players) {
                out << playerId(p) << ',' << Quote(PlayerName(s, p)) << ',' << Quote(p.champion) << ',' << p.team << ',' << p.scores.damage << ',' << p.scores.healing << ',' << p.scores.EstimatedDamageTaken() << ',' << p.scores.damageTakenPerLife << ',' << p.scores.kills << ',' << p.scores.deaths << ',' << p.scores.assists << ',' << p.damageReceived << ',' << p.healingReceived << ','
                    << p.primaryShots << ',' << p.abilities << ',' << p.reloads << ',' << p.ActionsPerMinute() << ',' << p.observedSeconds << ',' << p.distance << ',' << p.DistanceMetres() << ',' << p.horizontalDistance << ',' << p.HorizontalMetres() << ',' << p.dropped << ',' << p.unresolved << ',';
                rates(p.aim);
                out << ',' << p.primaryHits << ',' << p.hookThrows << ',' << p.hookHits;

                std::string findings;
                for (const auto& finding : p.combat.findings) {
                    findings += (findings.empty() ? "" : "; ") + std::string(CheatLabel(finding.kind));
                }
                out << ',' << static_cast<int>(p.combat.detection) << ',' << Quote(findings) << '\n';
            }

            out << "\nsource_id,source_name,target_id,target_name,observed_damage,observed_healing,kills,assists,average_damage_per_kill,aimed_shots,hit_shots,headshot_shots,hit_rate,headshot_rate\n";
            for (const auto& [key, p] : s.pairs) {
                const auto source = s.players.find(key.first);
                const auto target = s.players.find(key.second);
                if (source == s.players.end() || target == s.players.end()) continue;
                out << playerId(source->second) << ',' << Quote(PlayerName(s, source->second)) << ',' << playerId(target->second) << ',' << Quote(PlayerName(s, target->second)) << ',' << p.damage << ',' << p.healing << ',' << p.kills << ',' << p.assists << ',';
                if (const auto average = p.AverageDamagePerKill()) out << *average;
                out << ',';
                rates(p.aim);
                out << '\n';
            }
            return out.str();
        }

        std::string MatchSummaryText(const Snapshot& s) {
            std::string text = "```\n";
            ImU32 unused = 0;
            text += ResultSummary(s, &unused);
            if (const auto score = Score(s); !score.empty()) text += " " + score;
            text += " on " + MapName(s) + ", " + Duration(s.seconds) + "\n";
            const auto [first, second] = Sides(s);
            const auto team = [&](int number, const char* title) {
                text += std::string("\n") + title + "\n";
                for (const auto& [id, p] : s.players) {
                    if (p.team != number) continue;
                    char row[160];
                    const auto [hits, shots] = HitCounts(p);
                    std::snprintf(row, sizeof(row), "%-18.18s %-12.12s %-12s %8s dmg %8s heal %8s shield %6s hit\n", PlayerName(s, p).c_str(), p.champion.c_str(), Kda(p).c_str(), Compact(p.scores.damage).c_str(), Compact(p.scores.healing).c_str(), Compact(p.scores.shielding).c_str(), Rate(hits, shots).c_str());
                    text += row;
                }
            };

            team(first, SideName(s, true));
            team(second, SideName(s, false));
            return text + "```";
        }

        // The line under the headline: which match the pages show and when it was played, or what History holds.
        std::string HeaderDetail(const Snapshot* s, bool recording) {
            if (page == Options || page == Streaming) return {};
            if (page == History) return archive->loaded ? Counted(archive->matches.size(), "saved match", "saved matches") : std::string{};
            if (!s) return recording ? "Recording starts when a match begins" : "Starts when a match begins";
            std::string detail = archived ? (archivedPath.empty() ? "Live stream" : "Saved match") : s->active ? "Live" : "Last match";
            if (!s->streams && !archived) detail = "Stats only  /  " + detail;
            if (!s->active && s->finishedAt > 0) detail += "  /  " + Date(s->finishedAt);
            detail += "  /  " + Duration(s->seconds);
            return detail;
        }

    } // namespace

    int SearchPage() {
        // Search restores this index after the menu has finished reading the page.
        static int view = 0;
        view = ViewIndex();
        UiWidgets::SearchViews(Names, static_cast<int>(std::size(Names)), &view);
        return Pages[view];
    }

    void Header(const Snapshot* s, bool recording) {
        static std::string copiedLabel;
        static double copiedUntil = 0;
        int view = ViewIndex();
        const float width = ImGui::GetContentRegionAvail().x, font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight(), frame = ImGui::GetFrameHeight(), gap = ImGui::GetStyle().ItemSpacing.x;
        const auto at = ImGui::GetCursorScreenPos();

        float widest = 0;
        for (const char* label : Names)
            widest = (std::max)(widest, TextWidth(label, true));
        // One segment width for both groups, so they read as one control.
        const float segment = (std::min)(widest + font * 1.6f, (width - gap) / static_cast<float>(std::size(Pages)));
        const float matchWidth = segment * MatchCount;
        const float otherWidth = segment * OtherCount;
        const auto buttonWidth = [font](const char* label) { return TextWidth(label, true) + font * 1.6f; };
        const bool isArchived = archived != nullptr;
        const bool hasLive = liveMatch && !liveMatch->players.empty();
        const char* returnLabel = hasLive ? (liveMatch->active ? "Back to live" : "Back to last match") : "Close match";
        const float returnWidth = isArchived ? buttonWidth(returnLabel) : 0.0f;
        const float copySummary = buttonWidth("Copy summary"), copyCsv = buttonWidth("Copy CSV");
        const float actions = (isArchived ? returnWidth + gap : 0.0f) + copySummary + copyCsv + gap;
        const float identity = std::round(font * 3.4f), titleY = at.y + std::round(font * 0.25f);
        const float titleWidth = (std::max)(font * 8, width - actions - font * 2);
        // The pages come first, so the buttons below follow the page chosen
        // this frame rather than the one before it.
        ImGui::SetCursorScreenPos({at.x, at.y + identity});

        int matchChoice = view < MatchCount ? view : -1;
        if (UiWidgets::Segmented("legacyPage", Names, MatchCount, &matchChoice, matchWidth, frame)) view = matchChoice;
        ImGui::SetCursorScreenPos({at.x + width - otherWidth, at.y + identity});
        int otherChoice = view >= MatchCount ? view - MatchCount : -1;
        if (UiWidgets::Segmented("legacyOtherPage", Names + MatchCount, OtherCount, &otherChoice, otherWidth, frame)) view = MatchCount + otherChoice;
        page = Pages[view];
        // The headline names what the pages show: the match by its map with its result beside it, or the page
        // that is not about one match.
        const bool aboutMatch = view < MatchCount;
        const std::string titleText = !aboutMatch ? Names[view] : s && !s->players.empty() ? MapName(*s) : "Match Ledger";
        const float ledgerWidth = (std::min)(titleWidth, TextWidth(titleText, true, 1.3f) + 2);
        TextAt({at.x, titleY}, ledgerWidth, titleText, Palette::Text, true, 1.3f);
        const float pillY = titleY + (line * 1.3f - PillHeight(0.80f)) * 0.5f;
        const float pillX = at.x + ledgerWidth + font * 0.65f;
        const float pulse = OverlayMenuTheme::ReduceMotion() ? 1.0f : 0.55f + 0.45f * std::sin(static_cast<float>(ImGui::GetTime()) * 3.4f);
        const bool hasMatch = s && !s->players.empty();
        if (aboutMatch && hasMatch && s->active) {
            std::string live = "Live";
            if (const auto score = Score(*s); !score.empty()) live += "  " + score;
            if (pillX + PillWidth(live, true, 0.80f, true) <= at.x + titleWidth) DrawPill({pillX, pillY}, live, Palette::Success, Palette::Success, 0.16f, true, 0.80f, Palette::Success, pulse);
        } else if (aboutMatch && hasMatch) {
            const auto result = MatchResult(*s);
            std::string label = ResultLabel(result);
            if (const auto score = Score(*s); result != Result::Unknown && !score.empty()) label += "  " + score;
            const ImU32 color = result == Result::Unknown ? Palette::TextMuted : ResultColor(result);
            if (pillX + PillWidth(label, true, 0.80f) <= at.x + titleWidth) DrawPill({pillX, pillY}, label, color, result == Result::Unknown ? Palette::Raised : color, result == Result::Unknown ? 0.4f : 0.16f, true, 0.80f);
        } else if (aboutMatch && recording) {
            if (pillX + PillWidth("Recording", true, 0.80f, true) <= at.x + titleWidth) DrawPill({pillX, pillY}, "Recording", Palette::Success, Palette::Success, 0.14f, true, 0.80f, Palette::Success, pulse);
        }
        TextAt({at.x, titleY + line * 1.5f}, titleWidth, HeaderDetail(s, recording), Palette::TextMuted, false, 0.85f);
        const float buttonY = at.y + (identity - frame) * 0.5f;
        float buttonX = at.x + (std::max)(0.0f, width - actions);
        if (isArchived) {
            ImGui::SetCursorScreenPos({buttonX, buttonY});
            if (UiWidgets::Button(returnLabel, {returnWidth, frame}, UiWidgets::ButtonKind::Primary)) {
                ShowLive(liveMatch);
                // Back to a match's own page, or to the saved ones where there is no other match to show.
                if (!hasLive)
                    page = History;
                else if (!aboutMatch)
                    page = Scoreboard;
            }
            if (ImGui::IsItemHovered()) UiWidgets::Tooltip(hasLive ? (liveMatch->active ? "Leave the saved match and return to the live match." : "Leave the saved match and return to the most recent match.") : "Close the saved match.");
            buttonX += returnWidth + gap;
        }

        // The copy buttons grey out on the pages that are not about one match.
        // They keep their room either way.
        const auto copy = [&](const char* label, float shown, const auto& text) {
            constexpr double CopiedSeconds = 1.5;
            const bool justCopied = copiedLabel == label && ImGui::GetTime() < copiedUntil;
            ImGui::SetCursorScreenPos({buttonX, buttonY});
            buttonX += shown + gap;
            ImGui::PushID(label);
            ImGui::BeginDisabled(!s || !aboutMatch);
            const bool pressed = UiWidgets::Button(justCopied ? "Copied" : label, {shown, frame});
            ImGui::EndDisabled();
            ImGui::PopID();
            if (!pressed) return;
            copiedLabel = label;
            copiedUntil = ImGui::GetTime() + CopiedSeconds;
            ImGui::SetClipboardText(text().c_str());
        };

        copy("Copy summary", copySummary, [s] { return s ? MatchSummaryText(*s) : std::string{}; });
        copy("Copy CSV", copyCsv, [s] { return s ? ToCsv(*s) : std::string{}; });
        ImGui::SetCursorScreenPos({at.x, at.y + identity + frame + std::round(font * 0.4f)});
        Hairline(ImGui::GetCursorScreenPos(), width);
        ImGui::Dummy({width, 2});
    }

} // namespace MatchLedger::Ui::Detail::Legacy
