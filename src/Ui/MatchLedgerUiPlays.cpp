#include "Ui/MatchLedgerUiClipExport.h"
#include "Ui/MatchLedgerUiCommon.h"

#include <algorithm>
#include <array>
#include <cmath>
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

        // The play of the game across the page: who, what, who they took down, and Watch. Returns its height.
        float MatchPlay(const Snapshot& s, const Play* play, ImVec2 at, float width) {
            const float line = ImGui::GetTextLineHeight();
            if (!play) {
                const float height = UiWidgets::TitleLineHeight();
                const float labelWidth = TextWidth("Play of the game", true) + 2;
                const float textY = at.y + std::round((height - line) * 0.5f);
                TextAt({at.x, textY}, labelWidth, "Play of the game", PotgGold, true);
                TextAt({at.x + labelWidth + Px(10), textY}, width - labelWidth - Px(10), s.active ? "Shows once the match is over." : "No plays in this match.", Palette::TextMuted);
                return height;
            }

            const float height = Px(92);
            const Player& player = KnownPlayer(s, play->player);
            TeamPortrait(s, player, at, height);
            const float textX = at.x + height + Px(18);

            const float frame = ImGui::GetFrameHeight();
            const float buttonWidth = Px(120);
            const float buttonX = at.x + width - buttonWidth;
            const bool exports = ClipExport::Offered();
            const float buttonGap = Px(8);
            const float buttonsTop = at.y + (height - (exports ? frame * 2 + buttonGap : frame)) * 0.5f;
            ImGui::SetCursorScreenPos({buttonX, buttonsTop});
            if (UiWidgets::Button("Watch", {buttonWidth, frame}, UiWidgets::ButtonKind::Primary)) WatchListed(s, *play, "Play of the game", true);
            if (exports) {
                const char* blocked = ClipExport::Working() ? nullptr : ClipExport::Unavailable(s);
                ImGui::SetCursorScreenPos({buttonX, buttonsTop + frame + buttonGap});
                ImGui::BeginDisabled(blocked != nullptr);
                if (UiWidgets::Button("Export clip", {buttonWidth, frame})) ExportStretch(s, play->start, play->end, play->player);
                ImGui::EndDisabled();
                if (blocked && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) UiWidgets::Tooltip(blocked);
            }

            // Who they took down stands in the page's second column, or as far right as the name and the buttons allow.
            const std::string title = PlayName(*play);
            const std::string name = PlayerName(player);
            const std::string time = "at " + Duration(play->start);
            const float textWidth = (std::max)(TextWidth(title, true, 1.7f), TextWidth(name, true) + Px(6) + TextWidth(time)) + 4;
            const auto victims = Victims(s, *play);
            const float victim = Px(50);
            const float victimsWidth = (std::min)(VictimRowWidth(victims.size(), victim), Px(400));
            std::string figures = Compact(play->damage) + " damage";
            if (play->assists) figures = Counted(static_cast<std::uint64_t>(play->assists), "assist", "assists") + "  /  " + figures;
            const float blockWidth = (std::max)(victimsWidth, TextWidth(figures, false, 0.85f) + 2);
            const UiWidgets::Grid grid = UiWidgets::PageGrid();
            const float victimsX = (std::min)((std::max)(at.x + grid.column + grid.gap, textX + textWidth + Px(24)), buttonX - Px(24) - blockWidth);
            if (!victims.empty()) {
                const float rowY = at.y + (height - victim - Px(6) - line * 0.85f) * 0.5f;
                VictimRow(s, victims, {victimsX, rowY}, victim, victimsWidth);
                TextAt({victimsX, rowY + victim + Px(6)}, blockWidth, figures, Palette::TextMuted, false, 0.85f);
            }

            const float room = (victims.empty() ? buttonX : victimsX) - Px(16) - textX;
            const float blockHeight = line * 0.89f + Px(4) + line * 1.7f + Px(4) + line;
            const float top = at.y + (height - blockHeight) * 0.5f;
            PanelLabel({textX, top}, "Play of the game", PotgGold);
            TextAt({textX, top + line * 0.89f + Px(4)}, room, title, Palette::Text, true, 1.7f);
            const float byY = top + line * 0.89f + Px(4) + line * 1.7f + Px(4);
            const float nameWidth = (std::min)(room, TextWidth(name, true) + 2);
            TextAt({textX, byY}, nameWidth, name, TeamColor(s, player), true);
            TextAt({textX + nameWidth + Px(6), byY}, room - nameWidth - Px(6), time, Palette::TextMuted);
            return height;
        }

        constexpr std::size_t PinVictims = 4;

        // The chips' measures at a size of 1 or more.
        struct PinLayout {
            explicit PinLayout(float size) : titleScale(0.93f * size), detailScale(0.82f * size), height(Px(48 * size)), pad(Px(6 * size)), portrait(Px(36 * size)), textGap(Px(10 * size)), victim(Px(24 * size)), stemGap(Px(18 * size)), laneGap(Px(10 * size)) {}

            float titleScale;
            float detailScale;
            float height;
            float pad;
            float portrait;
            float textGap;
            float victim;
            float stemGap; // Between the line and the nearest lane, room for the kill ticks.
            float laneGap;
        };

        // A listed play on the timeline: a chip over the line for your side (or the first team), under it for the
        // other, joined by a stem to where it started.
        struct Pin {
            const Play* play = nullptr;
            const Player* player = nullptr;
            bool ofMatch = false;
            int round = 0;
            std::string name;
            std::string time;
            std::string caption;
            std::vector<const Player*> victims;
            bool above = true;
            float timeX = 0;
            std::array<float, 5> anchors{}; // Where it may stand, most liked first.
            float x = 0;
            float textWidth = 0;
            float timeSlot = 0;
            float width = 0;
            int lane = 0; // 0 is next to the line.
        };

        Pin MakePin(const Snapshot& s, const Play& play, bool ofMatch, int round, const PinLayout& layout) {
            Pin pin;
            pin.play = &play;
            pin.player = &KnownPlayer(s, play.player);
            pin.ofMatch = ofMatch;
            pin.round = round;
            pin.name = PlayerName(*pin.player);
            pin.time = Duration(play.start);
            pin.caption = ofMatch ? "Play of the game" : round ? "Best of round " + std::to_string(round) : std::string();
            pin.victims = Victims(s, play);
            pin.above = TeamColor(s, *pin.player) != EnemyColor;
            pin.timeSlot = (std::max)(TextWidth(pin.time, false, layout.detailScale), TextWidth("Watch", true, layout.detailScale)) + 2;
            const float title = TextWidth(PlayName(play), true, layout.titleScale) + 2 + Px(6) + pin.timeSlot;
            float detail = TextWidth(pin.name, true, layout.detailScale) + 2;
            if (!pin.caption.empty()) detail += Px(6) + TextWidth(pin.caption, false, layout.detailScale) + 2;
            pin.textWidth = (std::max)(title, detail);
            const float victims = VictimRowWidth((std::min)(pin.victims.size(), PinVictims), layout.victim);
            pin.width = std::ceil(layout.pad + layout.portrait + layout.textGap + pin.textWidth + (victims > 0 ? Px(14) + victims : 0.0f) + Px(12));
            return pin;
        }

        bool Covers(const Pin& pin, float x) {
            const float margin = Px(4);
            return x >= pin.x - margin && x <= pin.x + pin.width + margin;
        }

        constexpr int MaxLanes = 4;

        float PinGap() {
            return Px(8);
        }

        // Whether `pin` keeps clear of `placed`: it overlaps none in its lane, its stem passes none nearer the line, and
        // it hides no stem of one farther out. Plays at nearly the same time share a stem.
        bool Clear(const Pin& pin, std::span<Pin* const> placed) {
            const float gap = PinGap();
            return std::none_of(placed.begin(), placed.end(), [&](const Pin* other) {
                if (other->lane == pin.lane) return other->x < pin.x + pin.width + gap && pin.x < other->x + other->width + gap;
                if (std::fabs(other->timeX - pin.timeX) < gap) return false;
                return other->lane > pin.lane ? Covers(pin, other->timeX) : Covers(*other, pin.timeX);
            });
        }

        // Pins in time order, depth first over each one's lanes and anchors, nearest lane first, until all are clear or
        // the budget runs out.
        bool StackPins(std::span<Pin* const> side, int& budget, std::size_t index = 0) {
            if (index == side.size()) return true;
            Pin& pin = *side[index];
            for (pin.lane = 0; pin.lane < MaxLanes; ++pin.lane) {
                for (const float x : pin.anchors) {
                    if (--budget < 0) return false;
                    pin.x = x;
                    if (Clear(pin, side.first(index)) && StackPins(side, budget, index + 1)) return true;
                }
            }
            return false;
        }

        // In the fewest lanes, each as far left as its stem lets it and in the nearest lane it fits.
        void PackPins(std::span<Pin* const> side) {
            std::vector<float> ends;
            for (Pin* pin : side) {
                const auto [leftmost, rightmost] = std::minmax_element(pin->anchors.begin(), pin->anchors.end());
                const auto lane = std::find_if(ends.begin(), ends.end(), [&](float end) { return end + PinGap() <= *rightmost; });
                pin->lane = static_cast<int>(lane - ends.begin());
                if (lane == ends.end()) {
                    pin->x = *leftmost;
                    ends.push_back(pin->x + pin->width);
                } else {
                    pin->x = (std::max)(*leftmost, *lane + PinGap());
                    *lane = pin->x + pin->width;
                }
            }
        }

        int LaneCount(const std::vector<Pin>& pins, bool above) {
            int count = 0;
            for (const Pin& pin : pins)
                if (pin.above == above) count = (std::max)(count, pin.lane + 1);
            return count;
        }

        void DrawPin(const Snapshot& s, const Pin& pin, float top, bool hovered, const PinLayout& layout) {
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            const float line = ImGui::GetTextLineHeight();
            const ImVec2 at(pin.x, top);
            const ImVec2 end(pin.x + pin.width, top + layout.height);
            draw->AddRectFilled(at, end, UiColor::ScaleAlpha(hovered ? Palette::Fill : Palette::BoxHover, alpha), Metrics::ControlRounding);
            if (pin.ofMatch) {
                const float ring = Px(1.5f);
                draw->AddRect({at.x + ring * 0.5f, at.y + ring * 0.5f}, {end.x - ring * 0.5f, end.y - ring * 0.5f}, UiColor::ScaleAlpha(PotgGold, alpha), Metrics::ControlRounding, 0, ring);
            }
            TeamPortrait(s, *pin.player, {at.x + layout.pad, top + (layout.height - layout.portrait) * 0.5f}, layout.portrait);

            const float textX = at.x + layout.pad + layout.portrait + layout.textGap;
            const float titleY = std::round(top + (layout.height - line * (layout.titleScale + layout.detailScale) - Px(3)) * 0.5f);
            const std::string title = PlayName(*pin.play);
            const float titleWidth = TextWidth(title, true, layout.titleScale) + 2;
            TextAt({textX, titleY}, titleWidth, title, Palette::Text, true, layout.titleScale);
            const float timeY = titleY + line * (layout.titleScale - layout.detailScale) * 0.6f;
            TextAt({textX + titleWidth + Px(6), timeY}, pin.timeSlot + 1, hovered ? "Watch" : pin.time, hovered ? Palette::Accent : Palette::TextMuted, hovered, layout.detailScale);

            const float detailY = titleY + line * layout.titleScale + Px(3);
            const float nameWidth = TextWidth(pin.name, true, layout.detailScale) + 2;
            TextAt({textX, detailY}, nameWidth, pin.name, TeamColor(s, *pin.player), true, layout.detailScale);
            if (!pin.caption.empty()) TextAt({textX + nameWidth + Px(6), detailY}, pin.textWidth - nameWidth - Px(6), pin.caption, pin.ofMatch ? PotgGold : Palette::TextFaint, false, layout.detailScale);

            if (pin.victims.empty()) return;
            const float victims = VictimRowWidth((std::min)(pin.victims.size(), PinVictims), layout.victim);
            VictimRow(s, pin.victims, {end.x - Px(12) - victims, top + (layout.height - layout.victim) * 0.5f}, layout.victim, victims);
        }

        // Minute marks far enough apart to read.
        double ScaleStep(double seconds, float width) {
            for (const double step : {30.0, 60.0, 120.0, 300.0, 600.0})
                if (width * static_cast<float>(step / seconds) >= Px(80)) return step;
            return 1200.0;
        }

        struct AxisPiece {
            double from = 0.0;
            double to = 0.0;
            float x = 0.0f;
            float width = 0.0f;
            bool cut = false;
        };

        // The match along the line from `left` to `right`, with the time in spawn before each round cut to a short
        // break, so the rounds get the room.
        struct TimeAxis {
            std::vector<AxisPiece> pieces;
            double liveSeconds = 0.0;
            float liveWidth = 0.0f;

            TimeAxis(const PlayOfTheGame::Plays& plays, double seconds, float left, float right) {
                const float width = right - left;
                const float cutWidth = (std::min)(Px(34), width * 0.05f);
                double at = 0.0;
                const auto add = [&](double to, bool inSpawn) {
                    to = std::clamp(to, at, seconds);
                    if (to <= at) return;
                    // Cut only where the break is much shorter than the time would be.
                    const bool cut = inSpawn && static_cast<float>((to - at) / seconds) * width > cutWidth * 1.5f;
                    pieces.push_back({at, to, 0.0f, 0.0f, cut});
                    at = to;
                };
                for (const PlayOfTheGame::Span& span : plays.spans) {
                    add(span.start, true);
                    add(span.end, false);
                }
                add(seconds, false);

                std::size_t cuts = 0;
                for (const AxisPiece& piece : pieces) {
                    if (piece.cut)
                        ++cuts;
                    else
                        liveSeconds += piece.to - piece.from;
                }
                liveWidth = width - cutWidth * static_cast<float>(cuts);
                float x = left;
                for (AxisPiece& piece : pieces) {
                    piece.x = x;
                    piece.width = piece.cut ? cutWidth : liveSeconds > 0.0 ? liveWidth * static_cast<float>((piece.to - piece.from) / liveSeconds) : 0.0f;
                    x += piece.width;
                }
                if (!pieces.empty()) pieces.back().width = right - pieces.back().x;
            }

            float X(double seconds) const {
                if (pieces.empty()) return 0.0f;
                for (const AxisPiece& piece : pieces) {
                    if (seconds > piece.to) continue;
                    const double along = (std::max)(0.0, seconds - piece.from) / (piece.to - piece.from);
                    return std::round(piece.x + piece.width * static_cast<float>(along));
                }
                return std::round(pieces.back().x + pieces.back().width);
            }

            bool InCut(double seconds) const {
                return std::any_of(pieces.begin(), pieces.end(), [seconds](const AxisPiece& piece) { return piece.cut && seconds >= piece.from && seconds <= piece.to; });
            }
        };

        // A break in the line: it zig-zags across the time it leaves out.
        void AxisBreak(ImDrawList* draw, const AxisPiece& piece, float y, ImU32 color) {
            const float from = piece.x + Px(4);
            const float to = piece.x + piece.width - Px(4);
            const float step = Px(4);
            const float height = Px(4);
            ImVec2 points[32];
            int count = 0;
            points[count++] = {from, y};
            float side = -1.0f;
            for (float x = from + step * 0.5f; x < to - step * 0.5f && count < IM_ARRAYSIZE(points) - 1; x += step) {
                points[count++] = {x, y + side * height};
                side = -side;
            }
            points[count++] = {to, y};
            draw->AddPolyline(points, count, color, ImDrawFlags_None, Px(1.5f));
        }

        // Every listed play in time order, where it may stand but in no lane yet.
        std::vector<Pin> PinsOf(const Snapshot& s, const ListedPlays& listed, const TimeAxis& axis, const PinLayout& layout, float left, float right) {
            std::vector<Pin> pins;
            const auto add = [&](const Play& play, bool ofMatch, int round) {
                Pin pin = MakePin(s, play, ofMatch, round, layout);
                pin.timeX = axis.X(play.start);
                // Its portrait over the stem, then the stem near either end of it or in its middle.
                const auto standing = [&](float x) { return std::round(std::clamp(x, left, (std::max)(left, right - pin.width))); };
                const float centre = layout.pad + layout.portrait * 0.5f;
                const float edge = Px(10);
                pin.anchors = {standing(pin.timeX - centre), standing(pin.timeX - edge), standing(pin.timeX + centre - pin.width), standing(pin.timeX + edge - pin.width), standing(pin.timeX - pin.width * 0.5f)};
                pins.push_back(std::move(pin));
            };
            if (listed.ofMatch) add(*listed.ofMatch, true, 0);
            for (const ListedPlay& entry : listed.plays)
                add(*entry.play, false, entry.round);
            std::sort(pins.begin(), pins.end(), [](const Pin& a, const Pin& b) { return a.timeX < b.timeX; });
            return pins;
        }

        std::array<std::vector<Pin*>, 2> PinSides(std::vector<Pin>& pins) {
            std::array<std::vector<Pin*>, 2> sides;
            for (Pin& pin : pins)
                sides[pin.above ? 0 : 1].push_back(&pin);
            return sides;
        }

        // How far a side's lanes reach from the line.
        float LanesReach(int lanes, const PinLayout& layout) {
            return lanes ? static_cast<float>(lanes) * (layout.height + layout.laneGap) - layout.laneGap + layout.stemGap : Px(14);
        }

        struct PlacedPins {
            PinLayout layout{1};
            std::vector<Pin> pins;
            // With no plays, one lane above the line holds the note that says so.
            int lanesAbove = 1;
            int lanesBelow = 0;

            float Reach() const {
                return LanesReach(lanesAbove, layout) + LanesReach(lanesBelow, layout);
            }
        };

        // As large as fits in `room` with every stem clear, else as large as fits with stems that run behind what is in
        // the way. The lanes then spread over the room that is left.
        PlacedPins PlacePins(const Snapshot& s, const ListedPlays& listed, const TimeAxis& axis, float left, float right, float room) {
            struct Try {
                float size;
                bool clearStems;
            };
            PlacedPins placed;
            for (const Try& next : {Try{1.25f, true}, Try{1.0f, true}, Try{1.25f, false}, Try{1.0f, false}}) {
                placed.layout = PinLayout(next.size);
                placed.pins = PinsOf(s, listed, axis, placed.layout, left, right);
                if (placed.pins.empty()) break;
                const auto sides = PinSides(placed.pins);
                if (next.clearStems) {
                    int budget = 2000;
                    if (!StackPins(sides[0], budget) || !StackPins(sides[1], budget)) continue;
                } else {
                    for (const auto& side : sides)
                        PackPins(side);
                }
                placed.lanesAbove = LaneCount(placed.pins, true);
                placed.lanesBelow = LaneCount(placed.pins, false);
                if (placed.Reach() <= room) break;
            }

            const float spare = room - placed.Reach();
            if (spare <= 0) return placed;
            // The gaps between lanes take half as much as the stems by the line.
            const int gaps = (std::max)(0, placed.lanesAbove - 1) + (std::max)(0, placed.lanesBelow - 1);
            const float share = spare / (2 + static_cast<float>(gaps) * 0.5f);
            placed.layout.stemGap += std::floor(share);
            placed.layout.laneGap += std::floor(share * 0.5f);
            return placed;
        }

        // The match from start to end: its rounds, every kill as a tick on the line (your side's above, the other's
        // under it), and each listed play as a chip at its time, one click from watching. It fills `room` or, with more
        // plays than that holds, runs past it. Returns its height.
        float Timeline(const Snapshot& s, const PlayOfTheGame::Plays& plays, const ListedPlays& listed, ImVec2 at, float width, float room) {
            if (s.seconds <= 0) return 0;
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            const float line = ImGui::GetTextLineHeight();
            const float left = at.x;
            const float right = at.x + width;
            const TimeAxis axis(plays, s.seconds, left, right);
            const auto xOf = [&axis](double seconds) { return axis.X(seconds); };

            const bool rounds = plays.spans.size() >= 2;
            const float roundsHeight = rounds ? std::round(line * 0.89f + Px(12)) : 0.0f;
            const float lanesRoom = room - roundsHeight - Px(10) - std::ceil(line * 0.82f);
            const PlacedPins placed = PlacePins(s, listed, axis, left, right, lanesRoom);
            const PinLayout& layout = placed.layout;
            const std::vector<Pin>& pins = placed.pins;
            const float lanesTop = at.y + roundsHeight;
            const float axisY = std::round(lanesTop + LanesReach(placed.lanesAbove, layout));
            const float lanesBottom = lanesTop + (std::max)(lanesRoom, placed.Reach());
            const float scaleY = lanesBottom + Px(10);

            // A mark falls in no break, and its time stays clear of its neighbours' and the ends'.
            const double step = ScaleStep(axis.liveSeconds, axis.liveWidth);
            float lastMark = left;
            for (double t = step; t < s.seconds; t += step) {
                const float x = xOf(t);
                if (axis.InCut(t) || x - lastMark < Px(56) || right - x < Px(48)) continue;
                lastMark = x;
                draw->AddLine({x, scaleY - Px(6)}, {x, scaleY - Px(2)}, UiColor::ScaleAlpha(Palette::BorderStrong, alpha), 1.0f);
                CenterText(x - Px(30), Px(60), scaleY, Duration(t), Palette::TextFaint, false, 0.82f);
            }
            TextAt({left, scaleY}, Px(60), "0:00", Palette::TextFaint, false, 0.82f);
            RightText(right, scaleY, Duration(s.seconds), Palette::TextFaint, false, 0.82f);

            for (const AxisPiece& piece : axis.pieces) {
                if (piece.cut)
                    AxisBreak(draw, piece, axisY, UiColor::ScaleAlpha(Palette::BorderStrong, alpha));
                else
                    draw->AddLine({piece.x, axisY}, {piece.x + piece.width, axisY}, UiColor::ScaleAlpha(Palette::Divider, alpha), Px(2));
            }
            for (std::size_t round = 0; round < plays.spans.size(); ++round) {
                const float from = xOf(plays.spans[round].start);
                const float to = xOf(plays.spans[round].end);
                draw->AddLine({from, axisY}, {to, axisY}, UiColor::ScaleAlpha(Palette::BorderStrong, alpha), Px(2));
                if (!rounds) continue;
                draw->AddLine({from, at.y}, {from, lanesBottom}, UiColor::ScaleAlpha(Palette::Border, alpha), 1.0f);
                TextAt({from + Px(8), at.y}, to - from - Px(10), "Round " + std::to_string(round + 1), Palette::TextMuted, true, 0.89f);
            }

            for (const auto& kill : s.killLog) {
                const Player* killer = PlayerById(s, kill.killer);
                if (!killer) continue;
                const ImU32 color = TeamColor(s, *killer);
                const float x = xOf(kill.at);
                const float side = color == EnemyColor ? 1.0f : -1.0f;
                draw->AddLine({x, axisY + side * Px(4)}, {x, axisY + side * Px(11)}, UiColor::ScaleAlpha(color, alpha * 0.55f), Px(2));
            }

            if (pins.empty()) {
                const char* note = s.active ? "Plays show as each round ends." : "No plays in this match.";
                CenterText(left, right - left, std::round(axisY - layout.stemGap * 0.5f - line), note, Palette::TextMuted);
            }

            const auto laneTop = [&](const Pin& pin) {
                const float offset = static_cast<float>(pin.lane) * (layout.height + layout.laneGap);
                return pin.above ? axisY - layout.stemGap - layout.height - offset : axisY + layout.stemGap + offset;
            };
            const bool windowHovered = ImGui::IsWindowHovered();
            const auto isHovered = [&](const Pin& pin) {
                const float top = laneTop(pin);
                return windowHovered && ImGui::IsMouseHoveringRect({pin.x, top}, {pin.x + pin.width, top + layout.height});
            };

            // Stems and dots first, so a stem that can't stay clear runs behind the chips.
            for (const Pin& pin : pins) {
                const bool hovered = isHovered(pin);
                const ImU32 color = pin.ofMatch ? PotgGold : TeamColor(s, *pin.player);
                const float edge = pin.above ? laneTop(pin) + layout.height : laneTop(pin);
                draw->AddLine({pin.timeX, edge}, {pin.timeX, axisY}, UiColor::ScaleAlpha(color, alpha * (hovered ? 1.0f : 0.5f)), Px(1.5f));
                if (hovered) draw->AddLine({pin.timeX, axisY}, {(std::max)(pin.timeX + Px(4), xOf(pin.play->end)), axisY}, UiColor::ScaleAlpha(color, alpha), Px(4));
            }
            for (const Pin& pin : pins) {
                const ImU32 color = pin.ofMatch ? PotgGold : TeamColor(s, *pin.player);
                draw->AddCircleFilled({pin.timeX, axisY}, Px(6.5f), UiColor::ScaleAlpha(Palette::WindowBg, alpha));
                draw->AddCircleFilled({pin.timeX, axisY}, Px(4.5f), UiColor::ScaleAlpha(color, alpha));
            }

            for (std::size_t index = 0; index < pins.size(); ++index) {
                const Pin& pin = pins[index];
                const float top = laneTop(pin);
                DrawPin(s, pin, top, isHovered(pin), layout);
                ImGui::SetCursorScreenPos({pin.x, top});
                ImGui::PushID(static_cast<int>(index));
                if (ImGui::InvisibleButton("##pin", {pin.width, layout.height})) WatchListed(s, *pin.play, pin.ofMatch ? "Play of the game" : pin.round ? "Play of round " + std::to_string(pin.round) : PlayName(*pin.play), pin.ofMatch);
                if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                ImGui::PopID();
            }
            return scaleY + std::ceil(line * 0.82f) - at.y;
        }

    } // namespace

    void PlaysPage(const Snapshot& s) {
        if (!s.streams) {
            UiWidgets::EmptyState("No recording", "Plays are found in the match's recording, and this match has none.");
            return;
        }
        const auto plays = PlayOfTheGame::Read(s.streams.get());
        if (!plays) {
            UiWidgets::EmptyState("Finding the plays", "This takes a moment after a match opens.");
            return;
        }

        const ListedPlays listed = Listed(s, *plays);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        const float room = UiWidgets::PageRoom();
        const float top = MatchPlay(s, listed.ofMatch, at, width) + Px(22);
        const float height = top + Timeline(s, *plays, listed, {at.x, at.y + top}, width, room - top);
        ImGui::SetCursorScreenPos(at);
        ImGui::Dummy({width, height});
    }

} // namespace MatchLedger::Ui::Detail
