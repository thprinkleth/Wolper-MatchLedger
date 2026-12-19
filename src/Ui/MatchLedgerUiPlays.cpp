#include "Ui/MatchLedgerUiCommon.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "Model/MatchLedgerPlayOfTheGame.h"

namespace MatchLedger::Ui::Detail {

    namespace {
        using PlayOfTheGame::Play;

        // Beyond each round's best, so the page shows plays rather than every kill.
        constexpr std::size_t BestPlayCount = 4;

        std::string PlayName(const Play& play) {
            if (play.chain >= 5) return "Penta kill";
            if (play.chain == 4) return "Quad kill";
            if (play.chain == 3) return "Triple kill";
            if (play.chain == 2) return "Double kill";
            if (play.clutches) return "Clutch";
            if (play.ultimateKills) return "Ultimate kill";
            if (play.shutdowns) return "Shutdown";
            return play.kills == 1 ? "One kill" : std::to_string(play.kills) + " kills";
        }

        // More than one kill, or a kill that turned something.
        bool Notable(const Play& play) {
            return play.kills >= 2 || play.ultimateKills > 0 || play.shutdowns > 0 || play.clutches > 0;
        }

        bool SamePlay(const Play& a, const Play& b) {
            return a.player == b.player && a.start == b.start;
        }

        struct ListedPlay {
            const Play* play = nullptr;
            int round = 0; // The round it was the best of, or 0.
        };

        struct ListedPlays {
            const Play* ofMatch = nullptr;
            std::vector<ListedPlay> plays;
        };

        // The play of the game once the match is over, each finished round's best, then the few best of the rest.
        ListedPlays Listed(const Snapshot& s, const PlayOfTheGame::Plays& plays) {
            ListedPlays listed;
            if (!s.active && !plays.match.empty()) listed.ofMatch = &plays.match.front();
            const auto alreadyListed = [&listed](const Play& play) {
                if (listed.ofMatch && SamePlay(*listed.ofMatch, play)) return true;
                return std::any_of(listed.plays.begin(), listed.plays.end(), [&play](const ListedPlay& entry) { return SamePlay(*entry.play, play); });
            };
            if (plays.spans.size() >= 2) {
                for (std::size_t round = 0; round < plays.spans.size() && round < plays.rounds.size(); ++round) {
                    if (s.active && plays.spans[round].going) continue;
                    const Play* play = plays.RoundPlay(plays.rounds[round]);
                    if (play && !alreadyListed(*play)) listed.plays.push_back({play, static_cast<int>(round) + 1});
                }
            }
            std::size_t best = 0;
            for (const Play& play : plays.match) {
                if (best == BestPlayCount) break;
                if (!Notable(play) || alreadyListed(play)) continue;
                if (s.active && std::any_of(plays.spans.begin(), plays.spans.end(), [&play](const PlayOfTheGame::Span& span) { return span.going && play.start >= span.start; })) continue;
                listed.plays.push_back({&play, 0});
                ++best;
            }
            return listed;
        }

        std::vector<const Player*> Victims(const Snapshot& s, const Play& play) {
            std::vector<const Player*> victims;
            for (const auto& kill : s.killLog) {
                if (kill.killer != play.player || kill.at < play.start - 0.5 || kill.at > play.end + 0.5) continue;
                if (const Player* victim = PlayerById(s, kill.victim)) victims.push_back(victim);
            }
            return victims;
        }

        std::vector<const KillEvent*> LocalDeaths(const Snapshot& s) {
            std::vector<const KillEvent*> deaths;
            const Player* local = LocalPlayer(s);
            if (!local) return deaths;
            for (const auto& kill : s.killLog)
                if (kill.victim == local->id) deaths.push_back(&kill);
            return deaths;
        }

        // Plays shows again once what starts here has run to its end.
        void WatchListed(const Snapshot& s, const Play& play, const std::string& title, bool ofMatch) {
            WatchPlay(s, play, title, ofMatch);
            watchReturnFrom = fightClock;
            watchReturnTo = play.end;
            watchReturnPage = Plays;
        }

        // The victims' portraits from `at`, as many as fit in `width`, the rest counted after them.
        void VictimRow(const Snapshot& s, const std::vector<const Player*>& victims, ImVec2 at, float size, float width) {
            const float gap = Px(5);
            const auto fits = static_cast<std::size_t>((std::max)(0.0f, (width + gap) / (size + gap)));
            const std::size_t shown = victims.size() > fits ? (fits > 0 ? fits - 1 : 0) : victims.size();
            for (std::size_t index = 0; index < shown; ++index) {
                const ImVec2 cell(at.x + static_cast<float>(index) * (size + gap), at.y);
                TeamPortrait(s, *victims[index], cell, size);
                HoverTooltip(cell, {size, size}, PlayerName(*victims[index]));
            }
            if (shown == victims.size()) return;
            const ImVec2 cell(at.x + static_cast<float>(shown) * (size + gap), at.y);
            ImGui::GetWindowDrawList()->AddRectFilled(cell, {cell.x + size, cell.y + size}, UiColor::ScaleAlpha(Palette::Fill, ImGui::GetStyle().Alpha), Px(5));
            CenterText(cell.x, size, cell.y + (size - ImGui::GetTextLineHeight() * 0.89f) * 0.5f, "+" + std::to_string(victims.size() - shown), Palette::TextMuted, true, 0.89f);
        }

        float VictimRowWidth(std::size_t count, float size) {
            return count ? static_cast<float>(count) * (size + Px(5)) - Px(5) : 0.0f;
        }

        // The play of the game across the page: who, what, who they took down, and Watch.
        void MatchPlay(const Snapshot& s, const Play* play, float width) {
            const auto at = ImGui::GetCursorScreenPos();
            const float pad = PanelPadding();
            const float line = ImGui::GetTextLineHeight();
            if (!play) {
                const float height = Px(56);
                PanelBox(at, {width, height});
                PanelLabel({at.x + pad, at.y + (height - line * 0.89f) * 0.5f}, "Play of the game", PotgGold);
                const float labelWidth = TextWidth("Play of the game", true, 0.89f) + Px(16);
                TextAt({at.x + pad + labelWidth, at.y + (height - line * 0.93f) * 0.5f}, width - pad * 2 - labelWidth, s.active ? "Shows once the match is over." : "No plays in this match.", Palette::TextMuted, false, 0.93f);
                ImGui::Dummy({width, height});
                return;
            }

            const float height = Px(124);
            PanelBox(at, {width, height});
            const Player& player = KnownPlayer(s, play->player);
            const float portrait = Px(92);
            TeamPortrait(s, player, {at.x + pad, at.y + (height - portrait) * 0.5f}, portrait);
            const float textX = at.x + pad + portrait + Px(20);

            const float frame = ImGui::GetFrameHeight();
            const float buttonWidth = Px(120);
            const float buttonX = at.x + width - pad - buttonWidth;
            ImGui::SetCursorScreenPos({buttonX, at.y + (height - frame) * 0.5f});
            if (UiWidgets::Button("Watch", {buttonWidth, frame}, UiWidgets::ButtonKind::Primary)) WatchListed(s, *play, "Play of the game", true);

            // Who they took down, between the name and Watch.
            const auto victims = Victims(s, *play);
            const float victim = Px(50);
            const float victimsWidth = (std::min)(VictimRowWidth(victims.size(), victim), Px(400));
            const float victimsX = buttonX - Px(36) - victimsWidth;
            if (!victims.empty()) {
                const float rowY = at.y + (height - victim - Px(6) - line * 0.85f) * 0.5f;
                VictimRow(s, victims, {victimsX, rowY}, victim, victimsWidth);
                std::string figures = Compact(play->damage) + " damage";
                if (play->assists) figures = Counted(static_cast<std::uint64_t>(play->assists), "assist", "assists") + "  /  " + figures;
                TextAt({victimsX, rowY + victim + Px(6)}, victimsWidth, figures, Palette::TextMuted, false, 0.85f);
            }

            const float room = (victims.empty() ? buttonX : victimsX) - Px(24) - textX;
            const float blockHeight = line * 0.89f + Px(4) + line * 1.7f + Px(4) + line;
            const float top = at.y + (height - blockHeight) * 0.5f;
            PanelLabel({textX, top}, "Play of the game", PotgGold);
            TextAt({textX, top + line * 0.89f + Px(4)}, room, PlayName(*play), Palette::Text, true, 1.7f);
            const float byY = top + line * 0.89f + Px(4) + line * 1.7f + Px(4);
            const std::string name = PlayerName(player);
            const float nameWidth = (std::min)(room, TextWidth(name, true) + 2);
            TextAt({textX, byY}, nameWidth, name, TeamColor(s, player), true);
            TextAt({textX + nameWidth + Px(6), byY}, room - nameWidth - Px(6), "at " + Duration(play->start), Palette::TextMuted);
            ImGui::SetCursorScreenPos({at.x, at.y + height});
            ImGui::Dummy({width, 0});
        }

        // A play standing over the timeline.
        struct Marker {
            const Play* play = nullptr;
            bool ofMatch = false;
            std::string title;
            float x = 0; // Where its time is on the line.
            float size = 0;
            int level = 0;    // Raised a row when an earlier marker sits too close.
            float shownX = 0; // Where its portrait stands, stepped aside when the top row is crowded.
        };

        constexpr int MarkerLevels = 2;

        // Each marker takes the lowest row where it clears those already placed, the play of the game first. The top
        // row has nowhere higher to go, so a marker there steps right of its neighbours and its stem leans back.
        void StackMarkers(std::vector<Marker>& markers) {
            std::sort(markers.begin(), markers.end(), [](const Marker& a, const Marker& b) { return a.ofMatch != b.ofMatch ? a.ofMatch : a.x < b.x; });
            for (std::size_t index = 0; index < markers.size(); ++index) {
                Marker& marker = markers[index];
                marker.shownX = marker.x;
                const std::span<const Marker> placed(markers.data(), index);
                const auto apart = [&marker](const Marker& other) { return (other.size + marker.size) * 0.5f + Px(3); };
                for (marker.level = 0; marker.level < MarkerLevels - 1; ++marker.level) {
                    const bool crowded = std::any_of(placed.begin(), placed.end(), [&](const Marker& other) { return other.level == marker.level && std::abs(other.shownX - marker.shownX) < apart(other); });
                    if (!crowded) break;
                }
                for (const Marker& other : placed)
                    if (other.level == marker.level && std::abs(other.shownX - marker.shownX) < apart(other)) marker.shownX = other.shownX + apart(other);
            }
        }

        // The match from start to end with its rounds, every listed play standing over the line at its time and
        // your deaths under it, each one click from watching.
        void Timeline(const Snapshot& s, const PlayOfTheGame::Plays& plays, const ListedPlays& listed, float width) {
            if (s.seconds <= 0) return;
            const auto at = ImGui::GetCursorScreenPos();
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            const float pad = PanelPadding();
            const float line = ImGui::GetTextLineHeight();
            const float marker = Px(30);
            const float potgMarker = Px(36);
            const float killer = Px(22);
            const float levelStep = potgMarker + Px(4);
            const float labelHeight = line * 0.82f;
            const float axisY = std::round(at.y + pad + labelHeight + Px(8) + levelStep * (MarkerLevels - 1) + potgMarker + Px(6));
            const float height = axisY - at.y + Px(8) + killer + pad;
            PanelBox(at, {width, height});

            const float left = at.x + pad + potgMarker * 0.5f;
            const float right = at.x + width - pad - potgMarker * 0.5f;
            const auto xOf = [&](double seconds) { return std::round(left + (right - left) * static_cast<float>(std::clamp(seconds / s.seconds, 0.0, 1.0))); };

            if (plays.spans.size() >= 2) {
                for (std::size_t round = 0; round < plays.spans.size(); ++round) {
                    const float from = xOf(plays.spans[round].start);
                    const float to = xOf(plays.spans[round].end);
                    if (round % 2 == 0) draw->AddRectFilled({from, at.y + pad - Px(4)}, {to, at.y + height - pad + Px(4)}, UiColor::ScaleAlpha(Palette::Fill, alpha * 0.28f), Px(6));
                    TextAt({from + Px(6), at.y + pad}, to - from - Px(8), "Round " + std::to_string(round + 1), Palette::TextFaint, true, 0.82f);
                }
            }
            draw->AddLine({left, axisY}, {right, axisY}, UiColor::ScaleAlpha(Palette::Divider, alpha), Px(2));
            RightText(at.x + width - pad, at.y + pad, Duration(s.seconds), Palette::TextFaint, false, 0.82f);

            std::vector<Marker> markers;
            if (listed.ofMatch) markers.push_back({listed.ofMatch, true, "Play of the game", xOf(listed.ofMatch->start), potgMarker});
            for (const ListedPlay& entry : listed.plays)
                markers.push_back({entry.play, false, entry.round ? "Play of round " + std::to_string(entry.round) : PlayName(*entry.play), xOf(entry.play->start), marker});
            StackMarkers(markers);
            // The stems first, so a raised marker's never crosses a portrait below it.
            const float axisGap = Px(6);
            const auto portraitTop = [&](const Marker& m) { return axisY - axisGap - m.size - levelStep * static_cast<float>(m.level); };
            for (const Marker& m : markers)
                draw->AddLine({m.shownX, portraitTop(m) + m.size}, {m.x, axisY}, UiColor::ScaleAlpha(m.ofMatch ? PotgGold : Palette::TextFaint, alpha), Px(2));
            for (std::size_t index = 0; index < markers.size(); ++index) {
                const Marker& m = markers[index];
                const Player& player = KnownPlayer(s, m.play->player);
                const ImVec2 portraitAt(std::round(m.shownX - m.size * 0.5f), portraitTop(m));
                TeamPortrait(s, player, portraitAt, m.size);
                ImGui::SetCursorScreenPos(portraitAt);
                ImGui::PushID(static_cast<int>(index));
                if (ImGui::InvisibleButton("##marker", {m.size, m.size})) WatchListed(s, *m.play, m.title, m.ofMatch);
                if (ImGui::IsItemHovered()) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    const std::string tooltip = (m.ofMatch ? "Play of the game: " : std::string()) + PlayName(*m.play) + ", " + PlayerName(player) + " at " + Duration(m.play->start);
                    UiWidgets::Tooltip(tooltip.c_str());
                }
                ImGui::PopID();
            }

            const auto deaths = LocalDeaths(s);
            for (std::size_t index = 0; index < deaths.size(); ++index) {
                const KillEvent& kill = *deaths[index];
                const float x = xOf(kill.at);
                draw->AddLine({x, axisY - Px(5)}, {x, axisY + Px(6)}, UiColor::ScaleAlpha(Palette::Danger, alpha), Px(2));
                const Player* by = PlayerById(s, kill.killer);
                const ImVec2 portraitAt(std::round(x - killer * 0.5f), axisY + Px(8));
                if (by)
                    TeamPortrait(s, *by, portraitAt, killer);
                else
                    draw->AddRectFilled(portraitAt, {portraitAt.x + killer, portraitAt.y + killer}, UiColor::ScaleAlpha(Palette::Danger, alpha * 0.35f), Px(4));
                ImGui::SetCursorScreenPos({portraitAt.x, axisY - Px(5)});
                ImGui::PushID(static_cast<int>(index) + 1000);
                if (ImGui::InvisibleButton("##death", {killer, killer + Px(13)})) WatchDeath(s, kill.at, kill.killer);
                if (ImGui::IsItemHovered()) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    const std::string tooltip = "Your death " + std::to_string(index + 1) + (by ? ", by " + PlayerName(*by) : std::string(", by the map")) + " at " + Duration(kill.at) + "\nClick for the killcam.";
                    UiWidgets::Tooltip(tooltip.c_str());
                }
                ImGui::PopID();
            }
            ImGui::SetCursorScreenPos({at.x, at.y + height});
            ImGui::Dummy({width, 0});
        }

        void SectionTitle(const char* title, std::size_t count, float width) {
            const auto at = ImGui::GetCursorScreenPos();
            const float titleWidth = TextWidth(title, true) + 2;
            TextAt(at, titleWidth, title, Palette::Text, true);
            if (count) TextAt({at.x + titleWidth + Px(8), at.y}, width, std::to_string(count), Palette::TextFaint, true);
            ImGui::Dummy({width, ImGui::GetTextLineHeight() + Px(2)});
        }

        // Cards of `height` in as many columns of at least `minimum` as fit, drawn by `draw(index, at, size)`.
        template<typename Draw>
        void CardGrid(const char* id, std::size_t count, float minimum, float height, float width, Draw&& draw) {
            const float gap = Px(10);
            const int columns = (std::max)(1, static_cast<int>((width + gap) / (minimum + gap)));
            const float cell = std::floor((width - gap * static_cast<float>(columns - 1)) / static_cast<float>(columns));
            const auto at = ImGui::GetCursorScreenPos();
            ImGui::PushID(id);
            for (std::size_t index = 0; index < count; ++index) {
                const auto column = static_cast<float>(index % static_cast<std::size_t>(columns));
                const auto row = static_cast<float>(index / static_cast<std::size_t>(columns));
                ImGui::PushID(static_cast<int>(index));
                draw(index, ImVec2(at.x + column * (cell + gap), at.y + row * (height + gap)), ImVec2(cell, height));
                ImGui::PopID();
            }
            ImGui::PopID();
            const auto rows = static_cast<float>((count + static_cast<std::size_t>(columns) - 1) / static_cast<std::size_t>(columns));
            ImGui::SetCursorScreenPos({at.x, at.y + rows * (height + gap) - gap});
            ImGui::Dummy({width, 0});
        }

        // A whole card that lights up under the pointer and shows `action` at its foot. Returns whether it was clicked.
        bool CardButton(ImVec2 at, ImVec2 size, const char* action, float actionY) {
            const ImVec2 end(at.x + size.x, at.y + size.y);
            PanelBox(at, size);
            ImGui::SetCursorScreenPos(at);
            const bool pressed = ImGui::InvisibleButton("##card", size);
            if (!ImGui::IsItemHovered()) return pressed;
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            ImGui::GetWindowDrawList()->AddRectFilled(at, end, UiColor::ScaleAlpha(Palette::BoxHover, ImGui::GetStyle().Alpha), Metrics::CardRounding);
            RightText(end.x - Px(12), actionY, action, Palette::Accent, true, 0.89f);
            return pressed;
        }

        constexpr float PlayCardHeight = 104;

        void PlayCard(const Snapshot& s, const ListedPlay& entry, ImVec2 at, ImVec2 size) {
            const Play& play = *entry.play;
            const Player& player = KnownPlayer(s, play.player);
            const float pad = Px(12);
            const float line = ImGui::GetTextLineHeight();
            const float victim = Px(30);
            const float victimsY = at.y + size.y - pad - victim;
            const float actionY = victimsY + (victim - line * 0.89f) * 0.5f;
            if (CardButton(at, size, "Watch", actionY)) WatchListed(s, play, entry.round ? "Play of round " + std::to_string(entry.round) : PlayName(play), false);

            const float portrait = Px(40);
            TeamPortrait(s, player, {at.x + pad, at.y + pad}, portrait);
            const float textX = at.x + pad + portrait + Px(10);
            const std::string when = Duration(play.start);
            const float whenWidth = TextWidth(when, false, 0.85f) + Px(4);
            const float room = at.x + size.x - pad - textX;
            const float nameY = at.y + pad + (portrait - line * 1.1f - Px(2) - line * 0.89f) * 0.5f;
            TextAt({textX, nameY}, room - whenWidth - Px(6), PlayName(play), Palette::Text, true, 1.1f);
            RightText(at.x + size.x - pad, nameY + Px(2), when, Palette::TextMuted, false, 0.85f);
            const float byY = nameY + line * 1.1f + Px(2);
            const std::string name = PlayerName(player);
            const float nameWidth = (std::min)(room, TextWidth(name, true, 0.89f) + 2);
            TextAt({textX, byY}, nameWidth, name, TeamColor(s, player), true, 0.89f);
            if (entry.round) TextAt({textX + nameWidth + Px(8), byY}, room - nameWidth - Px(8), "Best of round " + std::to_string(entry.round), Palette::TextFaint, false, 0.89f);

            const float watchWidth = TextWidth("Watch", true, 0.89f) + Px(12);
            VictimRow(s, Victims(s, play), {at.x + pad, victimsY}, victim, size.x - pad * 2 - watchWidth);
        }

        constexpr float DeathCardHeight = 60;

        void DeathCard(const Snapshot& s, std::size_t number, const KillEvent& kill, ImVec2 at, ImVec2 size) {
            const float pad = Px(12);
            const float line = ImGui::GetTextLineHeight();
            const float middle = at.y + size.y * 0.5f;
            if (CardButton(at, size, "Killcam", middle - line * 0.89f * 0.5f)) WatchDeath(s, kill.at, kill.killer);
            const bool hovered = ImGui::IsItemHovered();

            const Player* by = PlayerById(s, kill.killer);
            const float portrait = Px(36);
            const ImVec2 portraitAt(at.x + pad, middle - portrait * 0.5f);
            if (by)
                TeamPortrait(s, *by, portraitAt, portrait);
            else
                ImGui::GetWindowDrawList()->AddRectFilled(portraitAt, {portraitAt.x + portrait, portraitAt.y + portrait}, UiColor::ScaleAlpha(Palette::Fill, ImGui::GetStyle().Alpha), Px(5));
            const float textX = portraitAt.x + portrait + Px(10);
            const std::string when = Duration(kill.at);
            const float whenWidth = hovered ? TextWidth("Killcam", true, 0.89f) : TextWidth(when, false, 0.85f);
            const float room = at.x + size.x - pad - whenWidth - Px(8) - textX;
            const float top = middle - (line + Px(2) + line * 0.89f) * 0.5f;
            TextAt({textX, top}, room, "Death " + std::to_string(number), Palette::Text, true);
            TextAt({textX, top + line + Px(2)}, room, by ? PlayerName(*by) : "By the map", by ? TeamColor(s, *by) : Palette::TextMuted, by != nullptr, 0.89f);
            if (!hovered) RightText(at.x + size.x - pad, middle - line * 0.85f * 0.5f, when, Palette::TextMuted, false, 0.85f);
        }

        void EmptyLine(float width, const char* text) {
            TextAt(ImGui::GetCursorScreenPos(), width, text, Palette::TextMuted, false, 0.93f);
            ImGui::Dummy({width, ImGui::GetTextLineHeight() + Px(4)});
        }

    } // namespace

    void PlaysPage(const Snapshot& s) {
        if (!s.streams) {
            UiWidgets::Notice(UiWidgets::Tone::Neutral, "No recording", "Plays are found in the match's recording, and this match has none.");
            return;
        }
        const auto plays = PlayOfTheGame::Read(s.streams.get());
        if (!plays) {
            UiWidgets::Notice(UiWidgets::Tone::Neutral, "Finding the plays", "This takes a moment after a match opens.");
            return;
        }

        if (BeginPageScroll("plays")) {
            const ListedPlays listed = Listed(s, *plays);
            const float width = ScrollInner();
            MatchPlay(s, listed.ofMatch, width);
            ImGui::Dummy({width, Px(2)});
            Timeline(s, *plays, listed, width);
            ImGui::Dummy({width, Px(10)});

            SectionTitle("Top plays", listed.plays.size(), width);
            if (listed.plays.empty())
                EmptyLine(width, s.active ? "Plays show as each round ends." : "No other plays in this match.");
            else
                CardGrid("plays", listed.plays.size(), Px(250), Px(PlayCardHeight), width, [&](std::size_t index, ImVec2 at, ImVec2 size) { PlayCard(s, listed.plays[index], at, size); });
            ImGui::Dummy({width, Px(10)});

            const auto deaths = LocalDeaths(s);
            SectionTitle("Your deaths", deaths.size(), width);
            if (deaths.empty())
                EmptyLine(width, LocalPlayer(s) ? "You didn't die." : "No player of yours in this match.");
            else
                CardGrid("deaths", deaths.size(), Px(210), Px(DeathCardHeight), width, [&](std::size_t index, ImVec2 at, ImVec2 size) { DeathCard(s, index + 1, *deaths[index], at, size); });
        }
        EndPageScroll();
    }

} // namespace MatchLedger::Ui::Detail
