#include "Ui/MatchLedgerUiClipExport.h"
#include "Ui/MatchLedgerUiCommon.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <numeric>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Anticheat/DeviceCatalogue.h"
#include "Hud/MatchLedgerHudArt.h"
#include "Model/MatchLedgerCombat.h"
#include "Product/MatchLedgerRuntime.h"
#include "Support/MatchLedgerMath.h"
#include "src/Overlay/UiFeedback.h"

namespace MatchLedger::Ui::Detail {

    namespace {
        // A part's title, with what it doesn't say behind a "?". Returns how far under it the part starts.
        float PartTitle(ImVec2 at, const char* title, const char* help = nullptr) {
            constexpr float Scale = 0.89f;
            PanelLabel(at, title);
            if (help) {
                ImGui::SetCursorScreenPos(at);
                ImGui::Dummy({TextWidth(title, true, Scale), ImGui::GetTextLineHeight() * Scale});
                UiWidgets::HelpMarker(help);
            }
            return ImGui::GetTextLineHeight() + Px(10);
        }

        struct Figure {
            std::string value;
            const char* label;
            const char* help = nullptr;
        };

        std::array<Figure, 9> Figures(const Snapshot& s, const Player& p) {
            const auto [hits, shots] = HitCounts(p);
            // Makoa's cannon has no headshots, so his hook's aim stands in.
            const bool hooks = p.champion == "Makoa";
            const std::string aimRate = hooks ? (p.hookThrows ? Rate(p.hookHits, p.hookThrows) : "-") : ShowsHeadshotRate(p) ? Rate(p.aim.headshots, p.aim.hits) : "-";
            const auto amount = [](int value) { return value > 0 ? Number(static_cast<double>(value)) : std::string("-"); };
            return {{
                {std::to_string(p.scores.kills), "Kills"},
                {std::to_string(p.scores.deaths), "Deaths"},
                {std::to_string(p.scores.assists), "Assists"},
                {Number(static_cast<double>(p.scores.damage)), "Damage"},
                {amount(p.scores.healing), "Healing"},
                {amount(p.scores.shielding), "Shielding"},
                {Rate(hits, shots), "Hit rate"},
                {aimRate, hooks ? "Hook hit rate" : "Headshot rate"},
                {Number(std::round(OverallScore(s, p))), "Overall", "Out of 100, from their best four of kills, kill share, damage, damage per death, dealt per taken, healing, shielding, objective and assists, each against the best in the match."},
            }};
        }

        constexpr float FigureValueScale = 1.35f;
        constexpr float FigureLabelScale = 0.86f;

        float FigureHeight() {
            return std::round(ImGui::GetTextLineHeight() * (FigureValueScale + FigureLabelScale));
        }

        void FigureCell(const Figure& figure, ImVec2 at, float width) {
            const bool missing = figure.value == "--" || figure.value == "-";
            TextAt(at, width, missing ? "-" : figure.value, missing ? Palette::TextFaint : Palette::Text, true, FigureValueScale);
            TextAt({at.x, at.y + ImGui::GetTextLineHeight() * FigureValueScale}, width, figure.label, Palette::TextMuted, false, FigureLabelScale);
            if (figure.help) HoverTooltip(at, {width, FigureHeight()}, figure.help);
        }

        // The line under the champion: how you did with or against them before, or against your own usual.
        std::pair<std::string, ImU32> HistoryLine(const Snapshot& s, const Player& p) {
            if (p.local) return {VersusAverage(s, p), Palette::TextMuted};
            const auto* person = KnownPlayer(p);
            if (!person) return {};
            const auto flagged = FlaggedBefore(*person);
            if (!flagged.empty()) return {flagged, Palette::Warning};
            return {KnownPlayerText(*person), Palette::TextMuted};
        }

        // Portrait with the name and the line about them beside it, then the nine figures in three columns. Returns
        // the height.
        float Ident(const Snapshot& s, const Player& p, ImVec2 at, float width) {
            constexpr int FiguresInRow = 3;
            const float portrait = Px(64);
            const float line = ImGui::GetTextLineHeight();
            TeamPortrait(s, p, at, portrait);
            const float textX = at.x + portrait + Px(12);
            const float textWidth = at.x + width - textX;
            const auto [note, noteColor] = HistoryLine(s, p);
            constexpr float NameScale = 1.45f;
            if (note.empty()) {
                WhoCell(p, {textX, at.y}, textWidth, portrait, NameScale);
            } else {
                constexpr float NoteScale = 0.88f;
                const float nameHeight = line * NameScale;
                const float top = at.y + (portrait - nameHeight - Px(3) - line * NoteScale) * 0.5f;
                WhoCell(p, {textX, top}, textWidth, nameHeight, NameScale);
                const float noteY = top + nameHeight + Px(3);
                TextAt({textX, noteY}, textWidth, note, noteColor, false, NoteScale);
                if (TextWidth(note, false, NoteScale) > textWidth) HoverTooltip({textX, noteY}, {textWidth, line}, note);
            }

            const auto figures = Figures(s, p);
            const float column = width / FiguresInRow;
            const float rowStep = FigureHeight() + Px(9);
            const float y = at.y + portrait + Px(14);
            for (std::size_t index = 0; index < figures.size(); ++index)
                FigureCell(figures[index], {at.x + column * static_cast<float>(index % FiguresInRow), y + rowStep * static_cast<float>(index / FiguresInRow)}, column - Px(6));
            return y + rowStep * static_cast<float>(figures.size() / FiguresInRow) - Px(9) - at.y;
        }

        constexpr float CardNameScale = 0.86f;

        struct CardSizes {
            float talentColumn = 0;
            float card = 0;
            float height = 0;
            float gap = 0;
        };

        CardSizes CardSizesFor(float width) {
            CardSizes sizes;
            sizes.gap = std::clamp(std::round(width * 0.017f), Px(5), Px(11));
            sizes.talentColumn = std::clamp(std::round(width * 0.13f), Px(48), Px(84));
            sizes.card = std::clamp(std::floor((width - sizes.talentColumn - sizes.gap * 5) / 5), Px(36), Px(100));
            sizes.height = std::round(sizes.card * 84.0f / 110.0f);
            return sizes;
        }

        // The talent and the five cards, each with its level on the art and its name under it. Returns the height.
        float Cards(const PlayerLoadout& loadout, ImVec2 at, float width) {
            const CardSizes sizes = CardSizesFor(width);
            const float line = ImGui::GetTextLineHeight();
            const float nameY = at.y + sizes.height + Px(6);
            const float foot = nameY + line * CardNameScale;
            if (!loadout.recorded) {
                TextAt({at.x, at.y + (sizes.height - line) * 0.5f}, width, "The loadout wasn't recorded", Palette::TextMuted);
                return foot - at.y;
            }

            const float talent = (std::min)(sizes.height, sizes.talentColumn);
            const ImVec2 talentAt(at.x + (sizes.talentColumn - talent) * 0.5f, at.y + (sizes.height - talent) * 0.5f);
            if (loadout.talent > 0) {
                LoadoutArt(loadout.talent, talentAt, {talent, talent}, talent * 0.5f);
                CenterText(at.x, sizes.talentColumn, nameY, LoadoutName(loadout.talent), Palette::Text, true, CardNameScale);
                LoadoutHover(loadout.talent, 1, at, {sizes.talentColumn, foot - at.y});
            } else {
                ImGui::GetWindowDrawList()->AddCircleFilled({talentAt.x + talent * 0.5f, talentAt.y + talent * 0.5f}, talent * 0.5f, UiColor::ScaleAlpha(Palette::Fill, ImGui::GetStyle().Alpha * 0.5f));
                CenterText(at.x, sizes.talentColumn, nameY, "No talent", Palette::TextFaint, false, CardNameScale);
            }

            // A long name may run into the gap after its card, as the next name starts at its own card.
            float x = at.x + sizes.talentColumn + sizes.gap;
            for (std::size_t slot = 0; slot < loadout.cards.size(); ++slot) {
                const int card = loadout.cards[slot];
                LoadoutTile(card, loadout.cardLevels[slot], {x, at.y}, {sizes.card, sizes.height}, Px(6));
                if (card > 0) {
                    TextAt({x, nameY}, sizes.card + sizes.gap - Px(4), LoadoutName(card), Palette::TextMuted, false, CardNameScale);
                    LoadoutHover(card, loadout.cardLevels[slot], {x, at.y}, {sizes.card, foot - at.y});
                }
                x += sizes.card + sizes.gap;
            }
            return foot - at.y;
        }

        // The items held at the end, each one's level on its icon and the times it reached each level under its name.
        // Returns the height.
        float Items(const PlayerLoadout& loadout, ImVec2 at, float width, int columns) {
            constexpr float NameScale = 0.93f;
            constexpr float TimesScale = 0.85f;
            const float line = ImGui::GetTextLineHeight();
            if (loadout.items.empty()) {
                TextAt(at, width, loadout.recorded ? "No items bought" : "", Palette::TextMuted, false, NameScale);
                return line;
            }
            const float icon = Px(36);
            const float gap = Px(14);
            const float rowGap = Px(10);
            const float column = std::floor((width - gap * static_cast<float>(columns - 1)) / static_cast<float>(columns));
            const float textGap = Px(3);
            const float textHeight = line * (NameScale + TimesScale) + textGap;
            const float rowHeight = (std::max)(icon, textHeight);
            for (std::size_t slot = 0; slot < loadout.items.size(); ++slot) {
                const ItemBought& bought = loadout.items[slot];
                const float x = at.x + static_cast<float>(slot % columns) * (column + gap);
                const float y = at.y + static_cast<float>(slot / columns) * (rowHeight + rowGap);
                std::string times;
                for (const double reached : bought.reached)
                    if (reached >= 0) times += (times.empty() ? "" : "  ") + Duration(reached);
                LoadoutTile(bought.item, bought.level, {x, y + (rowHeight - icon) * 0.5f}, {icon, icon}, Px(6));
                const float textX = x + icon + Px(10);
                const float textY = y + (rowHeight - textHeight) * 0.5f;
                TextAt({textX, textY}, x + column - textX, LoadoutName(bought.item), Palette::Text, true, NameScale);
                TextAt({textX, textY + line * NameScale + textGap}, x + column - textX, times, Palette::TextMuted, false, TimesScale);
                LoadoutHover(bought.item, bought.level, {x, y}, {column, rowHeight});
            }
            const int rows = (static_cast<int>(loadout.items.size()) + columns - 1) / columns;
            return static_cast<float>(rows) * (rowHeight + rowGap) - rowGap;
        }

        float KillerPortrait() {
            return Px(24);
        }

        float LifeBarHeight() {
            return Px(18);
        }

        float LivesHeight() {
            return KillerPortrait() + Px(4) + LifeBarHeight();
        }

        // Each life as a bar at its time in the match with its kills, and who ended it over the bar's end.
        void Lives(const Snapshot& s, const Player& p, ImVec2 at, float fullWidth) {
            constexpr float KillsScale = 0.85f;
            const float line = ImGui::GetTextLineHeight();
            const float barHeight = LifeBarHeight();
            const float barY = at.y + LivesHeight() - barHeight;
            const float labelWidth = TextWidth("Lives", true, 0.89f) + Px(14);
            PanelLabel({at.x, barY + (barHeight - line * 0.89f) * 0.5f}, "Lives");
            if (p.lives.empty() || s.seconds <= 0) return;
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            const float killer = KillerPortrait();
            const bool recorded = ShowsWholeMatch(s);
            const float left = at.x + labelWidth;
            const float width = fullWidth - labelWidth;
            const auto xOf = [&](double seconds) { return left + width * static_cast<float>(std::clamp(seconds / s.seconds, 0.0, 1.0)); };
            for (std::size_t index = 0; index < p.lives.size(); ++index) {
                const auto& life = p.lives[index];
                const float from = xOf(life.start);
                const float to = (std::max)(from + Px(3), xOf(life.end));
                draw->AddRectFilled({from, barY}, {to, barY + barHeight}, UiColor::ScaleAlpha(Palette::Raised, alpha), Px(3));
                const std::string kills = Counted(static_cast<std::uint64_t>(life.kills), "kill", "kills");
                if (life.kills > 0 && to - from > TextWidth(kills, true, KillsScale) + Px(10)) TextAt({from + Px(6), barY + (barHeight - line * KillsScale) * 0.5f}, to - from - Px(6), kills, Palette::Text, true, KillsScale);
                HoverTooltip({from, barY}, {to - from, barHeight}, "Life " + std::to_string(index + 1) + ", " + Duration(life.start) + " to " + Duration(life.end) + ", " + kills);

                const bool died = life.end < s.seconds - 2;
                if (!died) continue;
                draw->AddRectFilled({to - Px(1), barY - Px(3)}, {to + Px(1), barY + barHeight}, UiColor::ScaleAlpha(Palette::Danger, alpha), 1);
                const Player* by = PlayerById(s, life.killer);
                if (!by) continue;
                const ImVec2 portraitAt((std::min)(to - killer * 0.5f, left + width - killer), at.y);
                Portrait(by->champion, portraitAt, killer);
                ImGui::SetCursorScreenPos(portraitAt);
                // The kill itself, which a life's end can follow by a moment.
                const auto killedAt = [&] {
                    double moment = life.end;
                    for (const auto& kill : s.killLog)
                        if (kill.victim == p.id && kill.killer == by->id && kill.at <= life.end && life.end - kill.at < 5) moment = kill.at;
                    return moment;
                };
                ImGui::PushID(static_cast<int>(index));
                if (ImGui::InvisibleButton("##killer", {killer, killer}) && recorded) WatchDeath(s, killedAt(), by->id);
                if (ImGui::IsItemHovered()) {
                    if (recorded) {
                        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                        draw->AddRect({portraitAt.x - 1, portraitAt.y - 1}, {portraitAt.x + killer + 1, portraitAt.y + killer + 1}, UiColor::ScaleAlpha(Palette::Text, alpha), PortraitRounding(killer) + 1, 0, 1.5f);
                    }
                    const bool exports = recorded && ClipExport::Offered() && !ClipExport::Unavailable(s);
                    const std::string tooltip = "Killed by " + PlayerName(*by) + " at " + Duration(killedAt()) + (recorded ? "\nClick for the killcam." : "") + (exports ? "\nRight-click to save it as a clip." : "");
                    UiWidgets::Tooltip(tooltip.c_str());
                    if (exports && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) ExportDeath(s, killedAt(), by->id);
                }
                ImGui::PopID();
            }
        }

        // Shortens the name until the button's label fits.
        std::string WatchLabel(const Player& p, float room) {
            std::string name = PlayerName(p);
            const float padding = ImGui::GetFontSize() * 1.6f;
            while (!name.empty() && TextWidth("Watch as " + name + "...", true) + padding > room) {
                name.pop_back();
                while (!name.empty() && (static_cast<unsigned char>(name.back()) & 0xC0) == 0x80)
                    name.pop_back();
            }
            return name == PlayerName(p) ? "Watch as " + name : "Watch as " + name + "...";
        }

        // Report and Watch as, ending at `right`. Returns their left edge.
        float Actions(const Snapshot& s, const Player& p, float right, float y, float height, float room) {
            const float gap = Px(10);
            const float watchRoom = (std::min)(Px(230), room);
            const std::string label = WatchLabel(p, watchRoom);
            const float watchWidth = (std::min)(watchRoom, TextWidth(label, true) + ImGui::GetFontSize() * 1.6f);
            ImGui::SetCursorScreenPos({right - watchWidth, y});
            const bool recorded = ShowsWholeMatch(s);
            ImGui::BeginDisabled(!recorded);
            if (UiWidgets::Button(label.c_str(), {watchWidth, height}, UiWidgets::ButtonKind::Primary)) WatchAs(s, p.id);
            ImGui::EndDisabled();
            if (!recorded && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) UiWidgets::Tooltip("There is no recording to watch.");
            float left = right - watchWidth;
            if (const float report = ReportButton(p, left - gap, y, height)) left -= gap + report;
            return left;
        }

        // Everyone in the match to pick from, and what can be done with the one picked. Returns the height.
        float Switcher(const Snapshot& s, const Player& p, ImVec2 at, float width) {
            const float height = Px(30);
            const float button = ImGui::GetFrameHeight();
            const float actionsLeft = Actions(s, p, at.x + width, at.y + std::round((height - button) * 0.5f), button, width * 0.5f);
            const RosterHit roster = Roster(s, at, height, actionsLeft - Px(20), p.id);
            if (const Player* other = roster.hovered) {
                UiWidgets::Tooltip((PlayerName(*other) + "  (" + ChampionName(*other) + ")").c_str());
                if (roster.clicked) SelectPlayer(*other);
            }
            return height;
        }

        // Who they are with their figures in the page's first column, and beside it what they played with and their
        // lives, whose foot is level with the figures'. Returns the height.
        float Hero(const Snapshot& s, const Player& p, ImVec2 at, float width, const UiWidgets::Grid& grid) {
            const PlayerLoadout& loadout = LoadoutOf(s, p);
            const bool beside = grid.columns > 1;
            const float identHeight = Ident(s, p, at, grid.column);
            const ImVec2 rest = beside ? ImVec2(at.x + grid.column + grid.gap, at.y) : ImVec2(at.x, at.y + identHeight + Px(18));
            const float restWidth = at.x + width - rest.x;
            float height;
            if (grid.columns >= 4) {
                const float itemsX = at.x + (grid.column + grid.gap) * static_cast<float>(grid.columns - 1);
                height = Cards(loadout, rest, itemsX - grid.gap - rest.x);
                height = (std::max)(height, Items(loadout, {itemsX, rest.y}, grid.column, 2));
            } else {
                height = Cards(loadout, rest, restWidth) + Px(12);
                height += Items(loadout, {rest.x, rest.y + height}, restWidth, restWidth >= Px(520) ? 4 : 2);
            }
            height += Px(10);
            const float livesY = beside ? (std::max)(rest.y + height, at.y + identHeight - LivesHeight()) : rest.y + height;
            Lives(s, p, {rest.x, livesY}, restWidth);
            return livesY + LivesHeight() - at.y;
        }

        // The device the loadout holds in an equip slot, 0 for a slot it doesn't keep.
        int SlotDevice(const PlayerLoadout& loadout, int slot) {
            const auto held = std::find(LoadoutDeviceSlots.begin(), LoadoutDeviceSlots.end(), slot);
            return held == LoadoutDeviceSlots.end() ? 0 : loadout.devices[static_cast<std::size_t>(held - LoadoutDeviceSlots.begin())];
        }

        std::string SourceName(const SourceSlot& slot, int device) {
            const std::string_view game = LocalAnticheat::DeviceCatalogue::NameFor(device);
            return game.empty() ? slot.name : std::string(game);
        }

        // The ability's HUD icon, cut to the window the HUD shows it through, in a rim of its colour that ties it to its
        // part of a bar or ring. Without an icon, the colour alone.
        void AbilityIcon(int device, ImU32 color, ImVec2 at, float size) {
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            const ImVec2 end(at.x + size, at.y + size);
            const float rounding = Px(4);
            if (const HudArt::Picture icon = HudArt::DeviceIcon(device)) {
                // The HUD draws an icon 80 across and shows 3 to 75 of it.
                const ImVec2 uv0(icon.uv1.x * 3 / 80, icon.uv1.y * 3 / 80);
                const ImVec2 uv1(icon.uv1.x * 75 / 80, icon.uv1.y * 75 / 80);
                draw->AddImageRounded(icon.texture, at, end, uv0, uv1, UiColor::ScaleAlpha(IM_COL32_WHITE, alpha), rounding);
            } else {
                draw->AddRectFilled(at, end, UiColor::ScaleAlpha(color, alpha * 0.35f), rounding);
            }
            draw->AddRect(at, end, UiColor::ScaleAlpha(color, alpha), rounding, 0, Px(1.5f));
        }

        struct Source {
            std::string name;
            int device;
            double amount;
            double unsure;
            double couldAdd;
            ImU32 color;
            std::uint64_t uses = 0;
        };

        std::string ShareText(double amount, double total) {
            const double percent = 100.0 * amount / total;
            return percent > 0 && percent < 0.5 ? "<1%" : Percent(percent);
        }

        constexpr float RingLabelScale = 0.93f;

        // Clockwise from the top.
        ImVec2 Direction(float angle) {
            return {std::sin(angle), -std::cos(angle)};
        }

        // Turns the labels on from their parts' middles until each is `apart` from the next. They are few enough that
        // there is always room.
        void SpreadAngles(std::vector<float>& angles, float apart) {
            constexpr int Passes = 32;
            constexpr float Turn = IM_PI * 2;
            const std::size_t count = angles.size();
            if (count < 2) return;
            apart = (std::min)(apart, Turn / static_cast<float>(count));
            for (int pass = 0; pass < Passes; ++pass) {
                for (std::size_t index = 0; index < count; ++index) {
                    const bool last = index + 1 == count;
                    float& here = angles[index];
                    float& next = angles[last ? 0 : index + 1];
                    const float missing = apart - (next + (last ? Turn : 0.0f) - here);
                    if (missing <= 0) continue;
                    here -= missing * 0.5f;
                    next += missing * 0.5f;
                }
            }
        }

        // The total in the ring's middle, or the part pointed at.
        void RingMiddle(ImVec2 center, float room, double total, const Source* lit) {
            constexpr float AmountScale = 1.55f;
            constexpr float NoteScale = 0.88f;
            const float line = ImGui::GetTextLineHeight();
            const float left = center.x - room * 0.5f;
            const float top = std::round(center.y - line * (AmountScale + NoteScale) * 0.5f);
            CenterText(left, room, top, Number(lit ? lit->amount : total), Palette::Text, true, AmountScale);
            std::string note = "in hits";
            if (lit) {
                CenterText(left + room * 0.08f, room * 0.84f, top - line * NoteScale, lit->name, Palette::TextMuted, false, NoteScale);
                note = ShareText(lit->amount, total);
                if (lit->uses > 0) note += ", " + Counted(lit->uses, "use", "uses");
            }
            CenterText(left, room, top + line * AmountScale, note, Palette::TextMuted, false, NoteScale);
        }

        struct RingPlace {
            ImVec2 center;
            float outer = 0;
            std::vector<ImVec2> labels;
        };

        // The largest ring in `size` whose labels, each beside the middle of its part, still fit around it. Clear room
        // is left only on the sides that have labels.
        RingPlace PlaceRing(const std::vector<float>& middles, ImVec2 label, float labelGap, ImVec2 at, ImVec2 size) {
            constexpr float Step = 2;
            const float always = std::floor((std::min)(size.x * 0.5f - label.x, size.y * 0.5f - label.y) - labelGap);
            const float diagonal = std::sqrt(label.x * label.x + label.y * label.y);
            RingPlace place;
            for (place.outer = std::floor((std::min)(size.x, size.y) * 0.5f);; place.outer = (std::max)(always, place.outer - Step)) {
                std::vector<float> angles = middles;
                const float nearest = place.outer + labelGap + (std::min)(label.x, label.y) * 0.5f;
                SpreadAngles(angles, 2 * std::asin((std::min)(1.0f, diagonal / (2 * nearest))));

                float above = place.outer;
                float below = place.outer;
                float beside = place.outer;
                place.labels.clear();
                for (const float angle : angles) {
                    const ImVec2 toward = Direction(angle);
                    const float reach = place.outer + labelGap + std::fabs(toward.x) * label.x * 0.5f + std::fabs(toward.y) * label.y * 0.5f;
                    const ImVec2 middle(toward.x * reach, toward.y * reach);
                    above = (std::max)(above, label.y * 0.5f - middle.y);
                    below = (std::max)(below, label.y * 0.5f + middle.y);
                    beside = (std::max)(beside, label.x * 0.5f + std::fabs(middle.x));
                    place.labels.push_back(middle);
                }
                if (place.outer > always && (above + below > size.y || beside * 2 > size.x)) continue;

                place.center = {std::round(at.x + size.x * 0.5f), std::round(at.y + (size.y + above - below) * 0.5f)};
                return place;
            }
        }

        // The damage as one ring in `size`, a part for each ability with its icon and amount around it and its share on
        // it. Pointing at a part or its icon puts its numbers in the middle.
        void DamageRing(const std::vector<Source>& sources, double total, ImVec2 at, ImVec2 size) {
            auto* draw = ImGui::GetWindowDrawList();
            const float line = ImGui::GetTextLineHeight();
            const float icon = Px(28);
            const float thickness = Px(25);
            const float labelGap = Px(7);
            ImVec2 label(icon, icon + Px(2) + line * RingLabelScale);
            for (const Source& source : sources)
                label.x = (std::max)(label.x, TextWidth(source.device > 0 ? Number(source.amount) : source.name, true, RingLabelScale) + 2);

            std::vector<UiWidgets::RingShare> shares;
            std::vector<float> middles;
            double before = 0;
            for (const Source& source : sources) {
                shares.push_back({static_cast<float>(source.amount), source.color});
                middles.push_back(static_cast<float>((before + source.amount * 0.5) / total) * IM_PI * 2);
                before += source.amount;
            }
            const RingPlace place = PlaceRing(middles, label, labelGap, at, size);
            const ImVec2 center = place.center;
            const float outer = place.outer;
            const float radius = outer - thickness * 0.5f;
            const float middle = (outer - thickness) * 1.8f;
            if (sources.empty()) {
                draw->AddCircle(center, radius, UiColor::ScaleAlpha(Palette::Fill, ImGui::GetStyle().Alpha), 0, thickness);
                RingMiddle(center, middle, 0, nullptr);
                return;
            }

            // The icons first, as the ring's square reaches under the ones at its corners.
            int lit = -1;
            std::vector<ImVec2> corners;
            for (std::size_t index = 0; index < sources.size(); ++index) {
                corners.push_back({std::round(center.x + place.labels[index].x - label.x * 0.5f), std::round(center.y + place.labels[index].y - label.y * 0.5f)});
                ImGui::PushID(static_cast<int>(index));
                ImGui::SetCursorScreenPos(corners.back());
                ImGui::InvisibleButton("##ability", label);
                if (ImGui::IsItemHovered()) lit = static_cast<int>(index);
                ImGui::PopID();
            }
            ImGui::SetCursorScreenPos({center.x - outer, center.y - outer});
            ImGui::InvisibleButton("##ring", {outer * 2, outer * 2});
            const int count = static_cast<int>(shares.size());
            if (ImGui::IsItemHovered()) lit = UiWidgets::RingShareAt(ImGui::GetMousePos(), center, radius, thickness, shares.data(), count);

            // One share alone would show a seam where it meets itself.
            if (count == 1)
                draw->AddCircle(center, radius, UiColor::ScaleAlpha(shares.front().color, ImGui::GetStyle().Alpha), 0, thickness);
            else
                UiWidgets::DrawRingShares(draw, center, radius, thickness, shares.data(), count, lit);
            for (std::size_t index = 0; index < sources.size(); ++index) {
                const Source& source = sources[index];
                ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * (lit < 0 || lit == static_cast<int>(index) ? 1.0f : 0.35f));
                const ImVec2 corner = corners[index];
                float amountY = corner.y + icon + Px(2);
                if (source.device > 0) {
                    AbilityIcon(source.device, source.color, {std::round(corner.x + (label.x - icon) * 0.5f), corner.y}, icon);
                } else {
                    amountY = corner.y + label.y * 0.5f;
                    CenterText(corner.x, label.x, amountY - line * RingLabelScale, source.name, Palette::TextMuted, false, RingLabelScale);
                }
                CenterText(corner.x, label.x, amountY, Number(source.amount), Palette::Text, true, RingLabelScale);

                constexpr float ShareScale = 0.82f;
                const std::string share = ShareText(source.amount, total);
                const float shareWidth = TextWidth(share, true, ShareScale);
                if (shares[index].amount / static_cast<float>(total) * radius * IM_PI * 2 > shareWidth + Px(10)) {
                    const ImVec2 toward = Direction(middles[index]);
                    const ImVec2 on(center.x + toward.x * radius, center.y + toward.y * radius);
                    CenterText(on.x - shareWidth, shareWidth * 2, on.y - line * ShareScale * 0.5f, share, source.color == OtherSourceColor ? Palette::Text : Palette::WindowBg, true, ShareScale);
                }
                ImGui::PopStyleVar();
            }
            RingMiddle(center, middle, total, lit >= 0 ? &sources[static_cast<std::size_t>(lit)] : nullptr);
        }

        float UsesHeight() {
            return Px(22);
        }

        // Uses of each ability by its icon.
        void Uses(const PlayerLoadout& loadout, const Player& p, ImVec2 at, float width) {
            constexpr float Scale = 0.93f;
            const float line = ImGui::GetTextLineHeight();
            const float icon = UsesHeight();
            const float textGap = Px(5);
            const float textY = at.y + (icon - line * Scale) * 0.5f;
            const float labelWidth = TextWidth("Uses", false, Scale) + Px(10);
            float taken = labelWidth;
            float used = 0;
            for (const SourceSlot& slot : DamageSourceSlots) {
                const auto count = p.abilityUses[static_cast<std::size_t>(slot.slot)];
                if (count <= 0) continue;
                taken += icon + textGap + TextWidth(Number(static_cast<double>(count)), true, Scale) + 1;
                ++used;
            }
            const float gap = (std::min)(Px(16), (width - taken) / (std::max)(1.0f, used - 1));
            TextAt({at.x, textY}, labelWidth, "Uses", Palette::TextMuted, false, Scale);
            float x = at.x + labelWidth;
            for (const SourceSlot& slot : DamageSourceSlots) {
                const auto count = p.abilityUses[static_cast<std::size_t>(slot.slot)];
                if (count <= 0) continue;
                const int device = SlotDevice(loadout, slot.slot);
                const std::string text = Number(static_cast<double>(count));
                const float textWidth = TextWidth(text, true, Scale) + 1;
                AbilityIcon(device, slot.color, {x, at.y}, icon);
                TextAt({x + icon + textGap, textY}, textWidth, text, Palette::Text, true, Scale);
                HoverTooltip({x, at.y}, {icon + textGap + textWidth, icon}, SourceName(slot, device));
                x += icon + textGap + textWidth + gap;
            }
        }

        void DamagePart(const Snapshot& s, const Player& p, ImVec2 at, ImVec2 size) {
            const PlayerLoadout& loadout = LoadoutOf(s, p);
            std::vector<Source> sources;
            double named = 0;
            bool used = false;
            for (const SourceSlot& slot : DamageSourceSlots) {
                const auto index = static_cast<std::size_t>(slot.slot);
                const int device = SlotDevice(loadout, slot.slot);
                const double amount = p.damageByAbility[index];
                named += amount;
                used = used || p.abilityUses[index] > 0;
                if (amount > 0) sources.push_back({SourceName(slot, device), device, amount, 0, 0, slot.color, static_cast<std::uint64_t>(p.abilityUses[index])});
            }
            const double total = (std::max)(named, std::accumulate(p.damageByAbility.begin(), p.damageByAbility.end(), 0.0));
            // What is left over from adding up is rounding, not damage.
            if (total - named >= 0.5) sources.push_back({"Other", 0, total - named, 0, 0, OtherSourceColor});

            const float title = PartTitle(at, "Damage by ability", "The hits added up. The scoreboard counts some damage differently, so its number can be another.");
            const float foot = used ? UsesHeight() + Px(8) : 0.0f;
            DamageRing(sources, total, {at.x, at.y + title}, {size.x, size.y - title - foot});
            if (used) Uses(loadout, p, {at.x, at.y + size.y - UsesHeight()}, size.x);
        }

        // A bar split by source, and under it a row per source that starts below its part of the bar, as far as the row
        // fits. Healing's ranges fade the part of a source that could be another's, and show its share as a range.
        // Returns the height.
        float SourceBar(std::vector<Source> sources, double total, ImVec2 at, float width) {
            const float line = ImGui::GetTextLineHeight();
            std::erase_if(sources, [](const Source& source) { return source.amount <= 0; });
            if (total <= 0 || sources.empty()) {
                TextAt(at, width, "None", Palette::TextMuted, false, 0.93f);
                return line;
            }
            const auto share = [total](const Source& source) {
                const long low = std::lround(100.0 * (source.amount - source.unsure) / total);
                const long high = (std::min)(100L, std::lround(100.0 * (source.amount + source.couldAdd) / total));
                // A range narrower than 2 points reads as the single share.
                return high - low >= 2 ? std::to_string(low) + "-" + std::to_string(high) + "%" : ShareText(source.amount, total);
            };

            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            const float barHeight = Px(12);
            const float gap = 2;
            const float usable = width - gap * static_cast<float>(sources.size() - 1);
            float x = at.x;
            for (const Source& source : sources) {
                const float part = usable * static_cast<float>(source.amount / total);
                const float sure = part * static_cast<float>((source.amount - source.unsure) / source.amount);
                if (sure > 0) draw->AddRectFilled({x, at.y}, {x + sure, at.y + barHeight}, UiColor::ScaleAlpha(source.color, alpha), 2);
                if (sure < part) draw->AddRectFilled({x + sure, at.y}, {x + part, at.y + barHeight}, UiColor::ScaleAlpha(source.color, alpha * 0.4f), 2);
                x += part + gap;
            }

            const float icon = Px(22);
            const float rowHeight = Px(30);
            const float labelGap = Px(14);
            const float top = at.y + barHeight + Px(6);
            // Where each row of labels ends; a label takes the first row it fits in after the labels already there.
            std::vector<float> rowEnds;
            x = at.x;
            for (const Source& source : sources) {
                const std::string amount = Number(source.amount);
                const std::string shareText = share(source);
                const float amountWidth = TextWidth(amount, true, 0.96f) + 1;
                const float shareWidth = TextWidth(shareText, false, 0.96f) + 1;
                const float fixed = icon + Px(8) + amountWidth + Px(8) + shareWidth;
                // An ability is told by its icon; what has none (Other, passives, items) by its name.
                const bool named = source.device <= 0;
                const float nameWidth = named ? (std::min)(TextWidth(source.name, false, 0.96f) + 1 + Px(12), (std::max)(0.0f, width - fixed)) : 0.0f;
                const float left = (std::max)(at.x, (std::min)(x, at.x + width - fixed - nameWidth));
                auto row = std::find_if(rowEnds.begin(), rowEnds.end(), [&](float end) { return end + labelGap <= left; });
                if (row == rowEnds.end()) row = rowEnds.insert(rowEnds.end(), 0.0f);
                *row = left + fixed + nameWidth;
                const float centre = top + static_cast<float>(row - rowEnds.begin()) * rowHeight + rowHeight * 0.5f;
                const float textY = centre - line * 0.5f;
                AbilityIcon(source.device, source.color, {left, centre - icon * 0.5f}, icon);
                if (!named) HoverTooltip({left, centre - icon * 0.5f}, {fixed, icon}, source.name);
                float textX = left + icon + Px(8);
                if (named) TextAt({textX, textY}, nameWidth - Px(12), source.name, Palette::Text, false, 0.96f);
                textX += nameWidth;
                TextAt({textX, textY}, amountWidth, amount, Palette::Text, true, 0.96f);
                textX += amountWidth + Px(8);
                TextAt({textX, textY}, shareWidth, shareText, Palette::TextFaint, false, 0.96f);
                x += usable * static_cast<float>(source.amount / total) + gap;
            }
            return top + static_cast<float>(rowEnds.size()) * rowHeight - at.y;
        }

        bool HealsOthers(const Player& p) {
            return std::any_of(p.healingBySource.likeliest.begin(), p.healingBySource.likeliest.end(), [](double amount) { return amount > 0; });
        }

        constexpr const char* HealingHelp = "Healing on teammates, as the scoreboard counts it. The game doesn't say which ability a heal came from. Each heal is put to what the healer used just before it. Where two abilities fit a heal about as well, their shares show as ranges and the bar fades the part that could be either. Heals that fit none of them are Other.";

        // The healing by source and whom it went to, whose rows spread over a height that is left. Returns the height.
        float HealingPart(const Snapshot& s, const Player& p, ImVec2 at, float width, float height) {
            const auto& healing = p.healingBySource;
            const PlayerLoadout& loadout = LoadoutOf(s, p);
            std::vector<Source> sources;
            double named = 0;
            for (const SourceSlot& slot : HealingSourceSlots) {
                const auto index = static_cast<std::size_t>(slot.slot);
                const double amount = healing.likeliest[index];
                const int device = SlotDevice(loadout, slot.slot);
                sources.push_back({SourceName(slot, device), device, amount, (std::min)(healing.unsure[index], amount), healing.couldAdd[index], slot.color});
                named += amount;
            }
            const double total = (std::max)(named, p.healingDone - p.selfHealing);
            // Less than a hundredth left over is rounding, not a source.
            if (total - named > total * 0.01) sources.push_back({"Other", 0, total - named, 0, 0, OtherSourceColor});

            float y = at.y + PartTitle(at, "Healing", HealingHelp);
            y += SourceBar(std::move(sources), total, {at.x, y}, width);
            const auto recipients = Recipients(s, p);
            if (recipients.empty()) return y - at.y;

            y += Px(6);
            const float line = ImGui::GetTextLineHeight();
            const float rowHeight = std::clamp(std::floor((at.y + height - y) / static_cast<float>(recipients.size())), Px(28), Px(44));
            const float icon = Px(22);
            const float valueWidth = Px(52);
            float nameWidth = 0;
            for (const Recipient& recipient : recipients)
                nameWidth = (std::max)(nameWidth, TextWidth(PlayerName(*recipient.player), false, 0.96f) + 2);
            nameWidth = (std::min)(nameWidth, width * 0.4f);
            const double most = recipients.front().healing;
            for (const Recipient& recipient : recipients) {
                Hairline({at.x, y}, width);
                const float textY = y + (rowHeight - line) * 0.5f;
                Portrait(recipient.player->champion, {at.x, y + (rowHeight - icon) * 0.5f}, icon);
                TextAt({at.x + icon + Px(10), textY}, nameWidth, PlayerName(*recipient.player), Palette::Text, false, 0.96f);
                const float barX = at.x + icon + nameWidth + Px(22);
                Bar({barX, y + (rowHeight - Px(6)) * 0.5f}, at.x + width - valueWidth - Px(10) - barX, recipient.healing, most, Palette::TextMuted, Px(6));
                RightText(at.x + width, textY, Number(recipient.healing), Palette::Text, false, 0.96f);
                y += rowHeight;
            }
            return y - at.y;
        }

        struct AbilityPart {
            int device = 0;
            ImU32 color = OtherSourceColor;
            double damage = 0;
        };

        using AbilityParts = std::array<AbilityPart, DamageSourceSlots.size() + 1>;

        // One side of a pair's damage by the ability that dealt it, as Damage by ability splits it, with the source's
        // device in each slot: in DamageSourceSlots' order, the rest last.
        AbilityParts PartsOf(const Pair& pair, const PlayerLoadout& source) {
            AbilityParts parts{};
            AbilityPart& other = parts.back();
            other.damage = std::accumulate(pair.damageByAbility.begin(), pair.damageByAbility.end(), 0.0);
            for (std::size_t index = 0; index < DamageSourceSlots.size(); ++index) {
                const SourceSlot& slot = DamageSourceSlots[index];
                parts[index] = {SlotDevice(source, slot.slot), slot.color, pair.damageByAbility[static_cast<std::size_t>(slot.slot)]};
                other.damage -= parts[index].damage;
            }
            // What is left over from adding up is rounding, not damage.
            if (other.damage < 0.5) other.damage = 0;
            return parts;
        }

        double TotalOf(const AbilityParts& parts) {
            return std::accumulate(parts.begin(), parts.end(), 0.0, [](double total, const AbilityPart& part) { return total + part.damage; });
        }

        const AbilityPart& TopPart(const AbilityParts& parts) {
            return *std::max_element(parts.begin(), parts.end(), [](const AbilityPart& a, const AbilityPart& b) { return a.damage < b.damage; });
        }

        // One side's bar from the middle outward, a part per ability in slot order.
        void SplitBar(const AbilityParts& parts, float middle, float y, float length, float height, float rounding, bool toLeft) {
            const double total = TotalOf(parts);
            if (length <= 0 || total <= 0) return;
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            const auto outermost = std::find_if(parts.rbegin(), parts.rend(), [](const AbilityPart& part) { return part.damage > 0; });
            float from = 0;
            for (const AbilityPart& part : parts) {
                if (part.damage <= 0) continue;
                const float to = from + length * static_cast<float>(part.damage / total);
                const bool outer = &part == &*outermost;
                // A pixel's seam between parts.
                const float end = outer ? to : (std::max)(from, to - 1);
                const float left = toLeft ? middle - end : middle + from;
                const float right = toLeft ? middle - from : middle + end;
                const ImDrawFlags corners = outer ? (toLeft ? ImDrawFlags_RoundCornersLeft : ImDrawFlags_RoundCornersRight) : ImDrawFlags_RoundCornersNone;
                if (right > left) draw->AddRectFilled({left, y}, {right, y + height}, UiColor::ScaleAlpha(part.color, alpha * 0.9f), outer ? rounding : 0, corners);
                from = to;
            }
        }

        // An opponent's row, with both sides' damage by ability.
        struct Exchange {
            Matchup matchup;
            AbilityParts dealt;
            AbilityParts taken;
            // The lines the row opens into, one per slot either side hit with. None for a save with no recording.
            int lines = 0;
        };

        std::vector<Exchange> Exchanges(const Snapshot& s, const Player& p) {
            std::vector<Exchange> exchanges;
            const PlayerLoadout& own = LoadoutOf(s, p);
            for (const Matchup& matchup : Matchups(s, p)) {
                Exchange& exchange = exchanges.emplace_back(Exchange{matchup, PartsOf(matchup.dealt, own), PartsOf(matchup.taken, LoadoutOf(s, *matchup.opponent))});
                for (std::size_t index = 0; index < exchange.dealt.size(); ++index)
                    if (exchange.dealt[index].damage > 0 || exchange.taken[index].damage > 0) ++exchange.lines;
            }
            std::stable_sort(exchanges.begin(), exchanges.end(), [](const Exchange& a, const Exchange& b) { return a.matchup.opponent->id < b.matchup.opponent->id; });
            return exchanges;
        }

        // The table's columns on screen. Taken grows from the middle to the left and dealt to the right, on one scale,
        // each with its amount at its outer edge.
        struct ExchangeColumns {
            float left = 0;
            float portrait = 0;
            float name = 0;
            float nameWidth = 0;
            float takenRight = 0;
            float middle = 0;
            float gap = 0;
            float dealtRight = 0;
            float amountWidth = 0;
            float killsRight = 0;
            float hitRight = 0;
            // Each side's top ability at the tip of its bar.
            float tipIcon = 0;
            float tipGap = 0;

            float Span() const {
                return (std::max)(0.0f, middle - takenRight - gap - tipIcon - tipGap);
            }
        };

        constexpr float ExchangeScale = 0.96f;
        constexpr float ExchangeIcon = 22;
        constexpr float ArrowWidth = 12;

        ExchangeColumns ColumnsFor(const std::vector<Exchange>& exchanges, float left, float width) {
            ExchangeColumns columns;
            const float gap = Px(12);
            columns.left = left;
            columns.gap = Px(10);
            columns.portrait = left + Px(ArrowWidth) + Px(8);
            columns.name = columns.portrait + Px(ExchangeIcon) + Px(10);
            columns.amountWidth = TextWidth("Taken", true, 0.89f);
            bool byAbility = false;
            for (const Exchange& exchange : exchanges) {
                columns.nameWidth = (std::max)(columns.nameWidth, TextWidth(PlayerName(*exchange.matchup.opponent), false, ExchangeScale) + 2);
                columns.amountWidth = (std::max)({columns.amountWidth, TextWidth(Number(exchange.matchup.dealt.damage), true, ExchangeScale), TextWidth(Number(exchange.matchup.taken.damage), true, ExchangeScale)});
                byAbility = byAbility || exchange.lines > 0;
            }
            columns.nameWidth = std::clamp(columns.nameWidth, Px(90), width * 0.24f);
            columns.hitRight = left + width;
            columns.killsRight = columns.hitRight - Px(44) - gap;
            columns.dealtRight = columns.killsRight - Px(44) - gap;
            columns.takenRight = columns.name + columns.nameWidth + gap + columns.amountWidth;
            columns.middle = std::round((columns.takenRight - columns.amountWidth + columns.dealtRight - columns.gap) * 0.5f);
            columns.tipIcon = byAbility ? Px(22) : 0.0f;
            columns.tipGap = byAbility ? Px(8) : 0.0f;
            return columns;
        }

        // Where a row draws its bars, which an opening row's ability bars morph out of.
        struct RowBars {
            float y = 0;
            float height = 0;
            float taken = 0;
            float dealt = 0;
        };

        using PartSpans = std::array<ImVec2, std::tuple_size_v<AbilityParts>>;

        // Where each part of a side's bar starts and ends, as distances from the middle, laid out as SplitBar draws them.
        PartSpans SpansOf(const AbilityParts& parts, float length) {
            PartSpans spans{};
            const double total = TotalOf(parts);
            float from = 0;
            for (std::size_t index = 0; index < parts.size(); ++index) {
                const float to = total > 0 ? from + length * static_cast<float>(parts[index].damage / total) : from;
                spans[index] = {from, to};
                from = to;
            }
            return spans;
        }

        // An open row's abilities, mirrored about the bars' middle as the row's bars are: theirs on you to the left and
        // yours on them to the right, a line per slot either side hit with. Both icons stand by the middle, the bars run
        // outward on one scale, and the amounts line up under the row's own. As `progress` goes from 0 to 1, everything
        // comes down out of the row: each part of the row's bars slides and stretches into its line's bar, and every
        // icon grows out of the one at its side's bar tip into its line with its damage alongside.
        void AbilityLines(const ExchangeColumns& columns, const RowBars& bars, const Exchange& exchange, float top, float lineHeight, float progress) {
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            const float text = ImGui::GetTextLineHeight() * ExchangeScale;
            const float icon = Px(20);
            const float gap = Px(8);
            const float inner = Px(7);
            const float barHeight = Px(6);
            const float axis = columns.middle + columns.gap * 0.5f;
            const float barWidth = (std::max)(0.0f, axis - inner - icon - gap - gap - columns.takenRight);
            const float barsCentre = bars.y + bars.height * 0.5f;
            double largest = 0;
            for (std::size_t index = 0; index < exchange.dealt.size(); ++index)
                largest = (std::max)({largest, exchange.dealt[index].damage, exchange.taken[index].damage});
            // Numbers come once the bars are most of the way there.
            const float late = UiColor::Clamp01((progress - 0.55f) / 0.45f);
            // A moving bar or icon shows only once it has come clear of the row's bars and tip icons, which it would
            // otherwise double.
            const float rowReach = (std::max)(bars.height, columns.tipIcon) * 0.5f;
            const auto clear = [&](float y, float size) { return Math::Smoothstep((y - size * 0.5f - rowReach - barsCentre) / Px(10)); };

            const auto half = [&](const AbilityParts& parts, std::size_t index, const PartSpans& spans, bool toLeft, float centre) {
                const AbilityPart& part = parts[index];
                const float sign = toLeft ? -1.0f : 1.0f;
                const float rowStart = toLeft ? columns.middle : columns.middle + columns.gap;
                const float iconX = toLeft ? axis - inner - icon : axis + inner;
                const float barStart = toLeft ? iconX - gap : iconX + icon + gap;
                if (part.damage > 0) {
                    const float length = (std::min)(barWidth, (std::max)(barHeight, barWidth * static_cast<float>(part.damage / largest)));
                    const float innerEnd = ImLerp(rowStart + sign * spans[index].x, barStart, progress);
                    const float outerEnd = ImLerp(rowStart + sign * spans[index].y, barStart + sign * length, progress);
                    const float height = ImLerp(bars.height, barHeight, progress);
                    const float barCentre = ImLerp(barsCentre, centre, progress);
                    const float y = barCentre - height * 0.5f;
                    if (outerEnd != innerEnd) draw->AddRectFilled({(std::min)(innerEnd, outerEnd), y}, {(std::max)(innerEnd, outerEnd), y + height}, UiColor::ScaleAlpha(part.color, alpha * clear(barCentre, height)), (std::min)(3.0f, height * 0.5f));
                }

                // Every icon grows out of its side's tip icon, the top ability's. It grows no faster than the lines
                // spread apart, so no two overlap on the way.
                const bool hasTip = columns.tipIcon > 0 && TotalOf(parts) > 0;
                const float sideLength = toLeft ? bars.taken : bars.dealt;
                const ImVec2 from(rowStart + sign * (hasTip ? sideLength + columns.tipGap + columns.tipIcon * 0.5f : 0.0f), barsCentre);
                const ImVec2 at = ImLerp(from, ImVec2(iconX + icon * 0.5f, centre), progress);
                const float size = icon * progress;
                ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha * clear(at.y, size) * (part.damage > 0 ? 1.0f : 0.3f));
                AbilityIcon(part.device, part.color, {at.x - size * 0.5f, at.y - size * 0.5f}, size);
                ImGui::PopStyleVar();

                if (part.damage <= 0) return;
                ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha * late);
                RightText(toLeft ? columns.takenRight : columns.dealtRight, at.y - text * 0.5f, Number(part.damage), Palette::TextMuted, false, ExchangeScale);
                ImGui::PopStyleVar();
            };
            const PartSpans takenSpans = SpansOf(exchange.taken, bars.taken);
            const PartSpans dealtSpans = SpansOf(exchange.dealt, bars.dealt);
            float y = top;
            for (std::size_t index = 0; index < exchange.dealt.size(); ++index) {
                if (exchange.dealt[index].damage <= 0 && exchange.taken[index].damage <= 0) continue;
                const float centre = y + lineHeight * 0.5f;
                half(exchange.taken, index, takenSpans, true, centre);
                half(exchange.dealt, index, dealtSpans, false, centre);
                y += lineHeight;
            }
        }

        // A CSS cubic-bezier timing curve: how far along it is once `x` of the time has gone.
        float CubicBezier(float x1, float y1, float x2, float y2, float x) {
            const auto along = [](float a, float b, float t) {
                const float u = 1.0f - t;
                return 3.0f * u * u * t * a + 3.0f * u * t * t * b + t * t * t;
            };
            float low = 0.0f;
            float high = 1.0f;
            for (int step = 0; step < 20; ++step) {
                const float t = (low + high) * 0.5f;
                (along(x1, x2, t) < x ? low : high) = t;
            }
            return along(y1, y2, (low + high) * 0.5f);
        }

        struct Morph {
            float from = 0;
            float to = 0;
            double start = 0;
        };

        // Both ways it leaves at once and lands softly; closing takes less time.
        float MorphValue(const Morph& morph, double now) {
            // Turning back part of the way covers less ground, so it takes less time.
            const float seconds = (morph.to > morph.from ? 0.5f : 0.3f) * (0.4f + 0.6f * std::fabs(morph.to - morph.from));
            const float t = UiColor::Clamp01(static_cast<float>((now - morph.start) / seconds));
            if (t >= 1.0f) return morph.to;
            return morph.from + (morph.to - morph.from) * CubicBezier(0.05f, 0.7f, 0.1f, 1.0f, t);
        }

        // The opponent whose row is open onto its abilities. Until one is opened by hand, it is the one they traded the
        // most damage with; one closed by hand leaves every row shut.
        constexpr int MostTraded = 0;
        constexpr int NoOpponent = -1;
        int openOpponent = MostTraded;
        // Each row opening or closing, and whose opponents they are.
        std::unordered_map<int, Morph> morphs;
        int morphsOf = 0;

        int OpenRow(const std::vector<Exchange>& exchanges) {
            const auto opens = [](const Exchange& exchange) { return exchange.lines > 0; };
            const bool chosen = std::any_of(exchanges.begin(), exchanges.end(), [&](const Exchange& exchange) { return opens(exchange) && exchange.matchup.opponent->id == openOpponent; });
            if (openOpponent == NoOpponent || chosen) return openOpponent;
            const auto traded = [&](const Exchange& exchange) { return opens(exchange) ? exchange.matchup.dealt.damage + exchange.matchup.taken.damage : -1.0; };
            const auto most = std::max_element(exchanges.begin(), exchanges.end(), [&](const Exchange& a, const Exchange& b) { return traded(a) < traded(b); });
            return most == exchanges.end() || !opens(*most) ? NoOpponent : most->matchup.opponent->id;
        }

        // How far open a row is, from 0 to 1, on its way toward open or shut.
        float OpenProgress(int opponent, bool open) {
            const float target = open ? 1.0f : 0.0f;
            const double now = ImGui::GetTime();
            // Started a frame back, so the first frame already moves.
            const double start = now - OverlayMenuTheme::FrameDelta();
            auto found = morphs.find(opponent);
            if (found == morphs.end()) {
                if (!open) return 0.0f;
                found = morphs.emplace(opponent, Morph{0.0f, 1.0f, start}).first;
            }
            Morph& morph = found->second;
            if (morph.to != target) morph = {MorphValue(morph, now), target, start};
            const float progress = OverlayMenuTheme::ReduceMotion() ? target : MorphValue(morph, now);
            if (!open && progress <= 0.0f) {
                morphs.erase(found);
                return 0.0f;
            }
            return progress;
        }

        // Points at the row while it is shut and turns down as it opens.
        void DisclosureArrow(ImVec2 center, float progress, ImU32 color) {
            const float turn = (progress - 1) * IM_PI * 0.5f;
            const float cosine = std::cos(turn);
            const float sine = std::sin(turn);
            ImVec2 points[] = {{-Px(4.5f), -Px(2.5f)}, {0.0f, Px(2.5f)}, {Px(4.5f), -Px(2.5f)}};
            for (ImVec2& point : points)
                point = {center.x + point.x * cosine - point.y * sine, center.y + point.x * sine + point.y * cosine};
            ImGui::GetWindowDrawList()->AddPolyline(points, 3, UiColor::ScaleAlpha(color, ImGui::GetStyle().Alpha), ImDrawFlags_None, 1.6f);
        }

        // One side's bar in its row, with its top ability at the tip. Without a split, as for a save with no recording,
        // in its team's colour.
        void SideBar(const AbilityParts& parts, const ExchangeColumns& columns, const RowBars& bars, ImU32 teamColor, bool toLeft) {
            const float length = toLeft ? bars.taken : bars.dealt;
            const float start = toLeft ? columns.middle : columns.middle + columns.gap;
            if (TotalOf(parts) > 0) {
                SplitBar(parts, start, bars.y, length, bars.height, bars.height * 0.5f, toLeft);
                const AbilityPart& top = TopPart(parts);
                const float iconX = toLeft ? start - length - columns.tipGap - columns.tipIcon : start + length + columns.tipGap;
                AbilityIcon(top.device, top.color, {iconX, bars.y + (bars.height - columns.tipIcon) * 0.5f}, columns.tipIcon);
            } else if (length > 0) {
                const float left = toLeft ? start - length : start;
                ImGui::GetWindowDrawList()->AddRectFilled({left, bars.y}, {left + length, bars.y + bars.height}, UiColor::ScaleAlpha(teamColor, ImGui::GetStyle().Alpha * 0.8f), bars.height * 0.5f, toLeft ? ImDrawFlags_RoundCornersLeft : ImDrawFlags_RoundCornersRight);
            }
        }

        // How tall the table's rows are, and an open one's lines and the room they stand in the middle of. That room is
        // the same whichever row is open, so the table keeps its height as one closes and another opens.
        struct ExchangeHeights {
            float row = 0;
            float line = 0;
            float open = 0;
        };

        // `room` is the height for all of them, or zero for as tall as they like to be.
        ExchangeHeights HeightsFor(const std::vector<Exchange>& exchanges, float room) {
            const float rows = static_cast<float>(exchanges.size());
            const auto most = std::max_element(exchanges.begin(), exchanges.end(), [](const Exchange& a, const Exchange& b) { return a.lines < b.lines; });
            const float lines = static_cast<float>(most->lines);
            if (room <= 0) room = Px(34) * rows + Px(26) * lines + Px(8);
            ExchangeHeights heights;
            if (lines <= 0) {
                heights.row = std::clamp(std::floor(room / rows), Px(28), Px(44));
                return heights;
            }
            const float padding = Px(8);
            heights.line = std::clamp(std::floor((room - padding - Px(32) * rows) / lines), Px(23), Px(28));
            heights.row = std::clamp(std::floor((room - padding - heights.line * lines) / rows), Px(28), Px(44));
            heights.open = std::clamp(room - heights.row * rows, heights.line * lines + padding, heights.line * lines + Px(28));
            return heights;
        }

        // An opponent's own line in the table. Returns where its bars are, for its abilities to come out of.
        RowBars ExchangeRow(const Snapshot& s, const Player& p, const Exchange& exchange, const ExchangeColumns& columns, ImVec2 at, ImVec2 size, double largest, float progress) {
            const Matchup& row = exchange.matchup;
            const Player& other = *row.opponent;
            const bool hovered = TableRow(at, size);
            const float centre = at.y + size.y * 0.5f;
            const float textY = centre - ImGui::GetTextLineHeight() * ExchangeScale * 0.5f;
            const float icon = Px(ExchangeIcon);
            if (exchange.lines > 0) DisclosureArrow({at.x + Px(ArrowWidth) * 0.5f, centre}, progress, hovered || progress > 0 ? Palette::Text : Palette::TextMuted);
            Portrait(other.champion, {columns.portrait, std::round(centre - icon * 0.5f)}, icon);
            TextAt({columns.name, textY}, columns.nameWidth, PlayerName(other), Palette::Text, false, ExchangeScale);
            RightText(columns.takenRight, textY, Number(row.taken.damage), row.taken.damage > 0 ? Palette::Text : Palette::TextFaint, true, ExchangeScale);
            RightText(columns.dealtRight, textY, Number(row.dealt.damage), row.dealt.damage > 0 ? Palette::Text : Palette::TextFaint, true, ExchangeScale);

            const float barHeight = Px(8);
            const float span = columns.Span();
            const RowBars bars{std::round(centre - barHeight * 0.5f), barHeight, span * static_cast<float>(row.taken.damage / largest), span * static_cast<float>(row.dealt.damage / largest)};
            SideBar(exchange.taken, columns, bars, TeamColor(s, other), true);
            SideBar(exchange.dealt, columns, bars, TeamColor(s, p), false);

            RightText(columns.killsRight, textY, std::to_string(row.dealt.kills) + " : " + std::to_string(row.taken.kills), Palette::Text, false, ExchangeScale);
            // A projectile hit rate only exists in total, not per opponent.
            const bool hasRate = !p.ProjectileWeapon() && row.dealt.aim.shots >= 10;
            RightText(columns.hitRight, textY, hasRate ? Rate(row.dealt.aim.hits, row.dealt.aim.shots) : "-", hasRate ? Palette::Text : Palette::TextFaint, false, ExchangeScale);
            return bars;
        }

        // What each opponent did to them and they to each opponent. Returns the height.
        float OpponentsPart(const Snapshot& s, const Player& p, ImVec2 at, float width, float height) {
            constexpr float HeaderScale = 0.89f;
            const auto exchanges = Exchanges(s, p);
            const float title = PartTitle(at, "Against each opponent");
            float y = at.y + title;
            if (exchanges.empty()) {
                TextAt({at.x, y}, width, "No opponents recorded yet.", Palette::TextMuted, false, 0.93f);
                return title + ImGui::GetTextLineHeight();
            }

            const ExchangeColumns columns = ColumnsFor(exchanges, at.x, width);
            RightText(columns.takenRight, at.y, "Taken", Palette::TextMuted, true, HeaderScale);
            RightText(columns.dealtRight, at.y, "Dealt", Palette::TextMuted, true, HeaderScale);
            RightText(columns.killsRight, at.y, "Kills", Palette::TextMuted, true, HeaderScale);
            RightText(columns.hitRight, at.y, "Hit", Palette::TextMuted, true, HeaderScale);

            const ExchangeHeights heights = HeightsFor(exchanges, height - title);
            double largest = 1;
            for (const Exchange& exchange : exchanges)
                largest = (std::max)({largest, exchange.matchup.dealt.damage, exchange.matchup.taken.damage});

            const int open = OpenRow(exchanges);
            // Another player's rows come as they stand.
            if (std::exchange(morphsOf, p.id) != p.id) {
                morphs.clear();
                if (open != NoOpponent) morphs[open] = {1.0f, 1.0f, 0.0};
            }

            auto* draw = ImGui::GetWindowDrawList();
            int clicked = MostTraded;
            for (const Exchange& exchange : exchanges) {
                const int id = exchange.matchup.opponent->id;
                const bool opens = exchange.lines > 0;
                const float progress = opens ? OpenProgress(id, id == open) : 0.0f;
                if (opens) {
                    ImGui::PushID(id);
                    ImGui::SetCursorScreenPos({at.x, y});
                    if (ImGui::InvisibleButton("##abilities", {width, heights.row})) clicked = id;
                    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    ImGui::PopID();
                }
                const RowBars bars = ExchangeRow(s, p, exchange, columns, {at.x, y}, {width, heights.row}, largest, progress);
                const float rowTop = y;
                y += heights.row;
                if (progress <= 0) continue;

                const float linesTop = y + (heights.open - heights.line * static_cast<float>(exchange.lines)) * 0.5f;
                draw->PushClipRect({at.x, rowTop}, {at.x + width, y + heights.open * progress}, true);
                AbilityLines(columns, bars, exchange, linesTop, heights.line, progress);
                draw->PopClipRect();
                y += heights.open * progress;
            }
            if (clicked != MostTraded) {
                openOpponent = clicked == open ? NoOpponent : clicked;
                UiFeedback::Play(UiFeedback::Sound::Click);
            }
            return y - at.y;
        }

        // Your own measures while alone in the shooting range. Returns the height.
        float CalibrationPart(const Snapshot& s, const Player& local, ImVec2 at, float width) {
            const auto& c = s.calibration;
            if (tripSession != s.session || local.horizontalDistance < tripBase) {
                tripSession = s.session;
                tripBase = local.horizontalDistance;
            }

            constexpr const char* Reset = "Reset trip";
            ImGui::SetCursorScreenPos(at);
            UiWidgets::BeginRegion(at, width);
            UiWidgets::TitleLine("Calibration", UiWidgets::SmallButtonWidth(Reset));
            if (UiWidgets::SmallButton(Reset)) tripBase = local.horizontalDistance;
            UiWidgets::EndRegion();
            char scale[32];
            std::snprintf(scale, sizeof(scale), "%.1f units", 1.0 / MetresPerUnit);
            const Figure figures[] = {
                {scale, "One metre"}, {Units(c.collisionHeight), "Height"}, {Units(c.eyeHeight), "Eye height"}, {Units(c.collisionRadius * 2), "Width"}, {Units(c.lastJump), "Last jump"}, {Speed(c.groundSpeed), "Run speed"}, {Speed(c.speed), "Speed now"}, {Units(local.horizontalDistance - tripBase), "Trip, horizontal"},
            };
            constexpr int Count = static_cast<int>(std::size(figures));
            const int perRow = width >= Px(900) ? Count : Count / 2;
            const float column = width / static_cast<float>(perRow);
            const float rowStep = FigureHeight() + Px(9);
            const float top = at.y + UiWidgets::TitleLineHeight() + Px(6);
            for (int index = 0; index < Count; ++index)
                FigureCell(figures[index], {at.x + column * static_cast<float>(index % perRow), top + rowStep * static_cast<float>(index / perRow)}, column - Px(6));
            return top + rowStep * static_cast<float>((Count + perRow - 1) / perRow) - Px(9) - at.y;
        }

    } // namespace

    void PlayersPage(const Snapshot& s) {
        const Player& p = KnownPlayer(s, selected);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        const float gap = Px(20);
        const UiWidgets::Grid grid = UiWidgets::PageGrid();
        const float foot = at.y + UiWidgets::PageRoom();
        const auto columnAt = [&](int column) { return at.x + (grid.column + grid.gap) * static_cast<float>(column); };
        float y = at.y + Switcher(s, p, at, width) + Px(14);
        y += Hero(s, p, {at.x, y}, width, grid) + gap;

        // The ring in the first column, the opponents beside it as far as healing, which takes the fourth. In a
        // narrower menu they come one under the other, the ring still beside one of them.
        const bool healing = HealsOthers(p);
        const bool healingBeside = healing && (grid.columns == 2 || grid.columns >= 4);
        const bool opponentsBeside = grid.columns >= 3;
        const bool calibrates = p.local && !archived && s.practice && s.calibration.valid;
        const float height = (std::max)(foot - y, Px(285));
        DamagePart(s, p, {at.x, y}, {healingBeside || opponentsBeside ? grid.column : width, height});
        float bottom = y + height;
        if (healingBeside) bottom = (std::max)(bottom, y + HealingPart(s, p, {columnAt(grid.columns - 1), y}, grid.column, height));
        if (opponentsBeside) bottom = (std::max)(bottom, y + OpponentsPart(s, p, {columnAt(1), y}, grid.Span(grid.columns - (healingBeside ? 2 : 1)), height));
        y = bottom;
        if (healing && !healingBeside) {
            y += gap;
            y += HealingPart(s, p, {at.x, y}, width, 0);
        }
        if (!opponentsBeside) {
            y += gap;
            y += OpponentsPart(s, p, {at.x, y}, width, 0);
        }
        if (calibrates) {
            y += gap;
            y += CalibrationPart(s, p, {at.x, y}, width);
        }
        ImGui::SetCursorScreenPos(at);
        ImGui::Dummy({width, y - at.y});
    }

} // namespace MatchLedger::Ui::Detail
