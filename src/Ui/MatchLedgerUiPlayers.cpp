#include "Ui/MatchLedgerUiClipExport.h"
#include "Ui/MatchLedgerUiCommon.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <numeric>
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

    namespace {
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

        // The line under the champion: how you did with or against them before, or against your own usual.
        std::pair<std::string, ImU32> HistoryLine(const Snapshot& s, const Player& p) {
            if (p.local) return {VersusAverage(s, p), Palette::TextMuted};
            const auto* person = KnownPlayer(p);
            if (!person) return {};
            const auto flagged = FlaggedBefore(*person);
            if (!flagged.empty()) return {flagged, Palette::Warning};
            return {KnownPlayerText(*person), Palette::TextMuted};
        }

        constexpr float IdentPortrait = 52;
        constexpr float FigureValueScale = 1.15f;
        constexpr float FigureLabelScale = 0.82f;

        float FigureRowHeight() {
            const float line = ImGui::GetTextLineHeight();
            return line * FigureValueScale + line * FigureLabelScale + Px(6);
        }

        float IdentHeight() {
            return Px(IdentPortrait) + Px(12) + FigureRowHeight() * 3 - Px(6);
        }

        // Portrait with the name and the line about them beside it, then the nine figures in three columns.
        void Ident(const Snapshot& s, const Player& p, ImVec2 at, float width) {
            const float portrait = Px(IdentPortrait);
            const float line = ImGui::GetTextLineHeight();
            TeamPortrait(s, p, at, portrait);
            const float textX = at.x + portrait + Px(12);
            const float textWidth = at.x + width - textX;
            const auto [note, noteColor] = HistoryLine(s, p);
            if (note.empty()) {
                WhoCell(p, {textX, at.y}, textWidth, portrait, 1.45f);
            } else {
                const float nameHeight = line * 1.45f;
                const float top = at.y + (portrait - nameHeight - Px(3) - line * 0.85f) * 0.5f;
                WhoCell(p, {textX, top}, textWidth, nameHeight, 1.45f);
                const float noteY = top + nameHeight + Px(3);
                TextAt({textX, noteY}, textWidth, note, noteColor, false, 0.85f);
                if (TextWidth(note, false, 0.85f) > textWidth) HoverTooltip({textX, noteY}, {textWidth, line}, note);
            }

            const auto figures = Figures(s, p);
            const float column = width / 3;
            const float rowHeight = FigureRowHeight();
            const float y = at.y + portrait + Px(12);
            for (std::size_t index = 0; index < figures.size(); ++index) {
                const Figure& figure = figures[index];
                const ImVec2 cell(at.x + column * static_cast<float>(index % 3), y + rowHeight * static_cast<float>(index / 3));
                const bool missing = figure.value == "--";
                TextAt(cell, column - Px(6), missing ? "-" : figure.value, missing ? Palette::TextFaint : Palette::Text, true, FigureValueScale);
                TextAt({cell.x, cell.y + line * FigureValueScale}, column - Px(6), figure.label, Palette::TextMuted, false, FigureLabelScale);
                if (figure.help) HoverTooltip(cell, {column, rowHeight - Px(6)}, figure.help);
            }
        }

        struct CardSizes {
            float talent = 0;
            float talentColumn = 0;
            float card = 0;
            float cardHeight = 0;
            float gap = 0;
            float width = 0;
        };

        constexpr float CardNameScale = 0.86f;

        CardSizes CardSizesFor(float room) {
            CardSizes sizes;
            sizes.gap = Px(10);
            sizes.talentColumn = Px(80);
            const float card = (room - sizes.talentColumn - sizes.gap * 5) / 5;
            sizes.card = std::clamp(std::floor(card), Px(52), Px(72));
            sizes.cardHeight = std::round(sizes.card * 84.0f / 110.0f);
            sizes.talent = sizes.cardHeight;
            sizes.width = sizes.talentColumn + (sizes.card + sizes.gap) * 5;
            return sizes;
        }

        float CardsHeight(const CardSizes& sizes) {
            return sizes.cardHeight + Px(6) + ImGui::GetTextLineHeight() * CardNameScale;
        }

        // The talent and the five cards, each with its level on the art and its name under it.
        void Cards(const PlayerLoadout& loadout, ImVec2 at, const CardSizes& sizes) {
            const float line = ImGui::GetTextLineHeight();
            const float nameY = at.y + sizes.cardHeight + Px(6);
            const float talentX = at.x + (sizes.talentColumn - sizes.talent) * 0.5f;
            if (loadout.talent > 0) {
                LoadoutArt(loadout.talent, {talentX, at.y}, {sizes.talent, sizes.talent}, sizes.talent * 0.5f);
                CenterText(at.x, sizes.talentColumn, nameY, LoadoutName(loadout.talent), Palette::Text, true, CardNameScale);
                LoadoutHover(loadout.talent, 1, {at.x, at.y}, {sizes.talentColumn, nameY + line - at.y});
            } else {
                ImGui::GetWindowDrawList()->AddCircleFilled({talentX + sizes.talent * 0.5f, at.y + sizes.talent * 0.5f}, sizes.talent * 0.5f, UiColor::ScaleAlpha(Palette::Fill, ImGui::GetStyle().Alpha * 0.5f));
                CenterText(at.x, sizes.talentColumn, nameY, loadout.recorded ? "No talent" : "Not recorded", Palette::TextFaint, false, CardNameScale);
            }

            // A long name may run into the gap after its card, as the next name starts at its own card.
            float x = at.x + sizes.talentColumn + sizes.gap;
            for (std::size_t slot = 0; slot < loadout.cards.size(); ++slot) {
                const int card = loadout.cards[slot];
                LoadoutTile(card, loadout.cardLevels[slot], {x, at.y}, {sizes.card, sizes.cardHeight}, Px(6));
                if (card > 0) {
                    TextAt({x, nameY}, sizes.card + sizes.gap - Px(4), LoadoutName(card), Palette::TextMuted, false, CardNameScale);
                    LoadoutHover(card, loadout.cardLevels[slot], {x, at.y}, {sizes.card, nameY + line - at.y});
                }
                x += sizes.card + sizes.gap;
            }
        }

        float ItemRowHeight() {
            const float line = ImGui::GetTextLineHeight();
            return (std::max)(Px(36), line * 0.93f + Px(3) + line * 0.85f);
        }

        float ItemsHeight(const PlayerLoadout& loadout, int columns) {
            if (loadout.items.empty()) return ImGui::GetTextLineHeight();
            const int rows = (static_cast<int>(loadout.items.size()) + columns - 1) / columns;
            return static_cast<float>(rows) * (ItemRowHeight() + Px(8)) - Px(8);
        }

        // The items held at the end, each one's level on its icon and the times it reached each level under its name, in
        // `columns` of `width` each.
        void Items(const PlayerLoadout& loadout, ImVec2 at, float width, int columns, float columnGap) {
            const float line = ImGui::GetTextLineHeight();
            if (loadout.items.empty()) {
                TextAt(at, width, loadout.recorded ? "No items bought" : "", Palette::TextMuted, false, 0.93f);
                return;
            }
            const float icon = Px(36);
            const float rowStep = ItemRowHeight() + Px(8);
            for (std::size_t slot = 0; slot < loadout.items.size(); ++slot) {
                const ItemBought& bought = loadout.items[slot];
                const float x = at.x + static_cast<float>(slot % columns) * (width + columnGap);
                const float y = at.y + static_cast<float>(slot / columns) * rowStep;
                std::string times;
                for (const double reached : bought.reached)
                    if (reached >= 0) times += (times.empty() ? "" : "  ") + Duration(reached);
                LoadoutTile(bought.item, bought.level, {x, y}, {icon, icon}, Px(6));
                const float textX = x + icon + Px(10);
                const float textTop = y + (icon - line * 0.93f - Px(3) - line * 0.85f) * 0.5f;
                TextAt({textX, textTop}, x + width - textX, LoadoutName(bought.item), Palette::Text, true, 0.93f);
                TextAt({textX, textTop + line * 0.93f + Px(3)}, x + width - textX, times, Palette::TextMuted, false, 0.85f);
                LoadoutHover(bought.item, bought.level, {x, y}, {width, icon});
            }
        }

        // The lives strip is as tall as a button and the killers' portraits over it.
        float LivesHeight() {
            return ImGui::GetFrameHeight() + Px(16);
        }

        // Each life as a bar at its time in the match with its kills, and who ended it, after the label. Its bar is
        // level with the middle of a button at the strip's foot.
        void Lives(const Snapshot& s, const Player& p, ImVec2 at, float fullWidth) {
            const float line = ImGui::GetTextLineHeight();
            const float barHeight = Px(14);
            const float barCenter = at.y + LivesHeight() - ImGui::GetFrameHeight() * 0.5f;
            const float barY = barCenter - barHeight * 0.5f;
            const float labelWidth = TextWidth("Lives", true, 0.89f) + Px(14);
            PanelLabel({at.x, barCenter - line * 0.89f * 0.5f}, "Lives");
            if (p.lives.empty() || s.seconds <= 0) return;
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            const float killer = Px(18);
            const bool recorded = ShowsWholeMatch(s);
            const float left = at.x + labelWidth;
            const float width = fullWidth - labelWidth;
            const auto xOf = [&](double seconds) { return left + width * static_cast<float>(std::clamp(seconds / s.seconds, 0.0, 1.0)); };
            const ImVec2 cursor = ImGui::GetCursorScreenPos();
            for (std::size_t index = 0; index < p.lives.size(); ++index) {
                const auto& life = p.lives[index];
                const float from = xOf(life.start);
                const float to = (std::max)(from + Px(3), xOf(life.end));
                draw->AddRectFilled({from, barY}, {to, barY + barHeight}, UiColor::ScaleAlpha(Palette::Raised, alpha), Px(3));
                const std::string kills = Counted(static_cast<std::uint64_t>(life.kills), "kill", "kills");
                if (life.kills > 0 && to - from > TextWidth(kills, true, 0.78f) + Px(10)) TextAt({from + Px(5), barY + (barHeight - ImGui::GetTextLineHeight() * 0.78f) * 0.5f}, to - from - Px(5), kills, Palette::Text, true, 0.78f);
                HoverTooltip({from, barY}, {to - from, barHeight}, "Life " + std::to_string(index + 1) + ", " + Duration(life.start) + " to " + Duration(life.end) + ", " + kills);

                const bool died = life.end < s.seconds - 2;
                if (!died) continue;
                draw->AddRectFilled({to - Px(1), barY - Px(3)}, {to + Px(1), barY + barHeight + Px(2)}, UiColor::ScaleAlpha(Palette::Danger, alpha), 1);
                if (const Player* by = PlayerById(s, life.killer)) {
                    const ImVec2 portraitAt(to - killer * 0.5f, barY - Px(4) - killer);
                    Portrait(by->champion, portraitAt, killer);
                    ImGui::SetCursorScreenPos(portraitAt);
                    // The kill itself, which a life's end can follow by a moment.
                    const auto killedAt = [&] {
                        double at = life.end;
                        for (const auto& kill : s.killLog)
                            if (kill.victim == p.id && kill.killer == by->id && kill.at <= life.end && life.end - kill.at < 5) at = kill.at;
                        return at;
                    };
                    ImGui::PushID(static_cast<int>(index));
                    if (ImGui::InvisibleButton("##killer", {killer, killer}) && recorded) WatchDeath(s, killedAt(), by->id);
                    if (ImGui::IsItemHovered()) {
                        if (recorded) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                        const bool exports = recorded && ClipExport::Offered() && !ClipExport::Unavailable(s);
                        const std::string tooltip = "Killed by " + PlayerName(*by) + " at " + Duration(killedAt()) + (recorded ? "\nClick for the killcam." : "") + (exports ? "\nRight-click to save it as a clip." : "");
                        UiWidgets::Tooltip(tooltip.c_str());
                        if (exports && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) ExportDeath(s, killedAt(), by->id);
                    }
                    ImGui::PopID();
                }
            }
            ImGui::SetCursorScreenPos(cursor);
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
        float Actions(const Snapshot& s, const Player& p, float right, float y, float room) {
            const float frame = ImGui::GetFrameHeight();
            const float gap = Px(10);
            const float watchRoom = (std::min)(Px(230), room);
            const std::string label = WatchLabel(p, watchRoom);
            const float watchWidth = (std::min)(watchRoom, TextWidth(label, true) + ImGui::GetFontSize() * 1.6f);
            const bool recorded = ShowsWholeMatch(s);
            ImGui::SetCursorScreenPos({right - watchWidth, y});
            ImGui::BeginDisabled(!recorded);
            if (UiWidgets::Button(label.c_str(), {watchWidth, frame}, UiWidgets::ButtonKind::Primary)) WatchAs(s, p.id);
            ImGui::EndDisabled();
            if (!recorded && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) UiWidgets::Tooltip("There is no recording to watch.");
            float left = right - watchWidth;
            if (const float report = ReportButton(p, left - gap, y, frame)) left -= gap + report;
            return left;
        }

        float Hero(const Snapshot& s, const Player& p, float width) {
            const auto at = ImGui::GetCursorScreenPos();
            const float padX = Px(18);
            const float padTop = Px(16);
            const float padBottom = Px(14);
            const float columnGap = Px(28);
            const float rowGap = Px(10);
            const float inner = width - padX * 2;
            const float identWidth = Px(268);
            const float itemsWidth = Px(150);
            const float itemGap = Px(16);
            const float barHeight = ImGui::GetFrameHeight();
            const float barGap = Px(14);
            const PlayerLoadout& loadout = LoadoutOf(s, p);
            // Along the top, everyone in the match to pick from and the buttons, as on Replay's card. The items stand
            // at the right edge in two columns, so they are no taller than the cards; as the menu narrows in one, then
            // under the cards, then the cards, items and lives go under the figures.
            const float smallest = CardSizesFor(0).width;
            const bool stacked = inner - identWidth - columnGap < smallest;
            const float beside = stacked ? inner : inner - identWidth - columnGap;
            const auto itemsBlock = [&](int columns) { return itemsWidth * static_cast<float>(columns) + itemGap * static_cast<float>(columns - 1); };
            int itemColumns = 0;
            for (const int columns : {2, 1}) {
                if (stacked || beside - itemsBlock(columns) - columnGap < smallest) continue;
                itemColumns = columns;
                break;
            }
            const bool itemsBeside = itemColumns > 0;
            const float cardsRoom = itemsBeside ? beside - itemsBlock(itemColumns) - columnGap : beside;
            const CardSizes sizes = CardSizesFor(cardsRoom);
            if (!itemsBeside) itemColumns = (std::max)(1, static_cast<int>((beside + itemGap) / (itemsWidth + itemGap)));

            // Measured first, so the box is drawn under everything.
            const float cardsHeight = CardsHeight(sizes);
            const float itemsHeight = ItemsHeight(loadout, itemColumns);
            const float loadoutHeight = itemsBeside ? (std::max)({cardsHeight, itemsHeight, ImGui::GetFrameHeight()}) : cardsHeight + rowGap + itemsHeight;
            const float livesHeight = LivesHeight();
            const float identHeight = IdentHeight();
            const float besideHeight = loadoutHeight + rowGap + livesHeight;
            const float height = padTop + barHeight + barGap + (stacked ? identHeight + rowGap + besideHeight : (std::max)(identHeight, besideHeight)) + padBottom;
            PanelBox(at, {width, height});

            const float left = at.x + padX;
            const float actionsLeft = Actions(s, p, left + inner, at.y + padTop, inner * 0.5f);
            const RosterHit roster = Roster(s, {left, at.y + padTop}, barHeight, actionsLeft - columnGap, p.id);
            if (const Player* other = roster.hovered) {
                UiWidgets::Tooltip((PlayerName(*other) + "  (" + ChampionName(*other) + ")").c_str());
                if (roster.clicked) SelectPlayer(*other);
            }

            const float top = at.y + padTop + barHeight + barGap;
            Ident(s, p, {left, top}, identWidth);
            const float cardsX = stacked ? left : left + identWidth + columnGap;
            const float cardsY = stacked ? top + identHeight + rowGap : top;
            Cards(loadout, {cardsX, cardsY}, sizes);
            const float itemsX = itemsBeside ? left + inner - itemsBlock(itemColumns) : cardsX;
            Items(loadout, {itemsX, itemsBeside ? cardsY : cardsY + cardsHeight + rowGap}, itemsWidth, itemColumns, itemGap);
            Lives(s, p, {cardsX, at.y + height - padBottom - livesHeight}, left + inner - cardsX);
            ImGui::SetCursorScreenPos({at.x, at.y + height});
            return height;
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
                constexpr float From = 3.0f / 80, To = 75.0f / 80;
                draw->AddImageRounded(icon.texture, at, end, {From, From}, {To, To}, UiColor::ScaleAlpha(IM_COL32_WHITE, alpha), rounding);
            } else {
                draw->AddRectFilled(at, end, UiColor::ScaleAlpha(color, alpha * 0.35f), rounding);
            }
            draw->AddRect(at, end, UiColor::ScaleAlpha(color, alpha), rounding, 0, Px(1.5f));
        }

        struct Source {
            std::string name;
            int device = 0;
            ImU32 color = OtherSourceColor;
            double amount = 0;
            double unsure = 0;
            double couldAdd = 0;
            std::uint64_t uses = 0;
        };

        std::string ShareText(const Source& source, double total) {
            if (source.amount <= 0) return "-";
            const long low = std::lround(100.0 * (source.amount - source.unsure) / total);
            const long high = (std::min)(100L, std::lround(100.0 * (source.amount + source.couldAdd) / total));
            // A range narrower than 2 points reads as the single share.
            if (high - low >= 2) return std::to_string(low) + "-" + std::to_string(high) + "%";
            return high < 1 ? "<1%" : Percent(100.0 * source.amount / total);
        }

        // What a ring's middle shows: an ability with its share and its name.
        void RingMiddle(const Source& source, double total, ImVec2 center, float width) {
            constexpr float ShareScale = 1.3f;
            constexpr float NameScale = 0.86f;
            const float line = ImGui::GetTextLineHeight();
            const float icon = source.device > 0 ? Px(28) : 0.0f;
            const float gap = source.device > 0 ? Px(4) : 0.0f;
            float y = std::round(center.y - (icon + gap + line * (ShareScale + NameScale)) * 0.5f);
            if (source.device > 0) AbilityIcon(source.device, source.color, {std::round(center.x - icon * 0.5f), y}, icon);
            y += icon + gap;
            CenterText(center.x - width * 0.5f, width, y, ShareText(source, total), Palette::Text, true, ShareScale);
            CenterText(center.x - width * 0.45f, width * 0.9f, y + line * ShareScale, source.name, Palette::TextMuted, false, NameScale);
        }

        // The sources as a ring split by how much each did, and beside it, or under it in a narrow panel, each one's
        // numbers after its icon and name. The ring's middle tells the largest, or the one pointed at. Healing's ranges
        // fade the part of a source that could be another's, and show its share as a range.
        void SourceRing(std::vector<Source> sources, double total, float width) {
            std::erase_if(sources, [](const Source& source) { return source.amount <= 0 && source.uses == 0; });
            const auto at = ImGui::GetCursorScreenPos();
            const float line = ImGui::GetTextLineHeight();
            if (sources.empty()) {
                TextAt(at, width, "None", Palette::TextMuted, false, 0.93f);
                ImGui::Dummy({width, line});
                return;
            }

            constexpr float TextScale = 0.96f;
            constexpr float HeaderScale = 0.89f;
            constexpr const char* UsesTitle = "Uses";
            const bool counted = std::any_of(sources.begin(), sources.end(), [](const Source& source) { return source.uses > 0; });
            const float nameGap = Px(8);
            float longestName = 0;
            float bareName = 0;
            float amountWidth = 0;
            float shareWidth = 0;
            float usesWidth = counted ? TextWidth(UsesTitle, false, HeaderScale) : 0.0f;
            const auto amountText = [](const Source& source) { return source.amount > 0 ? Number(source.amount) : std::string("-"); };
            const auto usesText = [](const Source& source) { return source.uses > 0 ? Number(static_cast<double>(source.uses)) : std::string("-"); };
            for (const Source& source : sources) {
                // An ability's icon tells it too, so its name can be shortened; what has none (Other, passives, items)
                // keeps its whole name.
                const float name = nameGap + TextWidth(source.name, false, TextScale) + 2;
                longestName = (std::max)(longestName, name);
                if (source.device <= 0) bareName = (std::max)(bareName, name);
                amountWidth = (std::max)(amountWidth, TextWidth(amountText(source), true, TextScale));
                shareWidth = (std::max)(shareWidth, TextWidth(ShareText(source, total), false, TextScale));
                if (counted) usesWidth = (std::max)(usesWidth, TextWidth(usesText(source), false, TextScale));
            }

            const float icon = Px(22);
            const float rowHeight = Px(30);
            const float gaps = counted ? 3.0f : 2.0f;
            const float headerHeight = counted ? line * HeaderScale + Px(4) : 0.0f;
            const float listHeight = headerHeight + rowHeight * static_cast<float>(sources.size());
            const float between = Px(20);
            const float smallest = Px(58);
            // The ring gives way to the names down to a size at which its middle still reads well.
            const float comfortable = Px(64);
            const float unnamed = icon + amountWidth + shareWidth + usesWidth + Px(10) * gaps;
            // Shorter than this, a shortened name says nothing.
            const float leastName = (std::max)(bareName, (std::min)(longestName, Px(60)));
            const auto besideNames = [&](float names) { return std::floor((width - between - unnamed - names) * 0.5f); };
            const bool stacked = besideNames(leastName) < smallest;
            const float outer = (std::min)(Px(88), stacked ? std::floor(width * 0.5f) : (std::max)(besideNames(longestName), (std::min)(comfortable, besideNames(leastName))));
            const float listRoom = stacked ? width : width - outer * 2 - between;
            const float nameWidth = std::clamp(listRoom - unnamed, leastName, longestName);
            const float numbers = icon + nameWidth + amountWidth + shareWidth + usesWidth;
            const float gap = std::clamp((listRoom - numbers) / gaps, Px(8), Px(34));
            const float listWidth = numbers + gap * gaps;
            const float height = stacked ? outer * 2 + Px(12) + listHeight : (std::max)(outer * 2, listHeight);
            const float ringLeft = at.x + std::round((width - outer * 2 - (stacked ? 0.0f : between + listWidth)) * 0.5f);
            const float left = stacked ? at.x + (width - listWidth) * 0.5f : ringLeft + outer * 2 + between;
            const float top = stacked ? at.y + outer * 2 + Px(12) : at.y + std::round((height - listHeight) * 0.5f);
            const ImVec2 center(ringLeft + outer, stacked ? at.y + outer : at.y + std::round(height * 0.5f));
            const float thickness = Px(20);
            const float radius = outer - thickness * 0.5f;

            std::vector<UiWidgets::RingShare> shares;
            std::vector<int> shareSources;
            for (std::size_t index = 0; index < sources.size(); ++index) {
                const Source& source = sources[index];
                if (source.amount <= 0) continue;
                shares.push_back({static_cast<float>(source.amount), source.color, static_cast<float>(source.unsure)});
                shareSources.push_back(static_cast<int>(index));
            }
            const int count = static_cast<int>(shares.size());

            int lit = -1;
            ImGui::SetCursorScreenPos({center.x - outer, center.y - outer});
            ImGui::InvisibleButton("##ring", {outer * 2, outer * 2});
            if (ImGui::IsItemHovered()) {
                const int share = UiWidgets::RingShareAt(ImGui::GetMousePos(), center, radius, thickness, shares.data(), count);
                if (share >= 0) lit = shareSources[static_cast<std::size_t>(share)];
            }
            for (std::size_t index = 0; index < sources.size(); ++index) {
                ImGui::PushID(static_cast<int>(index));
                ImGui::SetCursorScreenPos({left, top + headerHeight + rowHeight * static_cast<float>(index)});
                ImGui::InvisibleButton("##source", {listWidth, rowHeight});
                if (ImGui::IsItemHovered()) lit = static_cast<int>(index);
                ImGui::PopID();
            }

            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            if (count == 0) draw->AddCircle(center, radius, UiColor::ScaleAlpha(Palette::Fill, alpha), 0, thickness);
            const auto litShare = std::find(shareSources.begin(), shareSources.end(), lit);
            UiWidgets::DrawRingShares(draw, center, radius, thickness, shares.data(), count, lit >= 0 && litShare != shareSources.end() ? static_cast<int>(litShare - shareSources.begin()) : -1);
            const auto largest = std::max_element(sources.begin(), sources.end(), [](const Source& a, const Source& b) { return a.amount < b.amount; });
            RingMiddle(lit >= 0 ? sources[static_cast<std::size_t>(lit)] : *largest, total, center, (outer - thickness) * 1.75f);

            const float amountRight = left + icon + nameWidth + gap + amountWidth;
            const float shareRight = amountRight + gap + shareWidth;
            if (counted) RightText(left + listWidth, top, UsesTitle, Palette::TextFaint, false, HeaderScale);
            for (std::size_t index = 0; index < sources.size(); ++index) {
                const Source& source = sources[index];
                const float centre = top + headerHeight + rowHeight * (static_cast<float>(index) + 0.5f);
                const float textY = centre - line * TextScale * 0.5f;
                ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha * (lit < 0 || lit == static_cast<int>(index) ? 1.0f : 0.45f));
                AbilityIcon(source.device, source.color, {left, std::round(centre - icon * 0.5f)}, icon);
                TextAt({left + icon + nameGap, textY}, nameWidth - nameGap, source.name, Palette::Text, false, TextScale);
                RightText(amountRight, textY, amountText(source), source.amount > 0 ? Palette::Text : Palette::TextFaint, true, TextScale);
                RightText(shareRight, textY, ShareText(source, total), source.amount > 0 ? Palette::TextMuted : Palette::TextFaint, false, TextScale);
                if (counted) RightText(left + listWidth, textY, usesText(source), source.uses > 0 ? Palette::Text : Palette::TextFaint, false, TextScale);
                ImGui::PopStyleVar();
            }

            ImGui::SetCursorScreenPos({at.x, at.y + height});
            ImGui::Dummy({width, 0});
        }

        void DamageBody(const Snapshot& s, const Player& p, float width) {
            const PlayerLoadout& loadout = LoadoutOf(s, p);
            std::vector<Source> sources;
            double named = 0;
            for (const SourceSlot& slot : DamageSourceSlots) {
                const auto index = static_cast<std::size_t>(slot.slot);
                const int device = SlotDevice(loadout, slot.slot);
                sources.push_back({.name = SourceName(slot, device), .device = device, .color = slot.color, .amount = p.damageByAbility[index], .uses = p.abilityUses[index]});
                named += p.damageByAbility[index];
            }
            const double total = (std::max)(named, std::accumulate(p.damageByAbility.begin(), p.damageByAbility.end(), 0.0));
            // What is left over from adding up is rounding, not damage.
            if (total - named >= 0.5) sources.push_back({.name = "Other", .amount = total - named});
            ImGui::PushID("damage");
            SourceRing(std::move(sources), total, width);
            ImGui::PopID();

            if (p.local && !archived && s.practice && s.calibration.valid) {
                ImGui::Dummy({width, Px(12)});
                UiWidgets::SubHeader("Calibration");
                CalibrationBody(s, p, width);
            }
        }

        bool HealsOthers(const Player& p) {
            return std::any_of(p.healingBySource.likeliest.begin(), p.healingBySource.likeliest.end(), [](double amount) { return amount > 0; });
        }

        constexpr const char* HealingHelp = "Healing on teammates, as the scoreboard counts it. The game doesn't say which ability a heal came from. Each heal is put to what the healer used just before it. Where two abilities fit a heal about as well, their shares show as ranges and the ring fades the part that could be either. Heals that fit none of them are Other.";

        void HealingBody(const Snapshot& s, const Player& p, float width) {
            const auto& healing = p.healingBySource;
            const PlayerLoadout& loadout = LoadoutOf(s, p);
            std::vector<Source> sources;
            double named = 0;
            for (const SourceSlot& slot : HealingSourceSlots) {
                const auto index = static_cast<std::size_t>(slot.slot);
                const double amount = healing.likeliest[index];
                const int device = SlotDevice(loadout, slot.slot);
                sources.push_back({.name = SourceName(slot, device), .device = device, .color = slot.color, .amount = amount, .unsure = (std::min)(healing.unsure[index], amount), .couldAdd = healing.couldAdd[index]});
                named += amount;
            }
            const double total = (std::max)(named, p.healingDone - p.selfHealing);
            // Less than a hundredth left over is rounding, not a source.
            if (total - named > total * 0.01) sources.push_back({.name = "Other", .amount = total - named});
            ImGui::PushID("healing");
            SourceRing(std::move(sources), total, width);
            ImGui::PopID();

            const auto recipients = Recipients(s, p);
            if (!recipients.empty()) {
                ImGui::Dummy({width, Px(8)});
                Hairline(ImGui::GetCursorScreenPos(), width);
                ImGui::Dummy({width, Px(4)});
                const float rowHeight = Px(28);
                const float icon = Px(22);
                const float nameWidth = Px(110);
                const float valueWidth = Px(56);
                const double top = recipients.front().healing;
                for (const Recipient& recipient : recipients) {
                    const auto at = ImGui::GetCursorScreenPos();
                    const float textY = at.y + (rowHeight - ImGui::GetTextLineHeight()) * 0.5f;
                    Portrait(recipient.player->champion, {at.x, at.y + (rowHeight - icon) * 0.5f}, icon);
                    TextAt({at.x + icon + Px(10), textY}, nameWidth, PlayerName(*recipient.player), Palette::Text, false, 0.96f);
                    const float barX = at.x + icon + nameWidth + Px(20);
                    Bar({barX, at.y + (rowHeight - Px(6)) * 0.5f}, at.x + width - valueWidth - Px(10) - barX, recipient.healing, top, Palette::TextMuted, Px(6));
                    RightText(at.x + width, textY, Number(recipient.healing), Palette::Text, false, 0.96f);
                    ImGui::Dummy({width, rowHeight});
                }
            }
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

        constexpr float AbilityHeaderHeight = 22;
        constexpr float AbilityLineHeight = 26;

        float AbilityLinesHeight(const AbilityParts& dealt, const AbilityParts& taken) {
            float height = Px(AbilityHeaderHeight);
            for (std::size_t index = 0; index < dealt.size(); ++index)
                if (dealt[index].damage > 0 || taken[index].damage > 0) height += Px(AbilityLineHeight);
            return height;
        }

        // Where a row draws its bars, which an opening row's ability bars morph out of.
        struct RowBars {
            float middle = 0;
            float gap = 0;
            float y = 0;
            float height = 0;
            float taken = 0;
            float dealt = 0;
            float tipIcon = 0;
            float tipGap = 0;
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

        // An open row's abilities, mirrored about the panel's middle as the row's bars are: theirs on you to the left
        // and yours on them to the right, a line per slot either side hit with. Both icons stand by the middle, the bars
        // run outward on one scale, and the totals and damage line up at the outer edges. As `progress` goes from 0 to
        // 1, everything comes down out of the row: each part of the row's bars slides and stretches into its line's
        // bar, every icon grows out of the one at its side's bar tip into its line with its damage alongside, and the
        // header follows.
        void AbilityLines(float axis, float top, float side, const RowBars& bars, const Matchup& row, const AbilityParts& dealt, const AbilityParts& taken, float progress) {
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            const float line = ImGui::GetTextLineHeight();
            const float icon = Px(20);
            const float headerHeight = Px(AbilityHeaderHeight);
            const float rowHeight = Px(AbilityLineHeight);
            const float gap = Px(8);
            const float inner = Px(12);
            const float barHeight = Px(6);
            const float textScale = 0.93f;
            const float captionScale = 0.86f;
            double largest = 0;
            float amountWidth = (std::max)(TextWidth(Number(row.dealt.damage), true, textScale), TextWidth(Number(row.taken.damage), true, textScale));
            for (std::size_t index = 0; index < dealt.size(); ++index) {
                largest = (std::max)({largest, dealt[index].damage, taken[index].damage});
                amountWidth = (std::max)({amountWidth, TextWidth(Number(dealt[index].damage), false, textScale), TextWidth(Number(taken[index].damage), false, textScale)});
            }
            const float barWidth = (std::max)(0.0f, side - inner - icon - gap - gap - amountWidth);
            const float takenRight = axis - side + amountWidth;
            const float dealtRight = axis + side;
            const float barsCentre = bars.y + bars.height * 0.5f;
            // Words and numbers come once the bars are most of the way there.
            const float late = UiColor::Clamp01((progress - 0.55f) / 0.45f);
            // A moving bar or icon shows only once it has come clear of the row's bars and tip icons, which it would
            // otherwise double.
            const float rowReach = (std::max)(bars.height, bars.tipIcon) * 0.5f;
            const auto clear = [&](float y, float size) { return Math::Smoothstep((y - size * 0.5f - rowReach - barsCentre) / Px(10)); };

            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha * late);
            const float headerCentre = ImLerp(barsCentre, top + headerHeight * 0.5f, progress);
            const float captionY = headerCentre - line * captionScale * 0.5f;
            const float totalY = headerCentre - line * textScale * 0.5f;
            RightText(axis - inner, captionY, "Taken", Palette::TextMuted, false, captionScale);
            TextAt({axis + inner, captionY}, side, "Dealt", Palette::TextMuted, false, captionScale);
            RightText(takenRight, totalY, Number(row.taken.damage), row.taken.damage > 0 ? Palette::Text : Palette::TextFaint, true, textScale);
            RightText(dealtRight, totalY, Number(row.dealt.damage), row.dealt.damage > 0 ? Palette::Text : Palette::TextFaint, true, textScale);
            ImGui::PopStyleVar();

            const auto half = [&](const AbilityParts& parts, std::size_t index, const PartSpans& spans, bool toLeft, float centre) {
                const AbilityPart& part = parts[index];
                const float sign = toLeft ? -1.0f : 1.0f;
                const float rowStart = toLeft ? bars.middle : bars.middle + bars.gap;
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
                const bool hasTip = bars.tipIcon > 0 && TotalOf(parts) > 0;
                const float sideLength = toLeft ? bars.taken : bars.dealt;
                const ImVec2 from(rowStart + sign * (hasTip ? sideLength + bars.tipGap + bars.tipIcon * 0.5f : 0.0f), barsCentre);
                const ImVec2 at = ImLerp(from, ImVec2(iconX + icon * 0.5f, centre), progress);
                const float size = icon * progress;
                ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha * clear(at.y, size) * (part.damage > 0 ? 1.0f : 0.3f));
                AbilityIcon(part.device, part.color, {at.x - size * 0.5f, at.y - size * 0.5f}, size);
                ImGui::PopStyleVar();

                if (part.damage <= 0) return;
                ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha * late);
                RightText(toLeft ? takenRight : dealtRight, at.y - line * textScale * 0.5f, Number(part.damage), Palette::Text, false, textScale);
                ImGui::PopStyleVar();
            };
            const PartSpans takenSpans = SpansOf(taken, bars.taken);
            const PartSpans dealtSpans = SpansOf(dealt, bars.dealt);
            float y = top + headerHeight;
            for (std::size_t index = 0; index < dealt.size(); ++index) {
                if (dealt[index].damage <= 0 && taken[index].damage <= 0) continue;
                const float centre = y + rowHeight * 0.5f;
                half(taken, index, takenSpans, true, centre);
                half(dealt, index, dealtSpans, false, centre);
                y += rowHeight;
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

        // The opponent whose row is open onto its abilities, and each row opening or closing.
        int openOpponent = -1;
        std::unordered_map<int, Morph> morphs;

        // How far open a row is, from 0 to 1, on its way toward open or shut.
        float OpenProgress(int opponent) {
            const bool open = opponent == openOpponent;
            const float target = open ? 1.0f : 0.0f;
            const double now = ImGui::GetTime();
            // Started a frame back, so the frame of the click already moves.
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

        void OpponentsBody(const Snapshot& s, const Player& p, float width) {
            auto rows = Matchups(s, p);
            std::stable_sort(rows.begin(), rows.end(), [](const Matchup& a, const Matchup& b) { return a.opponent->id < b.opponent->id; });
            const float line = ImGui::GetTextLineHeight();
            const float icon = Px(22);
            const float nameWidth = Px(120);
            const float killsWidth = Px(44);
            const float hitWidth = Px(44);
            const float chevronWidth = Px(12);
            const float gap = Px(10);
            // The arrow that opens a row stands before its portrait.
            const float iconLeft = chevronWidth + Px(8);
            const float barsLeft = iconLeft + icon + gap + nameWidth + gap;
            const float hitRight = width;
            const float killsRight = hitRight - hitWidth - gap;
            const float barsWidth = killsRight - killsWidth - gap - barsLeft;
            const float half = (std::max)(0.0f, (barsWidth - gap) * 0.5f);

            const PlayerLoadout& own = LoadoutOf(s, p);
            std::vector<std::pair<AbilityParts, AbilityParts>> parts;
            parts.reserve(rows.size());
            bool byAbility = false;
            for (const Matchup& row : rows) {
                parts.emplace_back(PartsOf(row.dealt, own), PartsOf(row.taken, LoadoutOf(s, *row.opponent)));
                byAbility = byAbility || TotalOf(parts.back().first) > 0 || TotalOf(parts.back().second) > 0;
            }
            // Each side's top ability stands at the tip of its bar.
            const float abilityIcon = byAbility ? Px(22) : 0.0f;
            const float abilityGap = byAbility ? Px(8) : 0.0f;
            const float span = (std::max)(0.0f, half - abilityIcon - abilityGap);

            const auto header = ImGui::GetCursorScreenPos();
            RightText(header.x + barsLeft + half, header.y, "Taken", Palette::TextFaint, false, 0.89f);
            TextAt({header.x + barsLeft + half + gap, header.y}, half, "Dealt", Palette::TextFaint, false, 0.89f);
            RightText(header.x + killsRight, header.y, "Kills", Palette::TextFaint, false, 0.89f);
            RightText(header.x + hitRight, header.y, "Hit", Palette::TextFaint, false, 0.89f);
            ImGui::Dummy({width, line + Px(2)});
            if (rows.empty()) {
                TextAt(ImGui::GetCursorScreenPos(), width, "No opponents recorded yet.", Palette::TextMuted, false, 0.93f);
                ImGui::Dummy({width, line});
            }

            double largest = 1;
            for (const Matchup& row : rows)
                largest = (std::max)({largest, row.dealt.damage, row.taken.damage});
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            const float barHeight = Px(8);
            const float rowHeight = byAbility ? Px(34) : Px(30);
            const float spacing = ImGui::GetStyle().ItemSpacing.y;
            for (std::size_t index = 0; index < rows.size(); ++index) {
                const Matchup& row = rows[index];
                const auto at = ImGui::GetCursorScreenPos();
                const Player& other = *row.opponent;
                const auto& [dealtParts, takenParts] = parts[index];
                const bool split = TotalOf(dealtParts) > 0 || TotalOf(takenParts) > 0;
                // The click is taken before the row is drawn, so the row starts to open in the frame it was clicked.
                bool hovered = false;
                if (split) {
                    ImGui::PushID(other.id);
                    if (ImGui::InvisibleButton("##abilities", {width, rowHeight})) {
                        openOpponent = openOpponent == other.id ? -1 : other.id;
                        UiFeedback::Play(UiFeedback::Sound::Click);
                    }
                    hovered = ImGui::IsItemHovered();
                    if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    ImGui::PopID();
                } else {
                    ImGui::Dummy({width, rowHeight});
                }
                const float progress = split ? OpenProgress(other.id) : 0.0f;
                const float openHeight = progress > 0 ? AbilityLinesHeight(dealtParts, takenParts) + Px(10) : 0.0f;
                // The row's box grows with the morph and pushes the rows below along with it.
                const ImVec2 boxMin(at.x - Px(8), at.y);
                const ImVec2 boxMax(at.x + width + Px(8), at.y + rowHeight + (spacing + openHeight) * progress);
                const float boxAlpha = (std::max)(hovered ? 1.0f : 0.0f, progress);
                if (boxAlpha > 0) draw->AddRectFilled(boxMin, boxMax, UiColor::ScaleAlpha(Palette::BoxHover, alpha * boxAlpha), Px(7));
                const float centre = at.y + rowHeight * 0.5f;
                const float barY = centre - barHeight * 0.5f;
                const float textY = centre - line * 0.5f;
                Portrait(other.champion, {at.x + iconLeft, centre - icon * 0.5f}, icon);
                TextAt({at.x + iconLeft + icon + gap, textY}, nameWidth, PlayerName(other), Palette::Text, false, 0.96f);
                const float middle = at.x + barsLeft + half;
                const float taken = span * static_cast<float>(row.taken.damage / largest);
                const float dealt = span * static_cast<float>(row.dealt.damage / largest);
                // Without a split, as for a save with no recording, each side in its team's colour.
                if (TotalOf(takenParts) > 0) {
                    SplitBar(takenParts, middle, barY, taken, barHeight, barHeight * 0.5f, true);
                    AbilityIcon(TopPart(takenParts).device, TopPart(takenParts).color, {middle - taken - abilityGap - abilityIcon, centre - abilityIcon * 0.5f}, abilityIcon);
                } else if (taken > 0) {
                    draw->AddRectFilled({middle - taken, barY}, {middle, barY + barHeight}, UiColor::ScaleAlpha(TeamColor(s, other), alpha * 0.7f), barHeight * 0.5f, ImDrawFlags_RoundCornersLeft);
                }
                if (TotalOf(dealtParts) > 0) {
                    SplitBar(dealtParts, middle + gap, barY, dealt, barHeight, barHeight * 0.5f, false);
                    AbilityIcon(TopPart(dealtParts).device, TopPart(dealtParts).color, {middle + gap + dealt + abilityGap, centre - abilityIcon * 0.5f}, abilityIcon);
                } else if (dealt > 0) {
                    draw->AddRectFilled({middle + gap, barY}, {middle + gap + dealt, barY + barHeight}, UiColor::ScaleAlpha(TeamColor(s, p), alpha * 0.8f), barHeight * 0.5f, ImDrawFlags_RoundCornersRight);
                }
                RightText(at.x + killsRight, textY, std::to_string(row.dealt.kills) + " : " + std::to_string(row.taken.kills), Palette::Text, false, 0.96f);
                // A projectile hit rate only exists in total, not per opponent.
                const bool hasRate = !p.ProjectileWeapon() && row.dealt.aim.shots >= 10;
                RightText(at.x + hitRight, textY, hasRate ? Rate(row.dealt.aim.hits, row.dealt.aim.shots) : "-", hasRate ? Palette::Text : Palette::TextFaint, false, 0.96f);
                if (split) {
                    // Points at the row while it is shut and turns down as it opens.
                    const ImVec2 mark(at.x + chevronWidth * 0.5f, centre);
                    const float turn = (progress - 1) * IM_PI * 0.5f;
                    const float cosine = std::cos(turn);
                    const float sine = std::sin(turn);
                    ImVec2 points[] = {{-Px(4.5f), -Px(2.5f)}, {0.0f, Px(2.5f)}, {Px(4.5f), -Px(2.5f)}};
                    for (ImVec2& point : points)
                        point = {mark.x + point.x * cosine - point.y * sine, mark.y + point.x * sine + point.y * cosine};
                    draw->AddPolyline(points, 3, UiColor::ScaleAlpha(hovered || progress > 0 ? Palette::Text : Palette::TextMuted, alpha), ImDrawFlags_None, 1.6f);
                }
                if (progress > 0) {
                    const RowBars bars{middle, gap, barY, barHeight, taken, dealt, abilityIcon, abilityGap};
                    // Centred in the panel, so the open part keeps even margins though the row's bars sit right of it.
                    const float axis = at.x + width * 0.5f;
                    draw->PushClipRect(boxMin, boxMax, true);
                    AbilityLines(axis, ImGui::GetCursorScreenPos().y, (std::min)(Px(240), width * 0.5f - Px(8)), bars, row, dealtParts, takenParts, progress);
                    draw->PopClipRect();
                    // No spacing after it, so at 0 the rows below stand where they do with the row shut.
                    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {ImGui::GetStyle().ItemSpacing.x, 0.0f});
                    ImGui::Dummy({width, (openHeight + spacing) * progress});
                    ImGui::PopStyleVar();
                }
            }
        }

        // Damage, healing for those who heal, and each opponent side by side, all as tall as the tallest of them. Where
        // that leaves the opponents' bars no room, they go under the others.
        void Panels(const Snapshot& s, const Player& p, float width) {
            const auto at = ImGui::GetCursorScreenPos();
            const bool healing = HealsOthers(p);
            auto columns = healing ? Columns(at.x, width, {0.31f, 0.31f, 0.38f}) : Columns(at.x, width, {0.42f, 0.58f});
            const bool below = columns.back().width - PanelPadding() * 2 < Px(400);
            if (below) columns = healing ? Columns(at.x, width, {0.5f, 0.5f}) : Columns(at.x, width, {1.0f});
            auto* draw = ImGui::GetWindowDrawList();
            // The boxes go under the panels, and their height is only known once every panel is drawn.
            draw->ChannelsSplit(2);
            draw->ChannelsSetCurrent(1);
            float tallest = PanelContent({columns[0].x, at.y}, columns[0].width, "Damage by ability", nullptr, [&](float inner) { DamageBody(s, p, inner); });
            if (healing) tallest = (std::max)(tallest, PanelContent({columns[1].x, at.y}, columns[1].width, "Healing", HealingHelp, [&](float inner) { HealingBody(s, p, inner); }));
            const Column opponents = below ? Column{at.x, width} : columns.back();
            const float opponentsTop = below ? at.y + tallest + ColumnGap() : at.y;
            const float opponentsHeight = PanelContent({opponents.x, opponentsTop}, opponents.width, "Against each opponent", nullptr, [&](float inner) { OpponentsBody(s, p, inner); });
            if (!below) tallest = (std::max)(tallest, opponentsHeight);
            draw->ChannelsSetCurrent(0);
            for (const Column& column : columns)
                PanelBox({column.x, at.y}, {column.width, tallest});
            if (below) PanelBox({opponents.x, opponentsTop}, {opponents.width, opponentsHeight});
            draw->ChannelsMerge();
            ImGui::SetCursorScreenPos({at.x, below ? opponentsTop + opponentsHeight : at.y + tallest});
            ImGui::Dummy({width, 0});
        }

    } // namespace

    void PlayersPage(const Snapshot& s) {
        if (BeginPageScroll("players")) {
            static int shown = 0;
            const Player& p = KnownPlayer(s, selected);
            if (shown != p.id) {
                shown = p.id;
                ImGui::SetScrollY(0);
            }
            const float inner = ScrollInner();
            Hero(s, p, inner);
            ImGui::Dummy({inner, Px(12)});
            Panels(s, p, inner);
        }
        EndPageScroll();
    }

} // namespace MatchLedger::Ui::Detail
