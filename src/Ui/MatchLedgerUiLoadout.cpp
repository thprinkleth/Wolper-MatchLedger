#include "Ui/MatchLedgerUiCommon.h"

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <map>
#include <numeric>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Anticheat/DeviceCatalogue.h"
#include "Hud/MatchLedgerHudArt.h"
#include "src/Game/LoadoutCatalogue.h"

namespace MatchLedger::Ui::Detail {

    namespace {
        constexpr std::size_t CardSlots = 5;
        constexpr std::size_t ItemSlots = 4;
        constexpr int ItemLevels = LoadoutCatalogue::ItemLevels;

        struct CachedLoadout {
            std::size_t records = static_cast<std::size_t>(-1);
            bool tablesRead = false;
            PlayerLoadout loadout;
        };

        // A loadout is read again only once it gains records, so the pages don't read every frame.
        struct LoadoutCache {
            const Streams* streams = nullptr;
            std::map<int, CachedLoadout> players;
        };

        LoadoutCache cache;

        bool NoItems(const LoadoutRecord& record) {
            return std::all_of(std::begin(record.items), std::end(record.items), [](int item) { return item <= 0; });
        }

        // Loadout records and the ability streams that name a device the loadout leaves out.
        std::size_t RecordsOf(const PlayerStreams& own) {
            std::size_t records = own.loadout.View().size();
            for (const int slot : LoadoutDeviceSlots)
                if (const int index = AbilityIndex(static_cast<unsigned>(slot)); index >= 0) records += own.abilities[static_cast<std::size_t>(index)].View().size();
            return records;
        }

        PlayerLoadout ReadLoadout(const PlayerStreams& own) {
            PlayerLoadout loadout;
            const auto records = HeldLoadouts(own.loadout.View());
            if (records.empty()) return loadout;
            loadout.recorded = true;
            const LoadoutRecord& last = records.back();
            loadout.talent = last.talent;
            for (std::size_t slot = 0; slot < CardSlots; ++slot) {
                loadout.cards[slot] = last.cards[slot];
                loadout.cardLevels[slot] = last.cardLevels[slot];
            }
            // The loadout names the alternate fire only rarely; its ability stream names it once used.
            for (std::size_t index = 0; index < LoadoutDeviceSlots.size(); ++index) {
                loadout.devices[index] = last.devices[index];
                const int ability = AbilityIndex(static_cast<unsigned>(LoadoutDeviceSlots[index]));
                if (loadout.devices[index] > 0 || ability < 0) continue;
                const auto used = own.abilities[static_cast<std::size_t>(ability)].View();
                const auto named = std::find_if(used.rbegin(), used.rend(), [](const AbilityRecord& record) { return record.device > 0; });
                if (named != used.rend()) loadout.devices[index] = named->device;
            }

            // The shop sells items and levels back, so a slot's times start over when its item changes and a level
            // taken back loses its time.
            std::array<ItemBought, ItemSlots> held{};
            for (std::size_t index = 0; index < records.size(); ++index) {
                const LoadoutRecord& record = records[index];
                // The replicated slots can read empty for a moment and come back as they were.
                if (index + 1 < records.size() && NoItems(record)) continue;
                for (std::size_t slot = 0; slot < ItemSlots; ++slot) {
                    ItemBought& kept = held[slot];
                    const int item = (std::max)(0, record.items[slot]);
                    if (item != kept.item) kept = {item};
                    kept.level = item > 0 ? (std::min)(static_cast<int>(record.itemRanks[slot]), ItemLevels) : 0;
                    for (std::size_t level = 0; level < kept.reached.size(); ++level) {
                        double& reached = kept.reached[level];
                        if (static_cast<int>(level) >= kept.level)
                            reached = -1;
                        else if (reached < 0)
                            reached = record.at;
                    }
                }
            }
            for (const ItemBought& kept : held)
                if (kept.level > 0) loadout.items.push_back(kept);
            return loadout;
        }

        // The recording names the weapon only rarely: the champion's own devices from the game's tables fill what it
        // left out, once HudArt has read them.
        bool FillFromTables(PlayerLoadout& loadout, int champion) {
            const LoadoutDevices own = ChampionDevices(champion);
            if (own[0] <= 0) return false;
            for (std::size_t index = 0; index < own.size(); ++index)
                if (loadout.devices[index] <= 0) loadout.devices[index] = own[index];
            return true;
        }

        struct Ink {
            ImVec2 min;
            ImVec2 max;
        };

        // Where the glyphs themselves sit from the pen, so a number centres by its shape rather than by its advance
        // and the font's line height.
        Ink InkOf(const std::string& text, float scale) {
            const float size = ImGui::GetFontSize() * scale;
            ImFontBaked* baked = StrongFont()->GetFontBaked(size);
            const float toSize = size / baked->Size;
            Ink ink{{FLT_MAX, FLT_MAX}, {-FLT_MAX, -FLT_MAX}};
            float pen = 0;
            for (const char c : text) {
                const ImFontGlyph* glyph = baked->FindGlyph(static_cast<ImWchar>(c));
                if (!glyph) continue;
                ink.min = {(std::min)(ink.min.x, pen + glyph->X0 * toSize), (std::min)(ink.min.y, glyph->Y0 * toSize)};
                ink.max = {(std::max)(ink.max.x, pen + glyph->X1 * toSize), (std::max)(ink.max.y, glyph->Y1 * toSize)};
                pen += glyph->AdvanceX * toSize;
            }
            return ink.min.x <= ink.max.x ? ink : Ink{};
        }

        void InkCentered(const std::string& text, float scale, const Ink& ink, ImVec2 min, ImVec2 max, ImU32 color) {
            const ImVec2 pen(std::round((min.x + max.x - ink.min.x - ink.max.x) * 0.5f), std::round((min.y + max.y - ink.min.y - ink.max.y) * 0.5f));
            ImGui::GetWindowDrawList()->AddText(StrongFont(), ImGui::GetFontSize() * scale, pen, UiColor::ScaleAlpha(color, ImGui::GetStyle().Alpha), text.c_str());
        }

        // The card's text wrapped to `width`, its figures picked out as the game's own card text does.
        void DescriptionText(const std::string& text, float width) {
            const ImVec2 origin = ImGui::GetCursorScreenPos();
            const float line = ImGui::GetTextLineHeight() + Px(3);
            const float space = TextWidth(" ", false);
            float x = 0;
            float y = 0;
            std::size_t start = 0;
            while (start <= text.size()) {
                const std::size_t found = text.find_first_of(" \n", start);
                const std::size_t end = found == std::string::npos ? text.size() : found;
                const std::string word = text.substr(start, end - start);
                if (!word.empty()) {
                    const bool figure = std::any_of(word.begin(), word.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
                    const float wordWidth = TextWidth(word, figure);
                    if (x > 0 && x + wordWidth > width) {
                        x = 0;
                        y += line;
                    }
                    TextAt({origin.x + x, origin.y + y}, wordWidth + 2, word, figure ? Palette::Accent : Palette::Text, figure);
                    x += wordWidth + space;
                }
                if (end < text.size() && text[end] == '\n') {
                    x = 0;
                    y += line;
                }
                start = end + 1;
            }
            ImGui::Dummy({width, y + ImGui::GetTextLineHeight()});
        }

        // One mark per level the card or item can reach, filled up to `level`.
        void LevelPips(ImVec2 at, int level, int levels) {
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            const float width = Px(10);
            const float height = Px(4);
            for (int index = 0; index < levels; ++index) {
                const ImVec2 min(at.x + static_cast<float>(index) * (width + Px(3)), at.y);
                draw->AddRectFilled(min, {min.x + width, min.y + height}, UiColor::ScaleAlpha(index < level ? Palette::Accent : Palette::Fill, alpha), height * 0.5f);
            }
        }

    } // namespace

    const PlayerLoadout& LoadoutOf(const Snapshot& s, const Player& p) {
        static const PlayerLoadout none;
        if (cache.streams != s.streams.get()) {
            cache.streams = s.streams.get();
            cache.players.clear();
        }
        const PlayerStreams* own = s.StreamsOf(p.id);
        if (!own) return none;
        const std::size_t records = RecordsOf(*own);
        CachedLoadout& cached = cache.players[p.id];
        if (cached.records != records) {
            cached.records = records;
            cached.loadout = ReadLoadout(*own);
            cached.tablesRead = false;
        }
        if (!cached.tablesRead && cached.loadout.recorded) cached.tablesRead = FillFromTables(cached.loadout, p.profile);
        return cached.loadout;
    }

    void RequestLoadoutArt(const Snapshot& s) {
        static const Streams* askedFor = nullptr;
        static std::size_t askedRecords = static_cast<std::size_t>(-1);
        static unsigned askedResets = 0;
        std::size_t records = 0;
        for (const auto& [id, p] : s.players)
            if (const PlayerStreams* own = s.StreamsOf(id)) records += RecordsOf(*own);
        if (askedFor == s.streams.get() && askedRecords == records && askedResets == HudArt::Resets()) return;
        askedFor = s.streams.get();
        askedRecords = records;
        askedResets = HudArt::Resets();

        std::vector<int> devices;
        std::vector<int> champions;
        std::vector<int> abilities;
        for (const auto& [id, p] : s.players) {
            const PlayerLoadout& loadout = LoadoutOf(s, p);
            devices.push_back(loadout.talent);
            devices.insert(devices.end(), loadout.cards.begin(), loadout.cards.end());
            for (const ItemBought& item : loadout.items)
                devices.push_back(item.item);
            champions.push_back(p.profile);
            abilities.insert(abilities.end(), loadout.devices.begin(), loadout.devices.end());
        }
        HudArt::RequestLoadoutArt(devices);
        // The ability icons, and the champions' own devices from the game's tables with theirs.
        HudArt::Request(champions, abilities, {});
    }

    void LoadoutArt(int device, ImVec2 at, ImVec2 size, float rounding) {
        auto* draw = ImGui::GetWindowDrawList();
        const float alpha = ImGui::GetStyle().Alpha;
        const ImVec2 end(at.x + size.x, at.y + size.y);
        const HudArt::Picture art = HudArt::LoadoutArt(device);
        if (!art || art.width <= 0 || art.height <= 0 || size.y <= 0) {
            draw->AddRectFilled(at, end, UiColor::ScaleAlpha(Palette::Fill, alpha * 0.5f), rounding);
            return;
        }

        // The middle of the art at the box's shape.
        const float artAspect = art.width / art.height;
        const float boxAspect = size.x / size.y;
        ImVec2 uv0(0, 0);
        ImVec2 uv1(1, 1);
        if (artAspect > boxAspect) {
            uv0.x = (1 - boxAspect / artAspect) * 0.5f;
            uv1.x = 1 - uv0.x;
        } else {
            uv0.y = (1 - artAspect / boxAspect) * 0.5f;
            uv1.y = 1 - uv0.y;
        }
        draw->AddImageRounded(art.texture, at, end, uv0, uv1, UiColor::ScaleAlpha(IM_COL32_WHITE, alpha), rounding);
    }

    void LoadoutTile(int device, int level, ImVec2 at, ImVec2 size, float rounding) {
        LoadoutArt(device, at, size, rounding);
        if (device <= 0 || level <= 0) return;
        // Scaled with the tile, so a small one on a scoreboard row keeps most of its art.
        const float scale = std::clamp(size.y / Px(84), 0.72f, 0.9f);
        const std::string text = std::to_string(level);
        const float height = std::round(ImGui::GetTextLineHeight() * scale + Px(2));
        const Ink ink = InkOf(text, scale);
        const float width = (std::max)(height, std::round(ink.max.x - ink.min.x + Px(8)));
        const float inset = std::round((std::min)(Px(3), size.y * 0.06f));
        const ImVec2 end(at.x + size.x - inset, at.y + size.y - inset);
        const ImVec2 start(end.x - width, end.y - height);
        const float badgeRounding = (std::max)(2.0f, (std::min)(rounding - inset, height * 0.5f));
        ImGui::GetWindowDrawList()->AddRectFilled(start, end, UiColor::ScaleAlpha(Palette::WindowBg, ImGui::GetStyle().Alpha * 0.92f), badgeRounding);
        InkCentered(text, scale, ink, start, end, Palette::Text);
    }

    std::string LoadoutName(int device) {
        const auto* entry = LoadoutCatalogue::Find(device);
        return entry ? entry->name : std::string{};
    }

    void LoadoutHover(int device, int level, ImVec2 at, ImVec2 size, const ItemBought* bought) {
        if (!ImGui::IsWindowHovered() || !ImGui::IsMouseHoveringRect(at, {at.x + size.x, at.y + size.y})) return;
        const auto* entry = LoadoutCatalogue::Find(device);
        if (!entry) return;

        UiWidgets::BeginTooltip();
        const float width = ImGui::GetFontSize() * 20;
        const float line = ImGui::GetTextLineHeight();
        const float margin = Px(4);
        ImGui::Dummy({width, margin});

        // The art beside the name and the levels it can reach, shaped as the page shows it: a talent round, a card
        // wide, an item square.
        const bool card = entry->kind == LoadoutCatalogue::Kind::Card;
        const bool item = entry->kind == LoadoutCatalogue::Kind::Item;
        const bool talent = entry->kind == LoadoutCatalogue::Kind::Talent;
        const ImVec2 art = card ? ImVec2(Px(54), Px(42)) : ImVec2(Px(42), Px(42));
        const ImVec2 top = ImGui::GetCursorScreenPos();
        LoadoutArt(device, top, art, talent ? art.y * 0.5f : Px(6));
        const float textX = top.x + art.x + Px(10);
        const float nameScale = 1.1f;
        const float pipsGap = Px(8);
        const bool pips = card || item;
        const float blockHeight = line * nameScale + (pips ? pipsGap + Px(4) : 0.0f);
        const float nameY = top.y + (art.y - blockHeight) * 0.5f;
        TextAt({textX, nameY}, top.x + width - textX, entry->name, Palette::Text, true, nameScale);
        if (pips) LevelPips({textX, nameY + line * nameScale + pipsGap}, level, card ? LoadoutCatalogue::CardLevels : LoadoutCatalogue::ItemLevels);
        ImGui::Dummy({width, art.y + Px(2)});

        DescriptionText(LoadoutCatalogue::Description(*entry, level), width);

        if (bought && bought->reached[0] >= 0) {
            ImGui::Dummy({width, Px(2)});
            Hairline(ImGui::GetCursorScreenPos(), width);
            ImGui::Dummy({width, Px(4)});
            for (std::size_t index = 0; index < bought->reached.size() && bought->reached[index] >= 0; ++index) {
                const ImVec2 row = ImGui::GetCursorScreenPos();
                TextAt(row, width * 0.5f, "Level " + std::to_string(index + 1), Palette::TextMuted, false, 0.89f);
                RightText(row.x + width, row.y, Duration(bought->reached[index]), Palette::Text, true, 0.89f);
                ImGui::Dummy({width, line * 0.89f + Px(2)});
            }
        }
        ImGui::Dummy({width, margin});
        UiWidgets::EndTooltip();
    }

    LoadoutDevices ChampionDevices(int profile) {
        const HudArt::ChampionDevices table = HudArt::DevicesOf(profile);
        return {table.weapon, table.ultimate, table.q, table.f, table.altFire};
    }

    int SlotDevice(const LoadoutDevices& devices, int slot) {
        const auto held = std::find(LoadoutDeviceSlots.begin(), LoadoutDeviceSlots.end(), slot);
        return held == LoadoutDeviceSlots.end() ? 0 : devices[static_cast<std::size_t>(held - LoadoutDeviceSlots.begin())];
    }

    std::string SourceName(const SourceSlot& slot, int device) {
        const std::string_view game = LocalAnticheat::DeviceCatalogue::NameFor(device);
        return game.empty() ? slot.name : std::string(game);
    }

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

    AbilityParts PartsOf(const std::array<double, EquipSlots>& damage, const LoadoutDevices& devices) {
        AbilityParts parts{};
        AbilityPart& other = parts.back();
        other.damage = std::accumulate(damage.begin(), damage.end(), 0.0);
        for (std::size_t index = 0; index < DamageSourceSlots.size(); ++index) {
            const SourceSlot& slot = DamageSourceSlots[index];
            parts[index] = {SlotDevice(devices, slot.slot), slot.color, damage[static_cast<std::size_t>(slot.slot)]};
            other.damage -= parts[index].damage;
        }
        // What is left over from adding up is rounding, not damage.
        if (other.damage < 0.5) other.damage = 0;
        return parts;
    }

    double TotalOf(const AbilityParts& parts) {
        return std::accumulate(parts.begin(), parts.end(), 0.0, [](double total, const AbilityPart& part) { return total + part.damage; });
    }

} // namespace MatchLedger::Ui::Detail
