#include "Ui/MatchLedgerUiReplayHud.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <functional>
#include <numbers>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "Anticheat/DeviceCatalogue.h"
#include "Product/MatchLedgerRuntime.h"
#include "Support/MatchLedgerText.h"
#include "Ui/MatchLedgerUiKeys.h"
#include "src/Overlay/Audience.h"
#include "src/Overlay/ChampionPortraits.h"

namespace MatchLedger::Ui::Detail {

    namespace {
        void FightMarkers(const Snapshot& s, std::span<const FightEvent> events, const std::map<int, FightWalker>& walkers, double clock, ImVec2 at, ImVec2 size, double headHeight, bool tooltips, const std::function<std::optional<ImVec2>(const Position&)>& screen, std::vector<FightMark>* marks = nullptr, std::span<const FightBar> bars = {}, bool throughEyes = false) {
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha, font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight();
            draw->PushClipRect(at, {at.x + size.x, at.y + size.y}, true);
            const bool inView = headHeight > 0;
            const auto teamColor = [&](const Player& p) { return inView ? ViewTeamColor(s, p) : TeamColor(s, p); };
            std::map<int, ImVec2> standing;
            for (const auto& [id, walker] : walkers) {
                const auto* bar = BarOfPlayer(bars, id);
                // In 3D an opponent's icon follows their bar, so it shows only where their model could be seen.
                if (headHeight > 0 && bar && !bar->throughWalls && bar->shown <= 0.5f) continue;
                const float raise = headHeight > 0 ? std::round(font * 1.25f) * 0.5f + 2 : 0;
                if (const auto spot = screen({walker.at.x, walker.at.y, walker.at.z + headHeight})) standing[id] = {spot->x, spot->y - raise};
                if (const auto anchor = bar && bar->shown > 0.5f && !throughEyes ? screen(bar->anchor) : std::nullopt) {
                    const BarPlace place = PlaceBar(*bar, OnWorldOverlay(*anchor, at, size), HudScale(size));
                    constexpr float IconGapToBar = 4;
                    standing[id] = {place.left - std::round(font * 1.25f) * 0.5f - IconGapToBar, std::round((place.nameTop + place.top + place.height) * 0.5f)};
                }
            }

            // From outside, kills that have happened stay as crosses; a fresh one flashes from its killer.
            constexpr double FlashSeconds = 1.2;
            for (const auto& event : events) {
                if (event.at > clock) break;
                const auto victim = s.players.find(event.victim);
                const double age = clock - event.at;
                const float fresh = static_cast<float>(1 - (std::min)(age / FlashSeconds, 1.0));
                if (event.kind == FightEventKind::Ultimate) {
                    if (const auto where = standing.find(event.player); where != standing.end() && fresh > 0) draw->AddCircle(where->second, font * 1.1f, UiColor::ScaleAlpha(Palette::Warning, alpha * fresh), 0, 2);
                    continue;
                }
                if (throughEyes || event.kind != FightEventKind::Kill || victim == s.players.end() || !KnownSpot(event.where)) continue;
                const auto projected = screen(event.where);
                if (!projected) continue;
                const ImVec2 spot = *projected;
                const ImU32 color = UiColor::ScaleAlpha(teamColor(victim->second), alpha);
                const float arm = font * 0.32f;
                draw->AddLine({spot.x - arm, spot.y - arm}, {spot.x + arm, spot.y + arm}, color, 2);
                draw->AddLine({spot.x - arm, spot.y + arm}, {spot.x + arm, spot.y - arm}, color, 2);
                if (fresh <= 0) continue;
                const float ring = ReduceMotion() ? font : font * (0.5f + (1 - fresh) * 1.2f);
                draw->AddCircle(spot, ring, UiColor::ScaleAlpha(Palette::Text, alpha * fresh), 0, 2);
                if (const auto killer = standing.find(event.player); killer != standing.end()) draw->AddLine(killer->second, spot, UiColor::ScaleAlpha(Palette::Text, alpha * fresh * 0.8f), 2);
            }

            // You first, then whoever just killed, died or used an ultimate. They get
            // their names placed first and icons on top.
            constexpr double NamedSeconds = 2;
            const auto priority = [&](int id) {
                if (KnownPlayer(s, id).local) return 0;
                for (const auto& event : events)
                    if (event.kind != FightEventKind::Respawn && event.at <= clock && clock - event.at < NamedSeconds && (event.player == id || event.victim == id)) return 1;
                return 2;
            };

            std::vector<std::pair<int, int>> order;
            for (const auto& [id, spot] : standing)
                order.push_back({priority(id), id});
            std::sort(order.begin(), order.end());
            const float icon = std::round(font * 1.25f), half = icon * 0.5f, nameScale = 0.75f, nameHeight = line * nameScale;
            std::vector<ImRect> taken;
            for (const auto& [id, spot] : standing)
                taken.push_back({{spot.x - half, spot.y - half}, {spot.x + half, spot.y + half}});
            const ImRect mapArea(at, {at.x + size.x, at.y + size.y});
            // Players outside the picture have a spot beside it.
            const bool hovered = tooltips && ImGui::IsWindowHovered() && mapArea.Contains(ImGui::GetMousePos());
            for (auto entry = order.rbegin(); entry != order.rend(); ++entry) {
                const auto& p = KnownPlayer(s, entry->second);
                const auto spot = standing.at(entry->second);
                if (throughEyes && BarOfPlayer(bars, p.id)) continue;
                TeamPortrait(s, p, {spot.x - half, spot.y - half}, icon, inView);
                if (hovered && ImGui::IsMouseHoveringRect({spot.x - half, spot.y - half}, {spot.x + half, spot.y + half})) PlayerTooltip(s, p, inView);
                if (marks) marks->push_back({{{spot.x - half, spot.y - half}, {spot.x + half, spot.y + half}}, p.id});
            }

            // A name goes on the first free side of its icon. In a crowd it waits for the tooltip.
            for (const auto& [rank, id] : order) {
                const auto& p = KnownPlayer(s, id);
                const auto spot = standing.at(id);
                if (const auto* bar = BarOfPlayer(bars, id)) {
                    const auto anchor = marks && bar->shown > 0.5f ? screen(bar->anchor) : std::nullopt;
                    if (anchor) {
                        const BarPlace place = PlaceBar(*bar, OnWorldOverlay(*anchor, at, size), HudScale(size));
                        marks->push_back({{{place.left, place.nameTop}, {place.left + place.width, place.top + place.height}}, id});
                    }
                    continue;
                }
                const StreamerMode::Names names = PlayerNames(s, p);
                const float nameWidth = (std::min)(Audience::NameWidth(names, [&](const char* name) { return TextWidth(name, true, nameScale); }) + 2, font * 6);
                ImVec2 spots[] = {{spot.x - nameWidth * 0.5f, spot.y + half + 1}, {spot.x - nameWidth * 0.5f, spot.y - half - nameHeight - 1}, {spot.x + half + 3, spot.y - nameHeight * 0.5f}, {spot.x - half - 3 - nameWidth, spot.y - nameHeight * 0.5f}};
                // Under the icon is the player's own place when they stand beneath it.
                if (headHeight > 0) std::swap(spots[0], spots[1]);
                for (const auto& place : spots) {
                    const ImRect box(place, {place.x + nameWidth, place.y + nameHeight});
                    if (!mapArea.Contains(box) || std::any_of(taken.begin(), taken.end(), [&box](const ImRect& other) { return other.Overlaps(box); })) continue;
                    Audience::DrawName(draw, names, [&](const char* name) { TextAt(place, nameWidth, name, NameColor(p), true, nameScale); });
                    taken.push_back(box);
                    if (marks) marks->push_back({box, p.id});
                    break;
                }
            }
            draw->PopClipRect();
        }

        std::string Capitals(const std::string& name) {
            std::string capitals;
            for (const char *at = name.data(), *end = at + name.size(); at < end;) {
                unsigned int letter = 0;
                at += ImTextCharFromUtf8(&letter, at, end);
                char bytes[5];
                capitals.append(bytes, static_cast<std::size_t>(ImTextCharToUtf8(bytes, Text::Capital(letter))));
            }
            return capitals;
        }

        // Names are in capitals all over the game's HUD.
        StreamerMode::Names HudNames(const Snapshot& s, const Player& player) {
            const StreamerMode::Names names = PlayerNames(s, player);
            return {Capitals(names.player), Capitals(names.viewers)};
        }

        void BarStreak(const BarPlace& place, const Playback::StreakShown& streak, float alpha);

        constexpr ImU32 HealingCutTop = IM_COL32(222, 184, 0, 255);

        // The world overlay's HealthBar.
        void BarTicks(const Playback::BarShape& shape, const BarPlace& place, ImU32 color, ImU32 blood, bool healingCut, float alpha) {
            auto* draw = ImGui::GetWindowDrawList();
            constexpr float Lean = 0.1736f;
            const auto leaning = [&](float left, float right, float top, float height, ImU32 part) {
                const float shift = Lean * height;
                draw->AddQuadFilled({left + shift, top}, {right + shift, top}, {right, top + height}, {left, top + height}, UiColor::ScaleAlpha(part, alpha));
            };

            constexpr ImU32 ShieldColor = IM_COL32(0xff, 0xcc, 0x33, 255);
            constexpr ImU32 HealingCutBottom = IM_COL32(145, 98, 0, 255), HealingCutEmpty = IM_COL32(53, 30, 37, 0xbf);
            const ImU32 empty = healingCut ? HealingCutEmpty : IM_COL32((color & 0xff) / 4, ((color >> 8) & 0xff) / 4, ((color >> 16) & 0xff) / 4, 0xbf);
            leaning(place.left + 1, place.left + place.width + 1, place.top + 1, place.height, IM_COL32(0, 0, 0, 0x40));
            // Sharp edges: at this size, softened ones would close the gaps between ticks.
            const auto flags = draw->Flags;
            draw->Flags &= ~ImDrawListFlags_AntiAliasedFill;
            constexpr float TickGap = 1;
            const float tick = (place.width - TickGap * static_cast<float>(shape.ticks - 1)) / static_cast<float>(shape.ticks);
            const std::array<float, 5> ends = shape.Ends();
            const std::array<ImU32, 5> colors{color, blood, ShieldColor, IM_COL32_WHITE, empty};
            for (int index = 0; index < shape.ticks; ++index) {
                const float first = static_cast<float>(index) / static_cast<float>(shape.ticks), last = static_cast<float>(index + 1) / static_cast<float>(shape.ticks);
                const float tickLeft = place.left + static_cast<float>(index) * (tick + TickGap);
                float from = first;
                for (std::size_t part = 0; part < ends.size() && from < last; ++part) {
                    const float to = part + 1 == ends.size() ? last : (std::min)(ends[part], last);
                    if (to <= from) continue;
                    const auto x = [&](float share) { return tickLeft + (share - first) * static_cast<float>(shape.ticks) * tick; };
                    const int before = draw->VtxBuffer.Size;
                    leaning(x(from), x(to), place.top, place.height, colors[part]);
                    if (healingCut && part == 0) ImGui::ShadeVertsLinearColorGradientKeepAlpha(draw, before, draw->VtxBuffer.Size, {0, place.top}, {0, place.top + place.height}, HealingCutTop, HealingCutBottom);
                    from = to;
                }
            }
            if (place.armorHeight > 0) {
                leaning(place.left, place.left + place.width * shape.armorRoom, place.armorTop, place.armorHeight, empty);
                leaning(place.left, place.left + place.width * shape.armor, place.armorTop, place.armorHeight, IM_COL32_WHITE);
            }
            draw->Flags = flags;
        }

        void DrawFightBar(const Snapshot& s, const FightBar& bar, const Player& p, ImU32 team, const BarPlace& place) {
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = bar.shown * Playback::DistanceOpacity(bar.distance), quadAlpha = alpha * ImGui::GetStyle().Alpha;
            if (bar.shape.ticks == 0 || alpha <= 0) return;
            constexpr ImU32 PastFullDamage = IM_COL32(0xfc, 0x82, 0x38, 255);
            const ImU32 color = bar.healingCut ? HealingCutTop : bar.pastFullDamage ? PastFullDamage : team;
            // The game sets blood apart on the viewer's side only.
            BarTicks(bar.shape, place, color, team == GameAllyColor ? BloodPurple : color, bar.healingCut, quadAlpha);
            const float middle = place.left + place.width * 0.5f, carat = 5 * place.scale;
            draw->AddTriangleFilled({middle - carat, place.caratTop}, {middle + carat, place.caratTop}, {middle, place.caratTop + carat}, UiColor::ScaleAlpha(color, quadAlpha));
            Audience::DrawName(draw, HudNames(s, p), [&](const char* name) { HudText({middle - HudTextWidth(place.namePixels, name) * 0.5f, place.nameTop}, place.namePixels, name, bar.pastFullDamage ? IM_COL32(0xff, 0x66, 0x33, 255) : team, alpha); });
            if (bar.streak.kills) BarStreak(place, bar.streak, alpha);
        }

        // The world overlay's Player.Icon, half as large again as the bars: the grey portrait in a teal ring, in a track
        // on which what is left of the wait runs back to the top.
        void DrawDeadMark(const DeadMark& mark, const Player& player, ImVec2 anchor, float overlayScale) {
            constexpr float Larger = 1.5f, Above = 89.3f, PortraitHalf = 27.9f, RingRadius = 27.2f, WaitRadius = 34.3f, WaitThickness = 4;
            constexpr float FullTurn = 2 * IM_PI, Top = -IM_PI / 2;
            const float k = overlayScale * Larger, alpha = mark.shown * Playback::DistanceOpacity(mark.distance) * ImGui::GetStyle().Alpha;
            const ImVec2 middle(anchor.x, anchor.y - Above * overlayScale);
            auto* draw = ImGui::GetWindowDrawList();
            if (const auto portrait = HudArt::DeadPortrait(player.profile)) {
                constexpr float Trim = (1 - RingRadius / PortraitHalf) * 0.5f;
                const float radius = RingRadius * k;
                draw->AddImageRounded(portrait.texture, {middle.x - radius, middle.y - radius}, {middle.x + radius, middle.y + radius}, {Trim, Trim}, {1 - Trim, 1 - Trim}, UiColor::ScaleAlpha(IM_COL32_WHITE, alpha), radius);
            }

            draw->AddCircle(middle, RingRadius * k, UiColor::ScaleAlpha(IM_COL32(0, 121, 121, 0xff), alpha), 0, 3 * k);
            draw->AddCircle(middle, RingRadius * k, UiColor::ScaleAlpha(IM_COL32(0, 153, 153, 0xff), alpha), 0, 2 * k);
            draw->AddCircle(middle, WaitRadius * k, UiColor::ScaleAlpha(IM_COL32(0xcc, 0xcc, 0xcc, 0x7f), alpha), 0, WaitThickness * k);
            if (mark.waitLeft <= 0) return;
            draw->PathArcTo(middle, WaitRadius * k, Top, Top + FullTurn * mark.waitLeft);
            draw->PathStroke(UiColor::ScaleAlpha(IM_COL32(0xf0, 0xf0, 0xf0, 0xff), alpha), ImDrawFlags_None, WaitThickness * k);
        }

    } // namespace

    ImVec2 OnWorldOverlay(ImVec2 spot, ImVec2 at, ImVec2 size) {
        constexpr float MovieShape = 16 / 9.0f, NarrowestShape = 16 / 10.0f, SameShape = 0.01f;
        const float shape = size.x / size.y, middle = at.y + size.y * 0.5f;
        const float share = shape < NarrowestShape - SameShape ? 1 : (std::min)(shape / MovieShape, 1.0f);
        return {spot.x, middle + (spot.y - middle) * share};
    }

    void FightBars(const Snapshot& s, const FightPicture& picture, ImVec2 at, ImVec2 size, const std::function<std::optional<ImVec2>(const Position&)>& screen) {
        auto* draw = ImGui::GetWindowDrawList();
        draw->PushClipRect(at, {at.x + size.x, at.y + size.y}, true);
        const Player* eyes = PlayerById(s, picture.watching);
        const int viewersTeam = eyes ? eyes->team : -1;
        const float scale = HudScale(size);
        for (const auto& mark : picture.deadMarks)
            if (const auto anchor = screen(mark.anchor)) DrawDeadMark(mark, KnownPlayer(s, mark.player), OnWorldOverlay(*anchor, at, size), Playback::OverlayScale(mark.distance, scale));
        for (const auto& bar : picture.bars) {
            const Player& player = KnownPlayer(s, bar.player);
            if (const auto anchor = bar.shown > 0 ? screen(bar.anchor) : std::nullopt) DrawFightBar(s, bar, player, ViewTeamColor(s, player, viewersTeam), PlaceBar(bar, OnWorldOverlay(*anchor, at, size), scale));
        }

        draw->PopClipRect();
    }

    namespace {
        void LockSkull(ImDrawList* draw, ImVec2 at, float size, float alpha) {
            const ImU32 bone = UiColor::ScaleAlpha(IM_COL32(0xff, 0xdc, 0x2e, 255), alpha), hollow = UiColor::ScaleAlpha(IM_COL32(0x3a, 0x2c, 0x08, 255), alpha);
            const float r = size * 0.5f;
            draw->AddCircleFilled({at.x, at.y - r * 0.15f}, r, bone, 24);
            draw->AddRectFilled({at.x - r * 0.55f, at.y + r * 0.35f}, {at.x + r * 0.55f, at.y + r * 1.05f}, bone, r * 0.2f);
            draw->AddCircleFilled({at.x - r * 0.4f, at.y - r * 0.05f}, r * 0.28f, hollow, 12);
            draw->AddCircleFilled({at.x + r * 0.4f, at.y - r * 0.05f}, r * 0.28f, hollow, 12);
            draw->AddTriangleFilled({at.x, at.y + r * 0.22f}, {at.x - r * 0.12f, at.y + r * 0.45f}, {at.x + r * 0.12f, at.y + r * 0.45f}, hollow);
            for (const float side : {-0.2f, 0.2f})
                draw->AddLine({at.x + r * side, at.y + r * 0.7f}, {at.x + r * side, at.y + r * 1.05f}, hollow, (std::max)(1.0f, r * 0.08f));
        }

    } // namespace

    void LockedHeadsOver(const FightPicture& picture, const std::function<std::optional<ImVec2>(const Position&)>& screen) {
        constexpr ImU32 Gold = IM_COL32(0xe8, 0xc0, 0x5c, 235);
        constexpr float HalfSide = 18, TurnsPerSecond = 0.25f, FullTurn = 6.2831853f, Corner = 0.7853982f;
        if (picture.lockedHeads.empty()) return;
        auto* draw = ImGui::GetWindowDrawList();
        const float alpha = ImGui::GetStyle().Alpha;
        const float turn = std::fmod(picture.lockedFor * TurnsPerSecond, 1.0f) * FullTurn;
        const auto& camera = picture.camera;
        const Position up{-std::sin(camera.pitch) * std::cos(camera.yaw), -std::sin(camera.pitch) * std::sin(camera.yaw), std::cos(camera.pitch)};
        for (const Position& head : picture.lockedHeads) {
            const auto at = screen(head);
            const auto above = screen({head.x + up.x * HalfSide, head.y + up.y * HalfSide, head.z + up.z * HalfSide});
            if (!at || !above) continue;
            const float half = std::hypot(above->x - at->x, above->y - at->y);
            ImVec2 corners[4];
            for (int each = 0; each < 4; ++each) {
                const float angle = turn + Corner + each * FullTurn / 4;
                corners[each] = {at->x + half * std::sqrt(2.0f) * std::cos(angle), at->y + half * std::sqrt(2.0f) * std::sin(angle)};
            }
            draw->AddPolyline(corners, 4, UiColor::ScaleAlpha(Gold, alpha), ImDrawFlags_Closed, std::clamp(half * 0.05f, 1.5f, 4.0f));
            LockSkull(draw, at.value(), half * 0.75f, alpha);
        }
    }

    namespace {
        void TargetPicture(HudArt::Piece piece, ImVec2 middle, float scale, float left, float top, float right, float bottom, float alpha, bool mirrored = false) {
            const auto picture = HudArt::Get(piece);
            if (!picture || alpha <= 0) return;
            const ImVec2 from(middle.x + left * scale, middle.y + top * scale), to(middle.x + right * scale, middle.y + bottom * scale);
            ImGui::GetWindowDrawList()->AddImage(picture.texture, from, to, {mirrored ? 1.0f : 0.0f, 0}, {mirrored ? 0.0f : 1.0f, 1}, UiColor::ScaleAlpha(IM_COL32_WHITE, alpha));
        }

        // OverlayTargeterHealing: the green diamond, a copy of it that swells to 1.8 and fades over the first half of each
        // second, and the "+" in the middle, on a 30-frame loop. The movie's dark disc behind them doesn't show in the game.
        void HealingTargeter(ImVec2 middle, float scale, float alpha, double clock) {
            using HudArt::Piece;
            const float frame = static_cast<float>(std::fmod(clock * 30, 30.0));
            const float rise = (std::min)(frame / 3, 1.0f), fall = std::clamp((frame - 3) / 13, 0.0f, 1.0f);
            const auto diamond = [&](float grown, float shown) { TargetPicture(Piece::TargetDiamond, middle, scale * grown, -59, -59, 59, 59, alpha * shown); };
            diamond(1 + 0.8f * fall, frame < 3 ? 0.65f * rise : 0.65f * (1 - fall));
            diamond(1, 0.35f + 0.24f * rise * (1 - fall));
            diamond(1, 0.65f);
            TargetPicture(Piece::TargetPlus, middle, scale, -26.5f, -26.5f, 26.5f, 26.5f, alpha * 0.85f);
        }

        // A bracket on each side, the one on the left mirrored.
        void BracketTargeter(HudArt::Piece piece, ImVec2 middle, float scale, float alpha, float inner, float outer, float top, float bottom) {
            TargetPicture(piece, middle, scale, inner, top, outer, bottom, alpha);
            TargetPicture(piece, middle, scale, -outer, top, -inner, bottom, alpha, true);
        }

    } // namespace

    void TargetMarksOver(const FightPicture& picture, const std::function<std::optional<ImVec2>(const Position&)>& screen, float k) {
        const auto& camera = picture.camera;
        const Position up{-std::sin(camera.pitch) * std::cos(camera.yaw), -std::sin(camera.pitch) * std::sin(camera.yaw), std::cos(camera.pitch)};
        for (const TargetMark& mark : picture.targetMarks) {
            const auto at = screen(mark.middle);
            const auto above = screen({mark.middle.x + up.x * mark.halfHeight, mark.middle.y + up.y * mark.halfHeight, mark.middle.z + up.z * mark.halfHeight});
            if (!at || !above) continue;
            // Each targeter's height in the movie, fitted to the body and kept within the targeter's 0.5 to 2 times its size.
            const float body = 2 * std::hypot(above->x - at->x, above->y - at->y);
            const float tall = mark.look == TargetLook::Healing ? 162 : mark.look == TargetLook::Kasumi ? 220 : 256;
            const float scale = std::clamp(body / tall, 0.5f * k, 2 * k), alpha = mark.alpha * ImGui::GetStyle().Alpha;
            switch (mark.look) {
                case TargetLook::Healing:
                    HealingTargeter(*at, scale, alpha, picture.clock);
                    break;
                case TargetLook::Kasumi:
                    BracketTargeter(HudArt::Piece::KasumiBracket, *at, scale, alpha, 30, 104.7f, -98.9f, 121.1f);
                    break;
                case TargetLook::Jenos:
                    BracketTargeter(HudArt::Piece::JenosBracket, *at, scale, alpha, 54, 112, -128, 128);
                    break;
            }
        }
    }

    ImRect ImmersiveRectOn(ImVec2 display) {
        constexpr float Margin = 0.03f;
        const ImVec2 inset(std::round(display.x * Margin), std::round(display.y * Margin));
        return {inset, {inset.x + std::floor(display.x - inset.x * 2), inset.y + std::floor(display.y - inset.y * 2)}};
    }

    ImRect ImmersiveRect() {
        return ImmersiveRectOn(ImGui::GetIO().DisplaySize);
    }

    ImRect FloatingRect(const ImRect& menu) {
        ImRect area = ImmersiveRect();
        area.Add(menu);
        area.ClipWithFull({{0, 0}, ImGui::GetIO().DisplaySize});
        return {{std::floor(area.Min.x), std::floor(area.Min.y)}, {std::floor(area.Max.x), std::floor(area.Max.y)}};
    }

    void ImmersiveRim(const ImRect& area) {
        ImGui::GetWindowDrawList()->AddRect({area.Min.x + 0.5f, area.Min.y + 0.5f}, {area.Max.x - 0.5f, area.Max.y - 0.5f}, UiColor::ScaleAlpha(Palette::Rim, ImGui::GetStyle().Alpha), Metrics::WindowRounding);
    }

    namespace {
        float FadedToward(float value, float target) {
            constexpr float FadeSpeed = 18, Settled = 0.005f;
            value += (target - value) * UiColor::Clamp01(FadeSpeed * FrameDelta());
            return std::abs(target - value) < Settled ? target : value;
        }

    } // namespace

    float UpdateFloating() {
        const int frame = ImGui::GetFrameCount();
        if (fightFloatingFrame != frame - 1) fightFloating = 0;
        fightFloatingFrame = frame;
        fightFloating = FadedToward(fightFloating, Flying() ? 1.0f : 0.0f);
        return fightFloating;
    }

    void KeepPhotoControls() {
        constexpr double LingerSeconds = 1.5;
        photoControlsUntil = (std::max)(photoControlsUntil, ImGui::GetTime() + LingerSeconds);
    }

    float UpdatePhotoControls() {
        const ImVec2 moved = ImGui::GetIO().MouseDelta;
        if (flyDrag.holding)
            photoControlsUntil = 0;
        else if (moved.x != 0 || moved.y != 0)
            KeepPhotoControls();
        photoControlsShown = FadedToward(photoControlsShown, ImGui::GetTime() < photoControlsUntil ? 1.0f : 0.0f);
        return photoControlsShown;
    }

    float HudPartShown(float shown, int order) {
        constexpr float Stagger = 0.14f;
        const float share = std::clamp((shown - Stagger * static_cast<float>(order)) / (1 - Stagger * HudLastPart), 0.0f, 1.0f);
        return 1 - (1 - share) * (1 - share) * (1 - share);
    }

    void FightCrosshair(ImVec2 middle) {
        const float font = ImGui::GetFontSize(), alpha = ImGui::GetStyle().Alpha;
        const float gap = std::round(font * 0.25f), end = gap + std::round(font * 0.4f), half = (std::max)(1.0f, std::round(font / 16));
        auto* draw = ImGui::GetWindowDrawList();
        const auto bar = [&](float left, float top, float right, float bottom, float edge, ImU32 color) {
            const ImVec2 from(middle.x + left - edge, middle.y + top - edge), to(middle.x + right + edge, middle.y + bottom + edge);
            draw->AddQuadFilled(from, {to.x, from.y}, to, {from.x, to.y}, UiColor::ScaleAlpha(color, alpha));
        };

        const auto arms = [&](float edge, ImU32 color) {
            bar(gap, -half, end, half, edge, color);
            bar(-end, -half, -gap, half, edge, color);
            bar(-half, gap, half, end, edge, color);
            bar(-half, -end, half, -gap, edge, color);
        };

        arms(1, Palette::WindowBg);
        arms(0, Palette::Text);
    }

    float FontPixels(float pixels) {
        return (std::max)(6.0f, std::round(pixels * 0.5f) * 2);
    }

    float MovieAscent(HudFace face) {
        switch (face) {
            case HudFace::Regular:
                return 1.0059f;
            case HudFace::Timer:
                return 0.666f;
            default:
                return 0.9678f;
        }
    }

    HudFont HudFontFor(HudFace face, float em) {
        if (ImFont* game = HudFonts::Get(face)) return {game, (std::max)(6.0f, std::round(em))};
        const float glyphs = face == HudFace::Timer ? 0.73f : 1.0f;
        return {face == HudFace::Regular ? ImGui::GetFont() : StrongFont(), (std::max)(6.0f, std::round(em * MovieEm * glyphs))};
    }

    float HudTextWidth(float em, const std::string& text, HudFace face) {
        const HudFont hud = HudFontFor(face, em);
        return hud.font->CalcTextSizeA(hud.size, FLT_MAX, 0, text.c_str()).x;
    }

    namespace {
        void HudTextOn(float x, float baseline, float em, const std::string& text, ImU32 color, float alpha = 1, HudFace face = HudFace::SemiBold) {
            const float shown = alpha * ImGui::GetStyle().Alpha;
            if (shown <= 0) return;
            const HudFont hud = HudFontFor(face, em);
            const ImVec2 at(std::round(x), std::round(baseline - hud.font->GetFontBaked(hud.size)->Ascent));
            auto* draw = ImGui::GetWindowDrawList();
            draw->AddText(hud.font, hud.size, {at.x + 1, at.y + 1}, UiColor::ScaleAlpha(IM_COL32(0x11, 0x11, 0x11, 0x40), shown), text.c_str());
            draw->AddText(hud.font, hud.size, at, UiColor::ScaleAlpha(color, shown), text.c_str());
        }

        enum class HudAlign : std::uint8_t {
            Left,
            Center,
            Right
        };

        void HudFieldText(float left, float right, float baseline, float em, HudAlign align, const std::string& text, ImU32 color, float alpha = 1, HudFace face = HudFace::SemiBold) {
            const float width = align == HudAlign::Left ? 0 : HudTextWidth(em, text, face);
            const float x = align == HudAlign::Left ? left : align == HudAlign::Right ? right - width : (left + right - width) * 0.5f;
            HudTextOn(x, baseline, em, text, color, alpha, face);
        }

    } // namespace

    void HudText(ImVec2 at, float em, const std::string& text, ImU32 color, float alpha, HudFace face) {
        HudTextOn(at.x, at.y + 1.08f * em, em, text, color, alpha, face);
    }

    namespace {
        struct NumberStyle {
            float fieldX = 0, fieldY = 0, fieldWidth = 200; // Where the field's text starts and how wide it is.
            bool centred = true;
            float em = 44;
            ImU32 color = 0, shadow = IM_COL32(0x11, 0x11, 0x11, 63);
            int markFrame = -1;
            bool hasText = true;
            ImU32 glow = 0; // Around the text in place of the shadow.
        };

        NumberStyle StyleOf(NumberLook look) {
            switch (look) {
                case NumberLook::Immune:
                    return {-98, -21.9f, 196, true, 36, IM_COL32(0xcc, 0xcc, 0xcc, 255), IM_COL32(0, 0, 0, 63)};
                case NumberLook::Crit:
                    return {-38, -26.8f, 136, false, 44, IM_COL32(0xee, 0xee, 0xee, 255), IM_COL32(0x11, 0x11, 0x11, 63), 2};
                case NumberLook::Headshot:
                    return {-38, -26.8f, 136, false, 44, IM_COL32(0xee, 0xee, 0xee, 255), IM_COL32(0x11, 0x11, 0x11, 63), 3};
                case NumberLook::Shield:
                    return {-98, -26.8f, 196, true, 44, IM_COL32(0xff, 0xcc, 0x00, 255)};
                case NumberLook::Capped:
                    return {0, 0, 0, true, 44, 0, 0, 6, false};
                case NumberLook::Healing:
                    return {-98, -26.8f, 196, true, 44, IM_COL32(0x33, 0xcc, 0x33, 255)};
                case NumberLook::CritText:
                    return {-148, -36.5f, 296, true, 60, IM_COL32(0xff, 0xdf, 0x00, 255), 0, -1, true, IM_COL32(0xff, 0x99, 0x33, 255)};
                default:
                    return {-98, -26.8f, 196, true, 44, IM_COL32(0xf7, 0x33, 0x33, 255)};
            }
        }

        void NumberText(float x, float baseline, float unit, float em, const std::string& text, const NumberStyle& style, float alpha) {
            const float shown = alpha * ImGui::GetStyle().Alpha;
            if (shown <= 0) return;
            const HudFont hud = HudFontFor(HudFace::SemiBold, em);
            const float top = baseline - hud.font->GetFontBaked(hud.size)->Ascent;
            auto* draw = ImGui::GetWindowDrawList();
            const auto copy = [&](float dx, float dy, ImU32 color, float strength) { draw->AddText(hud.font, hud.size, {x + dx, top + dy}, UiColor::ScaleAlpha(color, shown * strength), text.c_str()); };
            if (style.glow) {
                constexpr int Around = 8;
                for (int step = 0; step < Around; ++step) {
                    const float angle = 6.2831853f * static_cast<float>(step) / Around, reach = 2.5f * unit;
                    copy(std::cos(angle) * reach, std::sin(angle) * reach, style.glow, 0.3f);
                }
            } else {
                const float shadowAlpha = static_cast<float>((style.shadow >> IM_COL32_A_SHIFT) & 0xFF) / 255.0f;
                for (const auto [dx, dy] : {std::pair{0.5f, 0.5f}, std::pair{1.5f, 0.5f}, std::pair{0.5f, 1.5f}, std::pair{1.5f, 1.5f}})
                    copy(dx * unit, dy * unit, style.shadow | IM_COL32_A_MASK, shadowAlpha * 0.4f);
            }
            copy(0, 0, style.color, 1);
        }

    } // namespace

    void FightNumbers(std::span<const FightNumber> numbers, ImVec2 at, ImVec2 size, const std::function<std::optional<ImVec2>(const Position&)>& screen, std::span<const ImRect> keepOut) {
        auto* draw = ImGui::GetWindowDrawList();
        draw->PushClipRect(at, {at.x + size.x, at.y + size.y}, true);
        const float styleAlpha = ImGui::GetStyle().Alpha;
        std::optional<std::vector<HudArt::MovieLayer>> marks;
        for (const auto& number : numbers) {
            const float alpha = number.motion.alpha;
            const auto spot = alpha > 0 && number.motion.scale > 0 ? screen(number.at) : std::nullopt;
            if (!spot) continue;
            const NumberStyle style = StyleOf(number.look);
            const float place = Playback::OverlayScale(number.distance, HudScale(size));
            const ImVec2 middle = OnWorldOverlay({spot->x + number.motion.screenX * place, spot->y + number.motion.screenY * place}, at, size);
            const float unit = number.motion.scale * place, em = FontPixels(style.em * unit);
            const ImRect box({middle.x - em * 2, middle.y - em * 0.67f}, {middle.x + em * 2, middle.y + em * 0.67f});
            if (std::any_of(keepOut.begin(), keepOut.end(), [&box](const ImRect& hud) { return hud.Overlaps(box); })) continue;
            if (style.markFrame >= 0) {
                if (!marks) {
                    HudArt::RequestMovieArt(MovieArt::Art::DamageMarks);
                    marks = HudArt::MovieLayers(MovieArt::Art::DamageMarks);
                }
                // At the movie's own size and place.
                for (const auto& mark : *marks) {
                    if (mark.index != style.markFrame) continue;
                    const ImVec2 from(middle.x + mark.left * unit, middle.y + mark.top * unit);
                    draw->AddImage(mark.picture.texture, from, {from.x + mark.picture.width * unit, from.y + mark.picture.height * unit}, {0, 0}, {1, 1}, UiColor::ScaleAlpha(IM_COL32_WHITE, alpha * styleAlpha));
                }
            }
            if (!style.hasText) continue;
            std::string text = std::to_string(number.amount);
            if (number.look == NumberLook::Immune) text = "Immune";
            if (number.look == NumberLook::Healing) text = number.amount > 0 ? "+" + text : "+";
            if (number.look == NumberLook::CritText) text = "CRIT!";
            const float width = HudTextWidth(em, text);
            const float x = style.centred ? middle.x + (style.fieldX + style.fieldWidth * 0.5f) * unit - width * 0.5f : middle.x + style.fieldX * unit;
            const float baseline = middle.y + (style.fieldY + MovieAscent(HudFace::SemiBold) * style.em) * unit;
            NumberText(x, baseline, unit, em, text, style, alpha);
        }

        draw->PopClipRect();
    }

    float HudScale(ImVec2 size) {
        return (std::min)(size.y / 1080, size.x / 1920);
    }

    namespace {
        // hud.hudoverlays': its root sets all of its scenes down a little lower.
        SceneStage FitTall(ImVec2 at, ImVec2 size) {
            constexpr float Down = 5;
            const float k = size.y / 1080;
            return {at.x + (size.x - 1920 * k) * 0.5f, at.y + Down * k, k};
        }

        // hud.hud's: all of its stage stays in a picture taller than 16:9, and its root sets UIHud down a pixel off.
        SceneStage FitWhole(ImVec2 at, ImVec2 size) {
            constexpr float Right = 1.1f, Up = 1;
            const float k = HudScale(size);
            return {at.x + (size.x - 1920 * k) * 0.5f + Right * k, at.y + (size.y - 1080 * k) * 0.5f - Up * k, k};
        }

        // HudWhite, HudMuted, HealthWhite, ShieldGold live in MatchLedgerUiReplayHud.h.

        void HudPicture(const HudArt::Picture& picture, ImVec2 from, ImVec2 to, float alpha = 1, bool mirrored = false, std::optional<ImRect> clip = std::nullopt) {
            if (!picture || to.x <= from.x || to.y <= from.y) return;
            ImRect shown(from, to);
            if (clip) shown.ClipWithFull(*clip);
            if (shown.Min.x >= shown.Max.x || shown.Min.y >= shown.Max.y) return;
            const auto u = [&](float x) {
                const float share = (x - from.x) / (to.x - from.x);
                return mirrored ? 1 - share : share;
            };

            const auto v = [&](float y) { return (y - from.y) / (to.y - from.y); };
            ImGui::GetWindowDrawList()->AddImage(picture.texture, shown.Min, shown.Max, {u(shown.Min.x), v(shown.Min.y)}, {u(shown.Max.x), v(shown.Max.y)}, UiColor::ScaleAlpha(IM_COL32_WHITE, alpha * ImGui::GetStyle().Alpha));
        }

        // The parts of the game's bottom HUD are each turned about an upright axis, the right ones the other way round, and
        // seen from the middle of the picture through a lens of 55 degrees across it.
        void TurnSince(int from, const HudStage& stage, float axis, float degrees) {
            constexpr float Degree = IM_PI / 180, HalfLens = 27.5f * Degree;
            const ImVec2 middle(stage.at.x + stage.size.x * 0.5f, stage.at.y + stage.size.y * 0.5f);
            const float across = std::cos(degrees * Degree), deep = std::sin(degrees * Degree) * std::tan(HalfLens) / (stage.size.x * 0.5f);
            auto& vertices = ImGui::GetWindowDrawList()->VtxBuffer;
            for (int index = from; index < vertices.Size; ++index) {
                ImVec2& position = vertices[index].pos;
                const float out = position.x - axis, depth = 1 + out * deep;
                position = {middle.x + (axis - middle.x + out * across) / depth, middle.y + (position.y - middle.y) / depth};
            }
        }

        int HudVertexCount() {
            return ImGui::GetWindowDrawList()->VtxBuffer.Size;
        }

        // `turn` turns the picture clockwise about its middle under the outline, in radians.
        void HudPictureWithin(const HudArt::Picture& picture, std::span<const ImVec2> outline, ImVec2 from, ImVec2 to, float alpha, float turn = 0) {
            if (!picture || outline.size() < 3) return;
            auto* draw = ImGui::GetWindowDrawList();
            const ImU32 color = UiColor::ScaleAlpha(IM_COL32_WHITE, alpha * ImGui::GetStyle().Alpha);
            const int count = static_cast<int>(outline.size());
            const ImVec2 middle((from.x + to.x) * 0.5f, (from.y + to.y) * 0.5f);
            const float across = std::cos(turn), down = std::sin(turn);
            draw->PushTexture(picture.texture);
            draw->PrimReserve((count - 2) * 3, count);
            const auto first = static_cast<ImDrawIdx>(draw->_VtxCurrentIdx);
            for (const ImVec2& point : outline) {
                const ImVec2 out(point.x - middle.x, point.y - middle.y);
                draw->PrimWriteVtx(point, {0.5f + (out.x * across + out.y * down) / (to.x - from.x), 0.5f + (out.y * across - out.x * down) / (to.y - from.y)}, color);
            }
            for (int index = 1; index + 1 < count; ++index) {
                draw->PrimWriteIdx(first);
                draw->PrimWriteIdx(static_cast<ImDrawIdx>(first + index));
                draw->PrimWriteIdx(static_cast<ImDrawIdx>(first + index + 1));
            }
            draw->PopTexture();
        }

        // What a movie's clip of the "add" blend shows.
        template<class Draw>
        void Added(Draw&& clip) {
            auto* draw = ImGui::GetWindowDrawList();
            draw->AddCallback(HudArt::AddBlend, nullptr);
            clip();
            draw->AddCallback(HudArt::EndAddBlend, nullptr);
        }

        void HudTextCentered(float middleX, float middleY, float em, const std::string& text, ImU32 color, float alpha = 1, HudFace face = HudFace::SemiBold) {
            HudTextOn(middleX - HudTextWidth(em, text, face) * 0.5f, middleY + 0.28f * em, em, text, color, alpha, face);
        }

        constexpr ImU32 FlameYellow = IM_COL32(0xff, 0xe4, 0x10, 0xff), FlameHollow = IM_COL32(0x29, 0x1d, 0x19, 0xff);

        // Around the middle of the flame's disc, where the game shows it: the movies' own text places are up to 2 off it.
        void FlameCount(ImVec2 middle, float scale, float em, int kills, const NumberStyle& style, float alpha) {
            constexpr float HalfDigit = 0.35f; // In ems.
            // ImGui drops a text's part pixels, so half a pixel more rounds it to the nearest.
            constexpr float ToNearest = 0.5f;
            const std::string count = std::to_string(kills);
            NumberText(middle.x - HudTextWidth(em, count) * 0.5f + ToNearest, middle.y + HalfDigit * em + ToNearest, scale, em, count, style, alpha);
        }

        // UIWorldOverlay's Streak clip, at the bar's right end: the flame pulses and the count over it doesn't.
        void BarStreak(const BarPlace& place, const Playback::StreakShown& streak, float alpha) {
            constexpr float Side = 32, Above = 16, DiscX = 14.5f, DiscY = 20.5f, DiscRadius = 9.3f, CountEm = 18;
            const float k = place.scale, lit = alpha * streak.pulse;
            const ImVec2 from(place.left + place.width, place.top - Above * k), disc(from.x + DiscX * k, from.y + DiscY * k);
            if (const auto flame = HudArt::Get(HudArt::Piece::BarFlame))
                HudPicture(flame, from, {from.x + Side * k, from.y + Side * k}, lit);
            else
                ImGui::GetWindowDrawList()->AddCircleFilled(disc, DiscRadius * k, UiColor::ScaleAlpha(FlameYellow, lit * ImGui::GetStyle().Alpha));
            FlameCount(disc, k, CountEm * k, streak.kills, {.color = HudWhite, .shadow = IM_COL32(0x4b, 0x00, 0x74, 0xff)}, alpha);
        }

        // UIHudTeam's KillStreak clip: a flame, two glows that flicker over it, and the count in its hollow.
        void StreakBadge(ImVec2 middle, float scale, const TeamTile& tile, double clock) {
            constexpr float HalfWidth = 24.5f, HalfHeight = 27.5f, HollowY = 8.5f, CountEm = 16, SmallestCount = 9;
            // Any smaller and a readable count of two digits no longer fits the hollow.
            constexpr float SmallestScale = 0.5f;
            scale = (std::max)(scale, SmallestScale);
            const ImVec2 hollow(middle.x, middle.y + HollowY * scale);
            auto* draw = ImGui::GetWindowDrawList();
            if (const auto flame = HudArt::Get(HudArt::Piece::StreakFlame)) {
                const auto over = [&](const HudArt::Picture& picture, const Playback::StreakGlow& look) {
                    const ImVec2 half(HalfWidth * look.width * scale, HalfHeight * look.height * scale);
                    HudPicture(picture, {middle.x - half.x, middle.y - half.y}, {middle.x + half.x, middle.y + half.y}, look.alpha);
                };

                over(flame, {});
                draw->AddCallback(HudArt::AddBlend, nullptr);
                for (const auto& glow : Playback::StreakGlowsAt(static_cast<std::uint64_t>(tile.player), tile.streak.kills, static_cast<float>(clock)))
                    over(HudArt::Get(HudArt::Piece::StreakGlow), glow);
                draw->AddCallback(HudArt::EndAddBlend, nullptr);
            } else {
                const float alpha = ImGui::GetStyle().Alpha;
                draw->AddCircleFilled(hollow, 16 * scale, UiColor::ScaleAlpha(FlameYellow, alpha));
                draw->AddCircleFilled(hollow, 11 * scale, UiColor::ScaleAlpha(FlameHollow, alpha));
            }

            const float em = (std::max)(SmallestCount, CountEm * scale) * tile.streak.countScale;
            FlameCount(hollow, scale, em, tile.streak.kills, {.color = HudWhite, .glow = IM_COL32(0, 0, 0, 0xff)}, 1);
        }

        // UIHudPlayer's Streak clip, over the right end of the health bar: the count, a faint larger one behind it, and a glow.
        void PanelStreakOver(const HudStage& stage, const Playback::PanelStreak& streak) {
            if (streak.alpha <= 0) return;
            HudPicture(HudArt::Get(HudArt::Piece::PanelStreakGlow), {stage.Left(351.25f), stage.Bottom(838.4f)}, {stage.Left(515.25f), stage.Bottom(1007.4f)}, 0.5f * streak.alpha);
            const auto line = [&](float lineTop, float em, const std::string& text, float alpha) { HudFieldText(stage.Left(355), stage.Left(519), stage.Bottom(lineTop + MovieAscent(HudFace::SemiBold) * em), em * stage.scale, HudAlign::Center, text, HealthWhite, alpha * streak.alpha); };
            const std::string count = std::to_string(streak.kills);
            line(861.85f, 90, count, 0.05f);
            line(888.85f, 54, count, 1);
            line(946.65f, 14, "STREAK", 1);
        }

        // The game counts a tenth of a second less than is left, and shows nothing for that last tenth.
        std::string CooldownText(float left) {
            constexpr float Early = 0.1f, TenthsBelow = 3;
            if (left <= Early) return {};
            char text[16];
            if (left < TenthsBelow)
                std::snprintf(text, sizeof(text), "%.1f", left - Early);
            else
                std::snprintf(text, sizeof(text), "%.0f", std::ceil(left - Early));
            return text;
        }

        void SpectatorName(const Snapshot& s, const HudStage& stage, const Player& player, bool blueTeam) {
            constexpr float Left = -61.75f, Top = 823.45f, Width = 461.85f, Height = 86;
            constexpr float PictureWidth = 314, PictureHeight = 66, GridLeft = 5, GridRight = 4.55f, GridTop = 2.5f, GridBottom = 5.5f;
            if (const auto glow = HudArt::Get(blueTeam ? HudArt::Piece::SpectatorBlue : HudArt::Piece::SpectatorRed)) {
                const std::array<float, 4> xs{Left, Left + GridLeft, Left + Width - GridRight, Left + Width}, ys{Top, Top + GridTop, Top + Height - GridBottom, Top + Height};
                const std::array<float, 4> us{0, GridLeft / PictureWidth, 1 - GridRight / PictureWidth, 1}, vs{0, GridTop / PictureHeight, 1 - GridBottom / PictureHeight, 1};
                const ImU32 color = UiColor::ScaleAlpha(IM_COL32_WHITE, 0.5f * ImGui::GetStyle().Alpha);
                for (std::size_t row = 0; row < 3; ++row)
                    for (std::size_t column = 0; column < 3; ++column)
                        ImGui::GetWindowDrawList()->AddImage(glow.texture, {stage.Left(xs[column]), stage.Bottom(ys[row])}, {stage.Left(xs[column + 1]), stage.Bottom(ys[row + 1])}, {us[column], vs[row]}, {us[column + 1], vs[row + 1]}, color);
            }
            const auto line = [&](float left, float lineTop, float em, const std::string& text, ImU32 color) { HudTextOn(stage.Left(left), stage.Bottom(lineTop + MovieAscent(HudFace::SemiBold) * em), em * stage.scale, text, color); };
            line(22.95f, 837.2f, 18, blueTeam ? "Blue Team" : "Red Team", blueTeam ? IM_COL32(0x80, 0xbf, 0xff, 0xff) : IM_COL32(0xfa, 0x5f, 0x5f, 0xff));
            Audience::DrawName(ImGui::GetWindowDrawList(), PlayerNames(s, player), [&](const char* name) { line(27.95f, 854.2f, 22, name, IM_COL32_WHITE); });
        }

        void SceneLayer(const SceneStage& stage, const HudArt::MovieLayer& layer, float dx = 0, float dy = 0, float alpha = 1) {
            std::optional<ImRect> clip;
            if (layer.clip) clip = ImRect(stage.At((*layer.clip)[0], (*layer.clip)[1]), stage.At((*layer.clip)[2], (*layer.clip)[3]));
            HudPicture(layer.picture, stage.At(layer.left + dx, layer.top + dy), stage.At(layer.left + dx + layer.picture.width, layer.top + dy + layer.picture.height), alpha, false, clip);
        }

        // What a mask leaves of a layer from one place across the stage to another.
        void SpanLayer(const SceneStage& stage, const HudArt::MovieLayer& layer, float left, float right, float alpha = 1) {
            const ImVec2 from = stage.At(layer.left, layer.top), to = stage.At(layer.left + layer.picture.width, layer.top + layer.picture.height);
            HudPicture(layer.picture, from, to, alpha, false, ImRect(stage.At(left, 0).x, from.y, stage.At(right, 0).x, to.y));
        }

        void SceneOutlines(const SceneStage& stage, const std::vector<MovieArt::Outline>& outlines, float shown = 1) {
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = shown * ImGui::GetStyle().Alpha;
            std::vector<ImVec2> points;
            for (const auto& outline : outlines) {
                const ImU32 color = ImGui::ColorConvertFloat4ToU32({outline.color[0], outline.color[1], outline.color[2], outline.color[3] * alpha});
                if (outline.points.size() < 2 || !(color & IM_COL32_A_MASK)) continue;
                points.clear();
                for (const auto& [x, y] : outline.points)
                    points.push_back(stage.At(x, y));
                if (outline.width <= 0)
                    draw->AddConcavePolyFilled(points.data(), static_cast<int>(points.size()), color);
                else
                    draw->AddPolyline(points.data(), static_cast<int>(points.size()), color, outline.closed ? ImDrawFlags_Closed : ImDrawFlags_None, (std::max)(1.0f, outline.width * stage.k));
            }
        }

        void SceneText(const SceneStage& stage, float left, float right, float lineTop, float em, HudAlign align, const std::string& text, ImU32 color, HudFace face) {
            HudFieldText(stage.At(left, 0).x, stage.At(right, 0).x, stage.At(0, lineTop + MovieAscent(face) * em).y, em * stage.k, align, text, color, 1, face);
        }

        void BinocularsOverlay(const BinocularsView& view, ImVec2 at, ImVec2 size) {
            namespace Parts = MovieArt::BinocularsParts;
            const auto layers = HudArt::MovieLayers(MovieArt::Art::Binoculars);
            if (layers.empty()) return;
            const SceneStage stage = FitTall(at, size);
            const bool locked = view.Locked();
            const int lockedFrame = locked ? 1 : 0;
            // m_ReticuleArrowPositions: from where each arrow is placed to where a lock puts it.
            constexpr std::array<ImVec2, 4> InnerLocked{{{36, 36}, {-36, 36}, {-36, -36}, {36, -36}}}, OuterLocked{{{43, 43}, {-43, 43}, {-43, -43}, {43, -43}}};
            const float closed = locked ? view.arrowsMoved : 1 - view.arrowsMoved;
            // The scene puts the notches at yaw * 0.015 - 1000 in HeadingMeter; the movie places them at -350.
            const float notches = static_cast<float>(view.yaw) * 0.015f - 1000 + 350;
            constexpr float DurationLeft = 701, DurationWidth = 517;
            for (const auto& layer : layers) {
                const int part = layer.part;
                if (part == Parts::Notches) {
                    SceneLayer(stage, layer, notches);
                } else if (part >= Parts::BarrageFrame0 && part <= Parts::BarrageFrame2) {
                    if (layer.frame == (part - Parts::BarrageFrame0 < view.shellsUsed ? 1 : 0)) SceneLayer(stage, layer);
                } else if (part >= Parts::InnerArrow0 && part <= Parts::OuterArrow3) {
                    const int arrow = (part - Parts::InnerArrow0) / 2;
                    const ImVec2 lockedAt = (part - Parts::InnerArrow0) % 2 == 0 ? InnerLocked[static_cast<std::size_t>(arrow)] : OuterLocked[static_cast<std::size_t>(arrow)];
                    if (layer.frame == lockedFrame) SceneLayer(stage, layer, lockedAt.x * closed, lockedAt.y * closed);
                } else if (part == Parts::Reticule) {
                    if (layer.frame == lockedFrame) SceneLayer(stage, layer);
                } else if (part == Parts::Refire) {
                    // RefireMask, mirrored about the stage's middle, shows a wedge of the ring from 12 o'clock anticlockwise,
                    // as wide as the share of the wait left.
                    constexpr float MaskX = 960.5f, MaskY = 539.5f, Reach = 110, Up = -1.5707963f, Turn = 6.2831853f;
                    if (view.refire <= 0) continue;
                    std::vector<ImVec2> wedge{stage.At(MaskX, MaskY)};
                    const int steps = (std::max)(2, static_cast<int>(std::ceil(view.refire * 64)));
                    for (int step = 0; step <= steps; ++step) {
                        const float angle = Up - view.refire * Turn * static_cast<float>(step) / static_cast<float>(steps);
                        wedge.push_back(stage.At(MaskX + std::cos(angle) * Reach, MaskY + std::sin(angle) * Reach));
                    }
                    HudPictureWithin(layer.picture, wedge, stage.At(layer.left, layer.top), stage.At(layer.left + layer.picture.width, layer.top + layer.picture.height), 1);
                } else if (part == Parts::DurationMeter) {
                    SpanLayer(stage, layer, DurationLeft, DurationLeft + DurationWidth * view.timeLeft);
                } else if (part == Parts::DurationMeterCap) {
                    SceneLayer(stage, layer, DurationWidth * (view.timeLeft - 1));
                } else {
                    SceneLayer(stage, layer);
                }
            }
            constexpr ImU32 MeterBlue = IM_COL32(0x00, 0x6c, 0xab, 0xff), StatusTeal = IM_COL32(0x00, 0xcf, 0xa1, 177), StatusLocked = IM_COL32(0x00, 0xff, 0xc6, 0xff);
            char text[48];
            std::snprintf(text, sizeof(text), "RANGE: %.1fM", view.range);
            SceneText(stage, 719.45f, 835.95f, 255.3f, 14, HudAlign::Left, text, MeterBlue, HudFace::Regular);
            std::snprintf(text, sizeof(text), "%.2f\xC2\xB0", static_cast<float>(view.yaw) * 360.0f / 65536.0f);
            SceneText(stage, 912, 1008, 254.7f, 14, HudAlign::Center, text, MeterBlue, HudFace::Regular);
            std::snprintf(text, sizeof(text), "TARGETS: %d", view.target ? 1 : 0);
            SceneText(stage, 1088.95f, 1200.45f, 254.7f, 14, HudAlign::Right, text, MeterBlue, HudFace::Regular);
            SceneText(stage, 809, 1111.95f, 717.7f, 26, HudAlign::Center, locked ? "STAY ON TARGET" : "NO TARGET", locked ? StatusLocked : StatusTeal, HudFace::SemiBold);
        }

        void SevenOverlay(const SevenView& view, ImVec2 at, ImVec2 size) {
            namespace Parts = MovieArt::SevenParts;
            constexpr int Modes = 3;
            const auto layers = HudArt::MovieLayers(MovieArt::Art::SevenUlt);
            if (layers.empty()) return;
            const SceneStage stage = FitTall(at, size);
            // Fire[i] goes to its second frame for the mode in use and its third for the next one.
            const auto frameOf = [&view](int mode) { return mode == view.fireMode ? 1 : mode == (view.fireMode + 1) % Modes ? 2 : 0; };
            for (const auto& layer : layers) {
                if (layer.part == Parts::Shadow || layer.part == Parts::Eye) {
                    if (view.ult) SceneLayer(stage, layer);
                } else if (layer.part == Parts::CircleTarget) {
                    if (view.ult && layer.frame == view.circleFrame && layer.outlines) SceneOutlines(stage, *layer.outlines);
                } else if (layer.part >= Parts::Fire2 && layer.part <= Parts::Fire0) {
                    if (!view.ult && layer.frame == frameOf(Parts::Fire0 - layer.part)) SceneLayer(stage, layer);
                }
            }
            if (view.ult) return;
            // SevenFireMode's TF, in SevenFireMode at (958.15, 610.55) scaled 0.775.
            constexpr std::array<const char*, Modes> Names{"Burst", "Mag Dump", "Automatic"};
            constexpr float Scale = 0.775f, X = 958.15f, Y = 610.55f;
            SceneText(stage, X - 141.9f * Scale, X + 143.1f * Scale, Y + 6.5f * Scale, 14 * Scale, HudAlign::Center, Names[static_cast<std::size_t>(std::clamp(view.fireMode, 0, Modes - 1))], IM_COL32_WHITE, HudFace::Regular);
        }

        void WedgeLayer(const SceneStage& stage, const HudArt::MovieLayer& layer, const GaugeView::Wedge& wedge, float alpha) {
            constexpr float Degree = IM_PI / 180, StepDegrees = 4;
            std::array<ImVec2, 2 + static_cast<std::size_t>(360 / StepDegrees)> points;
            points[0] = stage.At(wedge.x, wedge.y);
            const int steps = std::clamp(static_cast<int>(std::ceil((wedge.to - wedge.from) / StepDegrees)), 1, static_cast<int>(points.size()) - 2);
            for (int step = 0; step <= steps; ++step) {
                const float angle = std::lerp(wedge.from, wedge.to, static_cast<float>(step) / static_cast<float>(steps)) * Degree;
                points[static_cast<std::size_t>(step) + 1] = stage.At(wedge.x + std::sin(angle) * wedge.reach, wedge.y - std::cos(angle) * wedge.reach);
            }
            HudPictureWithin(layer.picture, std::span(points).first(static_cast<std::size_t>(steps) + 2), stage.At(layer.left, layer.top), stage.At(layer.left + layer.picture.width, layer.top + layer.picture.height), alpha);
        }

        void GaugeOverlay(const GaugeView& gauge, ImVec2 at, ImVec2 size) {
            const SceneStage stage = gauge.art == MovieArt::Art::ShieldBar ? FitWhole(at, size) : FitTall(at, size);
            for (const auto& layer : HudArt::MovieLayers(gauge.art)) {
                if (layer.part < 0) SceneLayer(stage, layer, 0, 0, gauge.alpha);
                for (const GaugeView::Part& shown : std::span(gauge.parts).first(gauge.count)) {
                    if (shown.part != layer.part || shown.frame != layer.frame) continue;
                    const float alpha = shown.alpha * gauge.alpha;
                    if (shown.wedge)
                        WedgeLayer(stage, layer, *shown.wedge, alpha);
                    else if (shown.span)
                        SpanLayer(stage, layer, shown.span->left, shown.span->right, alpha);
                    else
                        SceneLayer(stage, layer, 0, 0, alpha);
                }
            }
        }

        // UIScene_UIHudKoga: a box is dark while it is empty, purple up to a light while it fills, and orange once it is full.
        void EnergyOverlay(const EnergyView& energy, double clock, ImVec2 at, ImVec2 size) {
            namespace Parts = MovieArt::EnergyParts;
            const auto layers = HudArt::MovieLayers(MovieArt::Art::Energy);
            if (layers.empty()) return;

            // The movie's bent boxes: where each starts, the height of its upper edge there, of the point that bends it and at
            // its end, and how far its light lies from the first box's.
            struct Box {
                float left;
                float start;
                float bend;
                float end;
                float lightDown;
            };
            constexpr std::array<Box, EnergyView::Boxes> Boxes{{
                {828.8f, 743.8f, 730.2f, 725, 0},
                {920, 723.6f, 719.8f, 723.3f, -10},
                {1011.2f, 724.6f, 729.5f, 742.8f, 2.4f},
            }};
            constexpr float Width = 80;
            constexpr float Height = 16.2f;
            constexpr float FillAlpha = 0.66f;
            constexpr float LightReach = 0.07f; // Beyond the fill's end, of the width.
            constexpr float Least = 0.0001f;
            constexpr int PartsPerBox = Parts::Box1;
            constexpr int FlickerFrames = 24;
            const int flicker = static_cast<int>(std::fmod(clock * EnergyView::FramesPerSecond, FlickerFrames));
            const SceneStage stage = FitTall(at, size);

            // One of the first box's pictures moved to where this box is filled to, as far as the box shows it.
            const auto within = [&stage, &Boxes](const Box& box, const HudArt::MovieLayer& layer, float filled, float shownTo) {
                constexpr int Columns = 5;
                const auto corner = [&](float share, float down) {
                    const float back = 1 - share;
                    return stage.At(box.left + Width * share, back * back * box.start + 2 * back * share * box.bend + share * share * box.end + down);
                };
                const float left = layer.left + box.left - Boxes[0].left - Width * (1 - filled), top = layer.top + box.lightDown;
                for (int column = 0; column < Columns; ++column) {
                    const float from = shownTo * static_cast<float>(column) / Columns, to = shownTo * static_cast<float>(column + 1) / Columns;
                    const std::array<ImVec2, 4> outline{corner(from, 0), corner(to, 0), corner(to, Height), corner(from, Height)};
                    HudPictureWithin(layer.picture, outline, stage.At(left, top), stage.At(left + layer.picture.width, top + layer.picture.height), 1);
                }
            };

            for (int index = 0; index < EnergyView::Boxes; ++index) {
                const Box& box = Boxes[static_cast<std::size_t>(index)];
                const float filled = std::clamp(energy.filled - static_cast<float>(index), 0.0f, 1.0f);
                const bool full = filled >= 1 - Least, filling = !full && filled > Least;
                // The movie's third box has the filling boxes' light when it is full too.
                const bool fullLight = full && index != EnergyView::Boxes - 1, fillingLight = filling || (full && !fullLight);
                for (const auto& layer : layers) {
                    const int part = layer.part, own = part - index * PartsPerBox;
                    if (own == Parts::Box0) {
                        if (layer.frame == (full ? 1 : 0)) SceneLayer(stage, layer);
                    } else if (own == Parts::Fill0) {
                        const ImRect shown(stage.At(box.left, layer.top), stage.At(box.left + Width * filled, layer.top + layer.picture.height));
                        if (filling) HudPicture(layer.picture, stage.At(layer.left, layer.top), stage.At(layer.left + layer.picture.width, layer.top + layer.picture.height), FillAlpha, false, shown);
                    } else if (own == Parts::Pulse0) {
                        if (layer.frame == energy.pulses[static_cast<std::size_t>(index)]) SceneLayer(stage, layer);
                    } else if (part == Parts::FillingFlicker || part == Parts::FullFlicker) {
                        if ((part == Parts::FullFlicker ? fullLight : fillingLight) && layer.frame == flicker) Added([&] { within(box, layer, filled, filled); });
                    } else if (part == Parts::FillingLight || part == Parts::FullLight) {
                        if (part == Parts::FullLight ? fullLight : fillingLight) within(box, layer, filled, (std::min)(filled + LightReach, 1.0f));
                    }
                }
            }
        }

        // How far one of the game's own HUD tweens is, 0 to 1: they ease out.
        float Tweened(float since, float seconds) {
            const float share = std::clamp(since / seconds, 0.0f, 1.0f);
            return share * (2 - share);
        }

        // The places are the movie's, and what changes, from what and by when the scene's own code's. `ammo` is negative when
        // it isn't known.
        void SniperOverlay(const SniperMarks& marks, int ammo, ImVec2 at, ImVec2 size) {
            namespace Parts = MovieArt::SniperParts;
            // What the skins differ in: how large the frame starts and a shot makes it, and from and to which size the sign of a
            // full charge grows.
            struct Look {
                ImVec2 frameMiddle, readyMiddle;
                float openingFrame, shotFrame, readyFrom, readyGrown;
            };
            constexpr Look Usual{{960, 534.7f}, {960, 533.7f}, 800 / 1035.6f, 1060 / 1035.6f, 1, 3}, Valentina{{960, 536}, {960.8f, 525.7f}, 0.85f, 1.05f, 0.5f, 1};
            const Look& look = marks.valentina ? Valentina : Usual;
            const auto layers = HudArt::MovieLayers(marks.valentina ? MovieArt::Art::ValentinaScope : MovieArt::Art::SniperScope);
            if (layers.empty()) return;
            constexpr float OpeningSeconds = 0.25f;
            constexpr float PinsAfter = 0.15f, OpeningPins = 400.0f / 960, PinSeconds = 0.1f, PinAlpha = 0.5f;
            constexpr float ShotSeconds = 0.15f, ShotCharge = 400.0f / 230;
            constexpr std::array<float, 4> ChargedBy{0.15f, 0.4f, 0.65f, 0.9f};
            constexpr float ChevronSeconds = 0.15f, ChevronWay = 54;
            constexpr float ReadySeconds = 0.25f;
            constexpr int RoundsPerBullet = 4;
            constexpr float SpentSeconds = 0.25f, SpentGrown = 2;

            const SceneStage stage = FitTall(at, size);
            const auto grownAbout = [&stage](float x, float y, float scale) { return SceneStage{stage.left + x * stage.k * (1 - scale), stage.top + y * stage.k * (1 - scale), stage.k * scale}; };
            const float shown = marks.closed >= 0 ? 1 - marks.closed / SniperMarks::ClosingSeconds : (std::min)(marks.opened / SniperMarks::ClosingSeconds, 1.0f);
            // A shot moves the frame out and back in, and throws the chevrons outward.
            const float opened = Tweened(marks.opened, OpeningSeconds);
            const float kick = marks.shot < 0 ? 0 : Tweened(marks.shot, ShotSeconds) - Tweened(marks.shot - ShotSeconds, ShotSeconds);
            const float thrown = marks.shot < 0 || (marks.charging >= 0 && marks.charging < marks.shot) ? 0 : Tweened(marks.shot, ShotSeconds);
            const float ready = marks.charging - marks.chargeSeconds;
            const int spentBullet = ammo >= 0 && marks.shot >= 0 && marks.shot < SpentSeconds ? (ammo + RoundsPerBullet - 1) / RoundsPerBullet : -1;

            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * std::clamp(shown, 0.0f, 1.0f));
            for (const auto& layer : layers) {
                const int part = layer.part;
                if (part >= Parts::Pins0 && part <= Parts::Pins3) {
                    const float since = marks.opened - PinsAfter;
                    SceneLayer(grownAbout(960, 533.8f, std::lerp(OpeningPins, 1.0f, Tweened(since, OpeningSeconds))), layer, 0, 0, PinAlpha * Tweened(since - PinSeconds * static_cast<float>(part - Parts::Pins0), PinSeconds));
                } else if (part == Parts::Frame) {
                    SceneLayer(grownAbout(look.frameMiddle.x, look.frameMiddle.y, std::lerp(look.openingFrame, 1.0f, opened) * std::lerp(1.0f, look.shotFrame, kick)), layer, 0, 0, opened);
                } else if (part >= Parts::Bullet0 && part <= Parts::Bullet5) {
                    const int bullet = part - Parts::Bullet0, left = ammo < 0 ? RoundsPerBullet : ammo - RoundsPerBullet * bullet;
                    const bool spent = bullet == spentBullet;
                    if (left < 1 && !spent) continue;
                    if (layer.frame != (std::min)(spent ? left + RoundsPerBullet : left, RoundsPerBullet) - 1) continue;
                    const float gone = spent ? Tweened(marks.shot, SpentSeconds) : 0;
                    SceneLayer(grownAbout(layer.left + layer.picture.width * 0.5f, layer.top + layer.picture.height * 0.5f, std::lerp(1.0f, SpentGrown, gone)), layer, 0, 0, 1 - gone);
                } else if (part >= Parts::ChargeLeft0 && part <= Parts::ChargeRight3) {
                    const bool right = part >= Parts::ChargeRight0;
                    const int chevron = part - (right ? Parts::ChargeRight0 : Parts::ChargeLeft0);
                    const float since = marks.charging - ChargedBy[static_cast<std::size_t>(chevron)] * marks.chargeSeconds;
                    if (marks.chargeSeconds <= 0 || since < 0 || thrown >= 1) continue;
                    const float come = Tweened(since, ChevronSeconds);
                    SceneLayer(grownAbout(right ? 1365.0f : 555.0f, 535.75f, std::lerp(1.0f, ShotCharge, thrown)), layer, ChevronWay * (1 - come) * (right ? 1 : -1), 0, come * (1 - thrown));
                } else if (part == Parts::Ready) {
                    if (marks.chargeSeconds <= 0 || ready < 0 || ready >= ReadySeconds) continue;
                    const float grown = Tweened(ready, ReadySeconds);
                    const SceneStage about = grownAbout(look.readyMiddle.x, look.readyMiddle.y, std::lerp(look.readyFrom, look.readyGrown, grown));
                    if (layer.outlines)
                        SceneOutlines(about, *layer.outlines, 1 - grown);
                    else
                        SceneLayer(about, layer, 0, 0, 1 - grown);
                } else {
                    SceneLayer(stage, layer);
                }
            }
            ImGui::PopStyleVar();
        }

        void ScopeOverlay(MovieArt::Art scope, ImVec2 at, ImVec2 size) {
            const SceneStage stage = FitTall(at, size);
            for (const auto& layer : HudArt::MovieLayers(scope))
                SceneLayer(stage, layer);
        }

    } // namespace

    void EyeOverlays(const FightPicture& picture, ImVec2 at, ImVec2 size) {
        ImGui::GetWindowDrawList()->PushClipRect(at, {at.x + size.x, at.y + size.y}, true);
        HudPart(picture.hudShown, 0, {}, [&] {
            if (picture.sniper)
                SniperOverlay(*picture.sniper, picture.hud && picture.hud->state && picture.hud->ammoRecorded ? (std::max)(0, static_cast<int>(picture.hud->state->ammo)) : -1, at, size);
            else if (picture.scope)
                ScopeOverlay(*picture.scope, at, size);
            if (picture.binoculars) BinocularsOverlay(*picture.binoculars, at, size);
            if (picture.seven) SevenOverlay(*picture.seven, at, size);
            if (picture.gauge) GaugeOverlay(*picture.gauge, at, size);
            if (picture.energy) EnergyOverlay(*picture.energy, picture.clock, at, size);
        });
        ImGui::GetWindowDrawList()->PopClipRect();
    }

    namespace {
        // The panel's tick for Lillith's blood bubbles: nine pictures of four frames each at 30 a second.
        HudArt::Piece BloodTick(double clock) {
            constexpr int Pictures = static_cast<int>(HudArt::Piece::TickBloodLast) - static_cast<int>(HudArt::Piece::TickBlood) + 1;
            constexpr double PicturesPerSecond = 30.0 / 4;
            const int picture = static_cast<int>(std::fmod(clock * PicturesPerSecond, static_cast<double>(Pictures)));
            return static_cast<HudArt::Piece>(static_cast<int>(HudArt::Piece::TickBlood) + picture);
        }

        // White, with a glow of the bar's colour before it, at the end of what is left. It breathes over 32 frames at 30 a second.
        void HealthTip(const HudStage& stage, const Playback::BarShape& shape, float left, float width, double clock) {
            using HudArt::Piece;
            constexpr float Top = 969, GlowTop = 978.8f, GlowLeft = -14.5f, GlowWidth = 24, GlowHeight = 41, Left = -9, Width = 15, Height = 61;
            constexpr double Period = 32.0 / 30;
            constexpr float Faded = 0.4f;
            const float alpha = 1 - Faded * (1 - std::abs(static_cast<float>(std::fmod(clock, Period) / Period) * 2 - 1));
            const float x = left + width * (shape.health + shape.blood + shape.shield);
            const auto part = [&](Piece piece, float from, float top, float wide, float tall) { HudPicture(HudArt::Get(piece), {stage.Left(x + from), stage.Bottom(top)}, {stage.Left(x + from + wide), stage.Bottom(top + tall)}, alpha); };
            part(Piece::HealthTip, Left, Top, Width, Height);
            part(shape.shield > 0 ? Piece::HealthTipShield : shape.low ? Piece::HealthTipRed : Piece::HealthTipBlue, GlowLeft, GlowTop, GlowWidth, GlowHeight);
        }

        // Under the bar, a line with crossed swords at its end.
        void CombatBarOver(const HudStage& stage, const FightHud::CombatBar& bar) {
            using HudArt::Piece;
            constexpr float MaskLeft = 98, MaskWidth = 300;
            constexpr ImU32 Green = IM_COL32(0, 254, 186, 255);
            const auto at = [&](float x, float y) { return ImVec2(stage.Left(x), stage.Bottom(y)); };
            HudPicture(HudArt::Get(Piece::CombatTrack), at(100, 1034.6f), at(397, 1053.6f), bar.alpha);
            HudPicture(HudArt::Get(Piece::CombatFill), at(100, 1034.6f), at(395, 1051.6f), bar.alpha, false, ImRect(at(MaskLeft, 1030), at(MaskLeft + MaskWidth * bar.share, 1060)));
            if (const auto sign = HudArt::Get(Piece::CombatSign)) ImGui::GetWindowDrawList()->AddImage(sign.texture, at(402.8f, 1031.2f), at(418.8f, 1046.4f), {0, 0}, {1, 1}, UiColor::ScaleAlpha(Green, bar.alpha * ImGui::GetStyle().Alpha));
        }

        // UIHudSkills's GenericMark_Player: three places beside the panel and three over those. All are read off the first.
        void MarkSigns(const HudStage& stage, std::span<const FightHud::Mark> marks) {
            namespace Parts = MovieArt::PlayerMarksParts;
            constexpr float Left = 389.1f, Top = 719.2f, Scale = 0.964f, FramesPerSecond = 30;
            // The mark each part after the signs' own belongs to, and the pictures of its loop.
            struct Loop {
                int type = 0, frames = 1;
            };
            static constexpr std::array<Loop, Parts::Count - 1> Loops{{{2, 29}, {9, 35}, {5, 35}, {6, 13}}};
            constexpr std::array<ImVec2, 6> FromFirst{{{0, 0}, {71.4f, 0}, {143.7f, 0}, {27, -64.35f}, {99.35f, -64.35f}, {171.45f, -64.35f}}};
            if (std::ranges::all_of(marks, [](const FightHud::Mark& mark) { return !mark.type; })) return;

            for (const auto& layer : HudArt::MovieLayers(MovieArt::Art::PlayerMarks)) {
                for (std::size_t place = 0; place < marks.size(); ++place) {
                    const FightHud::Mark& mark = marks[place];
                    const Loop loop = layer.part == Parts::Sign ? Loop{mark.type} : Loops[static_cast<std::size_t>(layer.part - 1)];
                    const int frame = layer.part == Parts::Sign ? mark.type - 1 : static_cast<int>(mark.age * FramesPerSecond) % loop.frames;
                    if (mark.type != loop.type || layer.frame != frame) continue;
                    const float left = Left + Scale * (layer.left + FromFirst[place].x), top = Top + Scale * (layer.top + FromFirst[place].y);
                    HudPicture(layer.picture, {stage.Left(left), stage.Bottom(top)}, {stage.Left(left + Scale * layer.picture.width), stage.Bottom(top + Scale * layer.picture.height)});
                }
            }
        }

        // Raum's soul armour: ticks in a dark box over the right of the health bar.
        void ArmorBar(const HudStage& stage, const Playback::PanelBar& bar, double clock) {
            constexpr float Left = 285, Top = 964.6f, Width = 201, Height = 59 * 0.425f;
            const auto at = [&](float x, float y) { return ImVec2(stage.Left(x), stage.Bottom(y)); };
            ImGui::GetWindowDrawList()->AddRectFilled(at(283, Top), at(485, 991.6f), UiColor::ScaleAlpha(IM_COL32(0, 0, 0, 204), ImGui::GetStyle().Alpha));
            const ImRect left(at(284, 965.6f), at(284 + (std::max)(1.0f, Width * bar.armor), 990.6f));
            const auto tick = HudArt::Get(BloodTick(clock));
            const float each = Width / static_cast<float>(bar.armorTicks);
            for (int index = 0; index < bar.armorTicks; ++index)
                HudPicture(tick, at(Left + std::floor(each * static_cast<float>(index)), Top), at(Left + std::floor(each * static_cast<float>(index + 1)), Top + Height), 1, false, left);
        }

        bool PlayerPanelArt(const Snapshot& s, const HudStage& stage, const Player& player, const FightHud& hud, bool blueTeam, double clock) {
            using HudArt::Piece;
            const Playback::BarShape& shape = hud.bar.shape;
            const auto health = HudArt::Get(shape.low ? Piece::TickLow : Piece::TickBlue), frame = HudArt::Get(Piece::PlayerFrame);
            if (!health || !frame) return false;
            const float k = stage.scale;
            const auto at = [&](float x, float y) { return ImVec2(stage.Left(x), stage.Bottom(y)); };
            const int turnFrom = HudVertexCount();
            PanelStreakOver(stage, hud.streak);
            HudPicture(HudArt::Get(Piece::PlayerPlate), at(55, 1021.6f), at(482, 1061.6f), 0.85f);
            if (const ImTextureID portrait = ChampionPortraits::Get(player.champion)) ImGui::GetWindowDrawList()->AddImage(portrait, at(55, 921.6f), at(155, 1021.6f), {0, 0}, {1, 1}, UiColor::ScaleAlpha(IM_COL32_WHITE, ImGui::GetStyle().Alpha));
            HudPicture(frame, at(45, 919.6f), at(164, 1047.6f));

            // One tick per 250 of the game's sum, each the 26 by 59 picture stretched to its share of the width.
            if (shape.ticks > 0) {
                constexpr float Left = 161, Width = 315, Top = 969.6f, Height = 59;
                // Low health pulses in 34 frames at 30 a second: bright within 11, dark again from the 20th to the 33rd.
                const float beat = static_cast<float>(std::fmod(clock * 30, 34.0));
                const float bright = shape.low ? std::clamp((std::min)(beat / 11, (32 - beat) / 13), 0.0f, 1.0f) : 1;
                const auto ticks = static_cast<float>(shape.ticks);
                const std::array<float, 5> ends = shape.Ends();
                const std::array<HudArt::Picture, 3> parts{health, HudArt::Get(BloodTick(clock)), HudArt::Get(Piece::TickShield)};
                for (int index = 0; index < shape.ticks; ++index) {
                    const float first = static_cast<float>(index) / ticks, last = first + 1 / ticks;
                    const ImVec2 from = at(Left + Width * first, Top), to = at(Left + Width * last, Top + Height);
                    const auto x = [&](float share) { return stage.Left(Left + Width * share); };
                    float start = first;
                    if (shape.low) HudPicture(HudArt::Get(Piece::TickLowDark), from, to, 1, false, ImRect(from, {x(std::clamp(shape.health, first, last)), to.y}));
                    for (std::size_t part = 0; part < parts.size(); ++part) {
                        const float end = std::clamp(ends[part], first, last);
                        if (end > start) HudPicture(parts[part], from, to, part == 0 ? bright : 1, false, ImRect({x(start), from.y}, {x(end), to.y}));
                        start = (std::max)(start, end);
                    }
                    if (start < last) HudPicture(HudArt::Get(Piece::TickEmpty), from, to, 1, false, ImRect({x(start), from.y}, to));
                }
                HealthTip(stage, shape, Left, Width, clock);
            }
            if (hud.bar.armorTicks) ArmorBar(stage, hud.bar, clock);

            // The movie's Now and Max fields, as placed in the panel's group at (55, 1021.65), and over them the pair Torvald alone has.
            const auto field = [&](float left, float right, float lineTop, float em, HudAlign align, const std::string& text, ImU32 color) { HudFieldText(stage.Left(left), stage.Left(right), stage.Bottom(lineTop + MovieAscent(HudFace::SemiBold) * em), em * k, align, text, color); };
            HudPicture(HudArt::Get(Piece::HealthMark), at(170, 936.6f), at(199, 965.6f));
            field(180.55f, 296.55f, 931.6f, 31, HudAlign::Right, std::to_string(hud.bar.points), HealthWhite);
            field(300, 396, 943.65f, 18, HudAlign::Left, "/ " + std::to_string(hud.bar.most), HealthWhite);
            if (hud.vitals->shield > 0 && player.champion == "Torvald") {
                HudPicture(HudArt::Get(Piece::ShieldMark), at(178.2f, 913.2f), at(191.7f, 934.95f));
                field(179.6f, 295.6f, 909.2f, 24, HudAlign::Right, std::to_string(hud.vitals->shield), ShieldGold);
                if (hud.vitals->maxShield > 0) field(301.6f, 397.6f, 916.2f, 16, HudAlign::Left, "/ " + std::to_string(hud.vitals->maxShield), ShieldGold);
            }
            if (hud.combat) CombatBarOver(stage, *hud.combat);
            SpectatorName(s, stage, player, blueTeam);
            if (!hud.area.empty()) field(46, 398.6f, 890.65f, 16, HudAlign::Left, std::string(hud.area), IM_COL32(0xcc, 0xcc, 0xcc, 0xff));
            TurnSince(turnFrom, stage, stage.Left(55), 28);
            MarkSigns(stage, hud.marks);
            return true;
        }

        void AbilityKey(const HudStage& stage, float left, float right, float baseline, float em, const char* key, float alpha) {
            const float pixels = em * stage.scale;
            if (pixels >= AbilityBar::SmallestKey) HudFieldText(stage.Middle(left), stage.Middle(right), stage.Bottom(baseline), pixels, HudAlign::Center, key, HudWhite, alpha);
        }

        void MouseKey(const HudStage& stage, float middleX, float middleY, bool rightButton, float shown) {
            const float k = stage.scale, alpha = shown * ImGui::GetStyle().Alpha;
            if (AbilityBar::SmallestKey > 18 * k) return;
            auto* draw = ImGui::GetWindowDrawList();
            const ImVec2 middle(stage.Middle(middleX), stage.Bottom(middleY)), radius(6 * k, 9.45f * k);
            constexpr float Up = -IM_PI * 0.5f;
            draw->AddEllipseFilled(middle, radius, UiColor::ScaleAlpha(IM_COL32(0xee, 0xee, 0xee, 0xff), alpha), 0, 24);
            draw->PathLineTo(middle);
            draw->PathEllipticalArcTo(middle, radius, 0, rightButton ? Up : 2 * Up, rightButton ? 0 : Up, 8);
            draw->PathFillConvex(UiColor::ScaleAlpha(IM_COL32(0x66, 0x66, 0x66, 0xff), alpha));
            draw->AddEllipse(middle, radius, UiColor::ScaleAlpha(IM_COL32(0, 0, 0, 0x7f), alpha), 0, 24, (std::max)(1.0f, k));
        }

        void CastBars(const HudStage& stage, const FightHud& hud) {
            if (hud.castBars.empty()) return;
            HudArt::RequestMovieArt(MovieArt::Art::CastBar);
            const auto layers = HudArt::MovieLayers(MovieArt::Art::CastBar);
            constexpr float Lowest = 800, Apart = 45, TrackLeft = -200.25f, TrackTop = 29.75f, TrackWidth = 400.5f, TrackHeight = 12.5f;
            constexpr float FillLeft = -199, FillTop = 31, FillWidth = 398, FillHeight = 10, LineTop = 2, Em = 18;
            constexpr ImU32 Bone = IM_COL32(0xec, 0xe6, 0xda, 0xff);
            const float alpha = ImGui::GetStyle().Alpha;
            auto* draw = ImGui::GetWindowDrawList();
            for (std::size_t index = 0; index < hud.castBars.size(); ++index) {
                const FightHud::CastBar& bar = hud.castBars[index];
                const float top = Lowest - Apart * static_cast<float>(index), share = std::clamp(bar.share, 0.0f, 1.0f);
                const auto at = [&](float x, float y) { return ImVec2(stage.Middle(960 + x), stage.Bottom(top + y)); };
                if (layers.empty()) {
                    draw->AddRectFilled(at(TrackLeft, TrackTop), at(TrackLeft + TrackWidth, TrackTop + TrackHeight), UiColor::ScaleAlpha(IM_COL32(0x11, 0x11, 0x11, 0xb0), alpha));
                    draw->AddRectFilled(at(FillLeft, FillTop), at(FillLeft + FillWidth * share, FillTop + FillHeight), UiColor::ScaleAlpha(Bone, alpha));
                }
                for (const auto& layer : layers) {
                    // The fill is squeezed toward its own left edge, as setting its width does.
                    const float squeeze = layer.index == 0 ? share : 1.0f;
                    HudPicture(layer.picture, at(FillLeft + (layer.left - FillLeft) * squeeze, layer.top), at(FillLeft + (layer.left + layer.picture.width - FillLeft) * squeeze, layer.top + layer.picture.height));
                }
                std::string name(LocalAnticheat::DeviceCatalogue::NameFor(bar.device));
                std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
                HudFieldText(stage.Middle(960 - 200), stage.Middle(960 + 200), stage.Bottom(top + LineTop + MovieAscent(HudFace::SemiBold) * Em), Em * stage.scale, HudAlign::Center, name, Bone);
            }
        }

        // UIHudDebuff's signs: an icon in a ring with its name under it, and round it an arc that is open below, whose white
        // part draws back to its lower left end as the time runs out.
        void StatusSigns(const HudStage& stage, std::span<const FightHud::StatusSign> signs) {
            constexpr float Row = 308, IconRadius = 50, ArcRadius = 58, NameTop = 22, Em = 28;
            constexpr float Degree = IM_PI / 180, ArcFrom = 157.7f * Degree, ArcTo = 382.3f * Degree, NoneLeft = 154 * Degree, WholeSweep = 235 * Degree;
            constexpr ImU32 Rim = IM_COL32(0x33, 0x33, 0x33, 0xff), Track = IM_COL32(0x99, 0x99, 0x99, 0xff);
            const float k = stage.scale;
            auto* draw = ImGui::GetWindowDrawList();
            for (const FightHud::StatusSign& sign : signs) {
                const float alpha = sign.alpha * ImGui::GetStyle().Alpha;
                const ImVec2 middle(stage.Middle(sign.middle), stage.Center(Row));
                const auto arc = [&](float until, float width, ImU32 color) {
                    const ImU32 faded = UiColor::ScaleAlpha(color, alpha);
                    draw->PathArcTo(middle, ArcRadius * k, ArcFrom, until);
                    draw->PathStroke(faded, ImDrawFlags_None, width * k);
                    for (const float end : {ArcFrom, ArcTo})
                        if (end <= until) draw->AddCircleFilled({middle.x + std::cos(end) * ArcRadius * k, middle.y + std::sin(end) * ArcRadius * k}, width * 0.5f * k, faded);
                };

                const float reach = IconRadius * k;
                if (const auto icon = HudArt::Get(sign.icon)) draw->AddImageRounded(icon.texture, {middle.x - reach, middle.y - reach}, {middle.x + reach, middle.y + reach}, {0, 0}, {1, 1}, UiColor::ScaleAlpha(IM_COL32_WHITE, alpha), reach);
                draw->AddCircle(middle, reach, UiColor::ScaleAlpha(Rim, alpha), 0, (std::max)(1.0f, k));
                arc(ArcTo, 8, Rim);
                arc(ArcTo, 6, Track);
                if (const float until = (std::min)(NoneLeft + WholeSweep * sign.left, ArcTo); until > ArcFrom) arc(until, 6, IM_COL32_WHITE);
                HudFieldText(middle.x - 200 * k, middle.x + 200 * k, middle.y + (NameTop + MovieAscent(HudFace::Regular) * Em) * k, Em * k, HudAlign::Center, sign.name, IM_COL32_WHITE, sign.alpha, HudFace::Regular);
            }
        }

        bool AbilitiesArt(const HudStage& stage, const FightHud& hud, int champion, double clock) {
            using HudArt::Piece;
            const auto tile = HudArt::Get(Piece::SkillTile), frame = HudArt::Get(Piece::SkillFrame);
            if (!tile || !frame) return false;
            const float k = stage.scale;
            const auto at = [&](float x, float y) { return ImVec2(stage.Middle(x), stage.Bottom(y)); };
            auto* draw = ImGui::GetWindowDrawList();
            // The device in use, else the loadout's, else the one the tables give the champion: the recording names the
            // weapon and the alternate fire only once used, and a form of a slot may have no icon of its own.
            const HudArt::ChampionDevices table = HudArt::DevicesOf(champion);
            const auto iconOf = [&](const Playback::AbilityState* ability, std::size_t loadoutSlot, int tableDevice) {
                for (const int device : {ability ? ability->device : 0, hud.loadout ? hud.loadout->devices[loadoutSlot] : 0, tableDevice})
                    if (const auto icon = HudArt::DeviceIcon(device)) return icon;
                return HudArt::Picture{};
            };

            struct Square {
                float x;
                const char* key; // None beside the row.
                const FightHud::Square& shown;
                HudArt::Picture icon;
                int count;
                float top = AbilityBar::Top, scale = 1, opacity = 1;
            };

            struct Placed {
                float x, y, scale;
            };

            // The pictures of a square's states are read off the ultimate's clip, which has them placed so.
            namespace States = MovieArt::SkillStatesParts;
            constexpr std::array<Placed, States::Count> InUltimate{{{0, 0, 1.736f}, {0, 80, 0.853f}, {-64, 16, 1.6f}}};
            const auto states = HudArt::MovieLayers(MovieArt::Art::SkillStates);
            const auto stateOver = [&](int part, std::span<const ImVec2> outline, const auto& own, Placed to, float turn = 0) {
                const Placed& read = InUltimate[static_cast<std::size_t>(part)];
                const float grown = to.scale / read.scale;
                for (const auto& layer : states) {
                    if (layer.part != part) continue;
                    const float left = to.x + (layer.left - read.x) * grown, top = to.y + (layer.top - read.y) * grown;
                    HudPictureWithin(layer.picture, outline, own(left, top), own(left + layer.picture.width * grown, top + layer.picture.height * grown), 1, turn);
                }
            };
            constexpr float UnreadyKey = 0.25f;
            // The ring of the one in use turns once a second.
            const float ringTurn = static_cast<float>(clock - std::floor(clock)) * 2 * IM_PI;

            // Loadout devices are weapon, ultimate, Q, F and alternate fire. A square's own pixels: the icon covers 80 by 80 from
            // its corner and shows through the 72 by 72 window of the tile.
            using enum FightHud::Square::State;
            const Playback::AbilityState &rmb = hud.abilities[0], &q = hud.abilities[2], &f = hud.abilities[3];
            constexpr float Icon = 80, Middle = AbilityBar::IconMiddle;
            // For a ready ultimate the hexagon grows and the squares on either side make room.
            const bool ready = hud.state && UltReady(*hud.state);
            constexpr float LayoutSeconds = 0.25f;
            const float changed = Playback::EaseOut((std::min)(hud.ultAge / LayoutSeconds, 1.0f)), opened = ready ? changed : 1 - changed;

            // At a change of stance the row drops out of sight and comes back from above, and those beside it go the other way.
            struct Moved {
                float down, opacity;
            };
            const auto movedAt = [since = hud.stanceAge](float reach, float outSeconds, float backAt, float backSeconds) {
                constexpr float FadeSeconds = 0.08f;
                const auto left = [since](float from, float seconds) {
                    const float share = 1 - std::clamp((since - from) / seconds, 0.0f, 1.0f);
                    return share * share;
                };
                if (since < backAt) return Moved{reach * (1 - left(0, outSeconds)), left(0, FadeSeconds)};
                return Moved{-reach * left(backAt, backSeconds), 1 - left(backAt, FadeSeconds)};
            };
            const Moved row = movedAt(84, 0.1f, 0.2f, 0.08f), beside = movedAt(-54, 0.28f, 0.215f, 0.12f);

            const auto drawSquare = [&](const Square& square, const Moved& moved) {
                if (moved.opacity <= 0) return;
                const bool right = square.x > 960;
                const float apart = (right ? 20 : -20) * opened, x = square.x + apart, top = square.top + moved.down, unit = k * square.scale;
                const int turnFrom = HudVertexCount();
                const auto own = [&](float ownX, float ownY) { return at(x + square.scale * ownX, top + square.scale * ownY); };
                ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * square.opacity * moved.opacity);
                const ImRect window(own(3, 3.5f), own(75, 75.5f));
                const std::array<ImVec2, 4> outline{window.GetTL(), window.GetTR(), window.GetBR(), window.GetBL()};
                // As it gets ready a glow opens behind the square and a shine runs over it.
                constexpr float FlashSeconds = 0.5f, GlowX = 38, GlowY = 39, GlowFrom = 77, GlowTo = 160, ShineAcross = 110;
                const float flash = square.shown.readyFor >= 0 ? square.shown.readyFor / FlashSeconds : 1;
                if (flash < 1) {
                    const float opening = Playback::EaseOut(flash), half = (GlowFrom + (GlowTo - GlowFrom) * opening) * 0.5f;
                    HudPicture(HudArt::Get(Piece::SkillPulse), own(GlowX - half, GlowY - half), own(GlowX + half, GlowY + half), 1 - opening);
                }

                HudPicture(tile, own(2.35f, 2.4f), own(75.35f, 75.4f));
                const auto& icon = square.icon;
                const bool cooling = square.shown.cooldownLeft > 0 && square.shown.cooldownLength > 0;
                // The square's text fields in its own pixels: Timer in $Monotserrat 48 centred over 6.35 to 69.8 from a line
                // top of 19.15, Ammo (charges, or the weapon's ammo) in $MontserratRegular 28 from 8 at 44.6, Key in 18 over
                // 2 to 78 at 92, and the mouse at (40, 106).
                if (icon) {
                    HudPicture(icon, own(0, 0), own(Icon, Icon), cooling ? 0.5f : 1, false, window);
                } else if (!cooling && square.key) {
                    const ImVec2 middle = own(Middle, Middle);
                    HudTextCentered(middle.x, middle.y, 20 * unit, square.key, HudWhite);
                }
                if (cooling) {
                    const float share = std::clamp(square.shown.cooldownLeft / square.shown.cooldownLength, 0.0f, 1.0f);
                    ImRect dark(own(0, Icon * (1 - share)), own(Icon, Icon));
                    dark.ClipWithFull(window);
                    if (dark.Min.y < dark.Max.y) draw->AddRectFilled(dark.Min, dark.Max, UiColor::ScaleAlpha(IM_COL32(0, 0, 0, 0xbf), ImGui::GetStyle().Alpha));
                }
                if (flash < 1) stateOver(States::Ready, outline, own, {flash * ShineAcross, flash * ShineAcross, 1.488f});
                if (square.shown.state == InUse) stateOver(States::Active, outline, own, {40, 40, 0.68f}, ringTurn);
                if (square.shown.state == Locked) stateOver(States::Shadow, outline, own, {-0.5f, 0, 1});
                const auto field = [&](float from, float to, float lineTop, float em, HudAlign align, const std::string& text, HudFace face) {
                    const float baseline = lineTop + MovieAscent(face) * em;
                    HudFieldText(own(from, baseline).x, own(to, baseline).x, own(from, baseline).y, em * unit, align, text, HudWhite, 1, face);
                };
                if (cooling) field(6.35f, 69.8f, 19.15f, 48, HudAlign::Center, CooldownText(square.shown.cooldownLeft), HudFace::Timer);
                HudPicture(frame, own(right ? -3.0f : -6.0f, -3), own(right ? 84.0f : 81.0f, 83), 1, right);
                if (square.count > 0) field(8, 73.3f, 44.6f, 28, HudAlign::Left, std::to_string(square.count), HudFace::Regular);
                const float keyShown = square.shown.state == Ready ? 1 : UnreadyKey;
                if (square.key && (square.x == AbilityBar::Lmb || square.x == AbilityBar::Rmb)) {
                    MouseKey(stage, x + 40, top + 106, right, keyShown);
                } else if (square.key) {
                    AbilityKey(stage, x + 2, x + 78, top + 92 + MovieAscent(HudFace::SemiBold) * 18, 18, square.key, keyShown);
                }
                ImGui::PopStyleVar();
                TurnSince(turnFrom, stage, stage.Middle((right ? 1201.2f : 721.2f) + apart), right ? -25 : 25);
            };

            const int rounds = hud.state && hud.ammoRecorded ? hud.state->ammo : 0;
            const auto weapon = [&](bool second) { return second ? HudArt::DeviceIcon(table.secondWeapon) : iconOf(nullptr, 0, table.weapon); };
            const auto altFire = [&](bool second) { return second ? HudArt::DeviceIcon(table.secondAltFire) : hud.pawnIconSquare == 1 ? HudArt::PawnIcon(champion) : iconOf(&rmb, 4, table.altFire); };
            // Beside the row on either side, one further out and higher than the other.
            constexpr float BesideLeft = 689.2f, BesideRight = 1171.2f, BesideTop = 930, FurtherLeft = 669.2f, FurtherTop = 910, BesideScale = 0.75f;
            const float opacity = hud.changedOnce ? 0.5f : 0.7f;
            const bool second = hud.secondStance;
            if (table.secondWeapon) {
                drawSquare({BesideLeft, nullptr, hud.otherStance[0], weapon(!second), second ? rounds : 0, BesideTop, BesideScale, opacity}, beside);
                drawSquare({BesideRight, nullptr, hud.otherStance[1], altFire(!second), hud.otherStance[1].charges, BesideTop, BesideScale, opacity}, beside);
            }
            const auto modeIcon = [&](int next) { return HudArt::PawnIcon(champion, (*hud.fireMode + next) % 3); };
            if (hud.fireMode) {
                drawSquare({FurtherLeft, nullptr, hud.squares[0], modeIcon(2), rounds, FurtherTop, BesideScale, opacity}, beside);
                drawSquare({BesideLeft, nullptr, hud.squares[0], modeIcon(1), rounds, BesideTop, BesideScale, opacity}, beside);
            }

            drawSquare({AbilityBar::Lmb, "LMB", hud.squares[0], hud.fireMode ? modeIcon(0) : weapon(second), second ? 0 : rounds}, row);
            drawSquare({AbilityBar::Q, "Q", hud.squares[3], hud.pawnIconSquare == 3 ? HudArt::PawnIcon(champion) : iconOf(&q, 2, table.q), hud.squares[3].charges}, row);
            drawSquare({AbilityBar::F, "F", hud.squares[4], iconOf(&f, 3, table.f), hud.squares[4].charges}, row);
            drawSquare({AbilityBar::Rmb, "RMB", hud.squares[1], altFire(second), hud.squares[1].charges}, row);

            // The ultimate's own pixels. Without its charge recorded it shows dimmed, with no percentage.
            const float ultTop = 895 - 25 * opened, ultScale = 0.78f + 0.12f * opened;
            const auto ult = [&](float x, float y) { return at(960 + ultScale * x, ultTop + ultScale * y); };
            const auto glow = [&](float scale, float strength) {
                constexpr float HalfWidth = 87, HalfHeight = 96, GlowMiddle = 79.5f;
                HudPicture(HudArt::Get(Piece::UltGlow), ult(-HalfWidth * scale, GlowMiddle - HalfHeight * scale), ult(HalfWidth * scale, GlowMiddle + HalfHeight * scale), strength);
            };
            // As it gets ready its glow also grows out from behind it, over a second of which the game shows half.
            constexpr float PulseShown = 0.5f;
            if (ready && hud.ultAge < PulseShown) {
                const float opening = Playback::EaseOut(hud.ultAge);
                glow(1 + 0.5f * opening, 1 - opening);
            }

            HudPicture(HudArt::Get(Piece::UltBase), ult(-57, 13.6f), ult(57, 144.6f));
            const std::array<ImVec2, 6> hexagon{ult(-56.8f, 113.3f), ult(-56.8f, 46.95f), ult(-0.3f, 11.95f), ult(58.7f, 45.75f), ult(56.2f, 112.55f), ult(-0.1f, 145.05f)};
            HudPictureWithin(iconOf(&hud.abilities[1], 1, table.ultimate), hexagon, ult(-60, 18), ult(60, 138), ready ? 1 : 0.35f);

            // Its Timer field in $MontserratSemiBold 48 centred over -48 to 48 from a line top of 48.75, the "%" in 14 at 87,
            // where the number it started from ended, and its key in 18 at 163.75, all at the hexagon's scale.
            // The number is the charge itself, which a card or talent can make enough before it is full.
            const float ascent = MovieAscent(HudFace::SemiBold), numberEm = 48 * ultScale * k;
            constexpr int FullCharge = 100;
            if (hud.state && hud.state->ultRequired > 0 && hud.state->ult < FullCharge) {
                HudFieldText(ult(-48, 0).x, ult(48, 0).x, ult(0, 48.75f + ascent * 48).y, numberEm, HudAlign::Center, std::to_string(static_cast<int>(hud.state->ult)), HudWhite);
                HudTextOn(ult(0, 0).x + HudTextWidth(numberEm, std::to_string(hud.ultFrom)) * 0.5f, ult(0, 87 + ascent * 14).y, 14 * ultScale * k, "%", HudWhite);
            }
            if (ready) glow(1, 1);
            if (hud.squares[2].state == Locked) stateOver(States::Shadow, hexagon, ult, InUltimate[States::Shadow]);
            HudPicture(HudArt::Get(Piece::UltFrame), ult(-69, 0), ult(69, 159));
            AbilityKey(stage, 960 - 48 * ultScale, 960 + 48 * ultScale, ultTop + ultScale * (163.75f + ascent * 18), 18 * ultScale, "E", 1);
            return true;
        }

        // The mark of the credits, 17.4 by 24 with its shadow (hud.hud's shape 202).
        void CreditsMark(ImVec2 at, float unit, float alpha) {
            const auto draw = [&](float shift, ImU32 color) {
                const auto point = [&](float x, float y) { return ImVec2(at.x + (x + shift) * unit, at.y + y * unit); };
                const std::array bracket{point(11.1f, 7.6f), point(9.3f, 5.2f), point(4.45f, 12), point(9.3f, 18.8f), point(11.1f, 16.4f), point(13.75f, 16.4f), point(8.45f, 24), point(0, 12), point(8.45f, 0), point(13.75f, 7.6f)};
                auto* list = ImGui::GetWindowDrawList();
                list->AddConcavePolyFilled(bracket.data(), static_cast<int>(bracket.size()), color);
                list->AddQuadFilled(point(14.9f, 9.05f), point(16.4f, 11.25f), point(6.8f, 11.25f), point(8.35f, 9.05f), color);
                list->AddQuadFilled(point(6.8f, 12.75f), point(16.4f, 12.75f), point(14.9f, 14.95f), point(8.35f, 14.95f), color);
            };

            const float shown = alpha * ImGui::GetStyle().Alpha;
            draw(1, UiColor::ScaleAlpha(IM_COL32(0, 0, 0, 63), shown));
            draw(0, UiColor::ScaleAlpha(IM_COL32_WHITE, shown));
        }

        bool ItemsArt(const HudStage& stage, const LoadoutRecord& loadout, const std::string& loadoutName, std::optional<int> credits) {
            using HudArt::Piece;
            const auto frame = HudArt::Get(Piece::ItemFrame);
            if (!frame) return false;
            const auto at = [&](float x, float y) { return ImVec2(stage.Right(x), stage.Bottom(y)); };
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            const int turnFrom = HudVertexCount();
            HudPicture(HudArt::Get(Piece::PlayerPlate), at(1438, 1020), at(1865, 1060), 0.85f, true);
            if (!loadoutName.empty()) {
                constexpr float Em = 16, LineTop = 1057;
                HudFieldText(stage.Right(1440), stage.Right(1863), stage.Bottom(LineTop + MovieAscent(HudFace::Regular) * Em), Em * stage.scale, HudAlign::Center, loadoutName, HudWhite, 1, HudFace::Regular);
            }
            if (credits) {
                constexpr float Em = 20, LineTop = 987, MarkScale = 0.771f;
                HudFieldText(stage.Right(1413.6f), stage.Right(1491.6f), stage.Bottom(LineTop + MovieAscent(HudFace::SemiBold) * Em), Em * stage.scale, HudAlign::Right, std::to_string(*credits), HudWhite);
                CreditsMark(at(1504 - 8.7f * MarkScale, 1000 - 12 * MarkScale), MarkScale * stage.scale, 1);
            }

            const auto on = HudArt::Get(Piece::ItemRankOn), off = HudArt::Get(Piece::ItemRankOff);
            for (std::size_t index = 0; index < 4; ++index) {
                // Each item's own pixels, placed at a scale of 0.708, 80 apart, over a line that marks its place.
                const float left = 1760 - 80 * static_cast<float>(index);
                HudPicture(HudArt::Get(Piece::ItemTrack), at(left, 1013.1f), at(left + 76.5f, 1020));
                const int id = loadout.items[index];
                const auto icon = id > 0 ? HudArt::ItemIcon(id) : HudArt::Picture{};
                if (!icon) continue;
                const auto item = [&](float x, float y) { return at(left + 0.708f * x, 975 + 0.708f * y); };
                const ImRect window(item(3.4f, 4.8f), item(104.6f, 67.6f));
                draw->AddRectFilled(window.Min, window.Max, UiColor::ScaleAlpha(IM_COL32(0, 0, 0, 0xd9), alpha));
                HudPicture(icon, item(5, -2), item(105.1f, 73.07f), 1, false, window);
                HudPicture(frame, item(0, 0), item(108, 71));
                for (int rank = 0; rank < 3; ++rank) {
                    const float x = 5.4f + 32.4f * static_cast<float>(rank);
                    HudPicture(rank < loadout.itemRanks[index] ? on : off, item(x, 71.65f), item(x + 32.4f, 84.65f));
                }
            }
            TurnSince(turnFrom, stage, stage.Right(1865), -28);
            return true;
        }

        // The game changes UIHudHealFeed's place, size and text from what its movie has; the feed's numbers here are measured in films.
        constexpr float HealFeedSize = 0.8f;

        // Each place's portrait is 42 further left than the one before.
        ImVec2 HealPlaceMiddle(const HudStage& stage, int place) {
            return {stage.Middle(728.7f - 42 * HealFeedSize * static_cast<float>(place)), stage.Center(610.7f)};
        }

        // The portrait's glow: one 60 by 88 picture, standing on its foot, drawn four times, one of them upside down, each
        // twice as the clip stretches it taller and back over 27 frames at 30 a second.
        void HealGlow(ImVec2 middle, float scale, float alpha, double clock) {
            const auto glow = HudArt::Get(HudArt::Piece::HealGlow);
            if (!glow || alpha <= 0) return;
            struct Placed {
                float across, tall, x, y;
            };

            constexpr Placed Copies[] = {{1, -1, 0, 1.25f}, {0.4334f, 1, -8.7f, 3.4f}, {0.4334f, 1, 16.3f, 14.9f}, {1, 1, 0, -1.3f}};
            constexpr float GroupX = -0.25f, GroupY = -1.45f, HalfWidth = 30, Height = 88;
            const int frame = static_cast<int>(std::fmod(clock * 30, 27.0));
            const float t = static_cast<float>(frame <= 13 ? frame : 26 - frame) / 13;
            const std::array<std::pair<float, float>, 2> stretches{{{1, 0.682f + 0.304f * t}, {0.75f - 0.033f * t, 0.605f + 0.551f * t}}};
            const ImU32 color = UiColor::ScaleAlpha(IM_COL32_WHITE, alpha * ImGui::GetStyle().Alpha);
            const auto at = [&](float x, float y) { return ImVec2(middle.x + (GroupX + x) * scale, middle.y + (GroupY + y) * scale); };
            for (const Placed& copy : Copies) {
                for (const auto& [wide, tall] : stretches) {
                    const float halfWidth = HalfWidth * copy.across * wide, reach = Height * copy.tall * tall;
                    const bool flipped = reach < 0;
                    const ImVec2 from = at(copy.x - halfWidth, copy.y + (flipped ? 0 : -reach)), to = at(copy.x + halfWidth, copy.y + (flipped ? -reach : 0));
                    ImGui::GetWindowDrawList()->AddImage(glow.texture, from, to, {0, flipped ? 1.0f : 0.0f}, {1, flipped ? 0.0f : 1.0f}, color);
                }
            }
        }

        // A light disc behind the champion's picture, both cut to a 61.4 circle, under the 68.5 green ring.
        void HealPortraitOver(const Snapshot& s, const Playback::HealPortrait& portrait, ImVec2 middle, float k, double clock) {
            const float scale = portrait.scale * k, alpha = portrait.alpha * ImGui::GetStyle().Alpha;
            HealGlow(middle, scale, portrait.alpha * portrait.glow, clock);
            auto* draw = ImGui::GetWindowDrawList();
            const float radius = 30.7f * scale;
            draw->AddCircleFilled(middle, radius, UiColor::ScaleAlpha(IM_COL32(0xd2, 0xd2, 0xd2, 0xff), alpha), 48);
            const Player* healer = PlayerById(s, PlayerOfSlot(s, portrait.healer));
            if (const ImTextureID picture = healer ? ChampionPortraits::Get(healer->champion) : ImTextureID_Invalid) {
                // The picture is 62.45 across under the circle.
                constexpr float Trim = (62.45f - 61.4f) * 0.5f / 62.45f;
                draw->AddImageRounded(picture, {middle.x - radius, middle.y - radius}, {middle.x + radius, middle.y + radius}, {Trim, Trim}, {1 - Trim, 1 - Trim}, UiColor::ScaleAlpha(IM_COL32_WHITE, alpha), radius);
            }
            const float ring = 34.25f * scale;
            HudPicture(HudArt::Get(HudArt::Piece::HealRing), {middle.x - ring, middle.y - ring}, {middle.x + ring, middle.y + ring}, portrait.alpha);
        }

        std::string HealMarkText(const Playback::HealMark& mark) {
            switch (Runtime::GameHealFeedMode()) {
                case 0:
                    return "+" + std::to_string(static_cast<int>(mark.raw));
                case 1:
                    return mark.change > 0 ? "+" + std::to_string(static_cast<int>(mark.change)) : "+";
                default:
                    return "+";
            }
        }

        void HealFeedOver(const Snapshot& s, const Playback::HealFeedShown& feed, const HudStage& stage, double clock) {
            const float k = stage.scale * HealFeedSize;
            for (const auto& portrait : feed.portraits)
                HealPortraitOver(s, portrait, HealPlaceMiddle(stage, portrait.place), k, clock);
            constexpr float Em = 19.8f, Up = 6.85f;
            for (const auto& mark : feed.marks) {
                const ImVec2 place = HealPlaceMiddle(stage, mark.place);
                HudTextCentered(place.x + mark.x * k, place.y + (mark.y - Up * mark.scale) * k, Em * mark.scale * k, HealMarkText(mark), IM_COL32(0x5a, 0xff, 0x46, 0xff), mark.alpha);
            }
        }

        constexpr ImU32 HudEdge = IM_COL32(17, 17, 17, 127);

        // Needles on the diagonals, longer the more damage they stand for, golden for a headshot.
        void HitMarkerOver(const FightHud::HitMarker& hit, ImVec2 middle, float k) {
            constexpr float Seconds = 0.5f, From = 14 * 1.41421356f, Half = 1.75f, Shortest = 17.35f, Longer = 81.6f, Edge = 2, FullDamage = 5000;
            constexpr ImU32 HeadshotGold = IM_COL32(252, 220, 92, 255);
            const float alpha = ImGui::GetStyle().Alpha * (1 - hit.age / Seconds), length = Shortest + Longer * std::clamp(hit.damage / FullDamage, 0.0f, 1.0f);
            auto* draw = ImGui::GetWindowDrawList();
            for (const ImVec2 way : {ImVec2(1, 1), ImVec2(-1, 1), ImVec2(-1, -1), ImVec2(1, -1)}) {
                const auto point = [&](float out, float across) {
                    constexpr float Diagonal = 0.70710678f;
                    return ImVec2(middle.x + (way.x * out - way.y * across) * Diagonal * k, middle.y + (way.y * out + way.x * across) * Diagonal * k);
                };

                const std::array needle{point(From, -Half), point(From + length, 0), point(From, Half)};
                draw->AddPolyline(needle.data(), static_cast<int>(needle.size()), UiColor::ScaleAlpha(HudEdge, alpha), ImDrawFlags_Closed, Edge * k);
                draw->AddTriangleFilled(needle[0], needle[1], needle[2], UiColor::ScaleAlpha(hit.headshot ? HeadshotGold : HudWhite, alpha));
            }
        }

        void HitBearingOver(const FightHud::HitBearing& bearing, ImVec2 middle, float k) {
            constexpr float Size = 0.818f, Top = -171, Alpha = 0.85f;
            const auto picture = HudArt::Get(static_cast<HudArt::Piece>(static_cast<int>(HudArt::Piece::HitBearing) + bearing.kind.mark));
            const auto motion = Playback::HitBearingAt(bearing.age, bearing.kind.life);
            const float unit = Size * k, out = (Top + picture.height * 0.5f + motion.down) * unit, across = std::cos(bearing.angle), down = std::sin(bearing.angle);
            const ImVec2 at(middle.x - out * down, middle.y + out * across), half(picture.width * 0.5f * motion.scale * unit, picture.height * 0.5f * motion.scale * unit);
            const auto corner = [&](float x, float y) { return ImVec2(at.x + x * half.x * across - y * half.y * down, at.y + x * half.x * down + y * half.y * across); };
            const std::array corners{corner(-1, -1), corner(1, -1), corner(1, 1), corner(-1, 1)};
            const auto draw = [&] { HudPictureWithin(picture, corners, {at.x - half.x, at.y - half.y}, {at.x + half.x, at.y + half.y}, Alpha * motion.alpha, bearing.angle); };
            draw();
            Added(draw);
        }

        // The rounds left and how many it holds, beside the crosshair, in red from a quarter down. Fernando and Grohk see an arc.
        void RoundsOver(const FightHud& hud, const Player& player, const HudStage& stage, ImVec2 middle) {
            constexpr ImU32 LowRed = IM_COL32(255, 64, 64, 255);
            const int left = (std::max)(0, static_cast<int>(hud.state->ammo)), holds = (std::max)(hud.magazine, left);
            const float share = hud.magazine > 0 ? static_cast<float>(left) / static_cast<float>(holds) : 1, shown = hud.reload.rounds;
            if (player.champion == "Fernando" || player.champion == "Grohk") {
                constexpr float Radius = 90.2f, From = 1.1118f, To = 0.459f, Full = 0.7505f, Empty = 1.1519f, Width = 8;
                const float k = stage.scale, alpha = shown * ImGui::GetStyle().Alpha, end = (std::max)(To, Empty - Full * share);
                auto* draw = ImGui::GetWindowDrawList();
                draw->PathArcTo(middle, Radius * k, From + 0.01f, To - 0.01f, 24);
                draw->PathStroke(UiColor::ScaleAlpha(HudEdge, alpha), ImDrawFlags_None, (Width + 2) * k);
                if (end >= From) return;
                draw->PathArcTo(middle, Radius * k, From, end, 24);
                draw->PathStroke(UiColor::ScaleAlpha(HudWhite, alpha), ImDrawFlags_None, Width * k);
                return;
            }

            const float ascent = MovieAscent(HudFace::SemiBold), em = 32 * stage.scale, holdsEm = 18 * stage.scale;
            HudFieldText(stage.Middle(960), stage.Middle(1058), stage.Center(582 + ascent * 32), em, HudAlign::Right, std::to_string(left), share <= 0.25f ? LowRed : HudWhite, shown);
            if (hud.magazine > 0) HudTextOn(stage.Middle(1062), stage.Center(594 + ascent * 18), holdsEm, "/ " + std::to_string(holds), HudWhite, shown);
        }

        // The game's rings about the crosshair: a reload's fills counterclockwise from the top, and a held charge's
        // circle shrinks as the charge builds, to a lit dot in the middle once it is full.
        void CrosshairRings(const FightHud& hud, ImVec2 middle, float k, bool scoped) {
            constexpr float Pi = 3.14159265f, Top = -Pi / 2, EdgeAlpha = 0.6f;
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha, thickness = (std::max)(2.0f, std::round(3 * k));
            const ImU32 edge = UiColor::ScaleAlpha(Palette::WindowBg, alpha * EdgeAlpha);
            if (const auto& reload = hud.reload; reload.ring > 0 && reload.done > 0) {
                constexpr float Radius = 26, Width = 3, WholeRing = 64, Alpha = 216.0f / 255;
                const float scale = reload.ringScale * k;
                draw->PathArcTo(middle, Radius * scale, Top, Top - 2 * Pi * reload.done, (std::max)(2, static_cast<int>(std::ceil(WholeRing * reload.done))));
                draw->PathStroke(UiColor::ScaleAlpha(HudWhite, alpha * reload.ring * Alpha), ImDrawFlags_None, (std::max)(1.5f, Width * scale));
            }

            if (hud.charge >= 0 && !scoped) {
                // Inside the ammo count at its widest; the dot fits the gap between the crosshair's arms.
                const float widest = 60 * k, dot = (std::max)(2.0f, std::round(3 * k));
                if (hud.charge >= 1) {
                    draw->AddCircleFilled(middle, dot + 1, edge);
                    draw->AddCircleFilled(middle, dot, UiColor::ScaleAlpha(Palette::Accent, alpha));
                    return;
                }
                const float radius = std::round(dot + (widest - dot) * (1 - hud.charge));
                draw->AddCircle(middle, radius, edge, 0, thickness + 2);
                draw->AddCircle(middle, radius, UiColor::ScaleAlpha(Palette::Text, alpha * (0.55f + 0.45f * hud.charge)), 0, thickness);
            }
        }

    } // namespace

    void HealthPanelOver(const Snapshot& s, const Player& player, const FightHud& hud, const HudStage& stage, double clock) {
        if (!hud.vitals) return;
        const Playback::BarShape& shape = hud.bar.shape;
        // The game's own panel, which its player sees in their team's colours.
        const bool blueTeam = player.team == Sides(s).first;
        if (PlayerPanelArt(s, stage, player, hud, blueTeam, clock)) return;
        const float k = stage.scale, alpha = ImGui::GetStyle().Alpha;
        auto* draw = ImGui::GetWindowDrawList();
        const float left = stage.Left(161), width = 315 * k, top = stage.Bottom(977), height = std::round(22 * k);
        const ImU32 team = ViewTeamColor(s, player, player.team), healthColor = shape.low ? Palette::Danger : team;
        const ImU32 empty = IM_COL32((team & 0xff) / 4, ((team >> 8) & 0xff) / 4, ((team >> 16) & 0xff) / 4, 0xbf);
        if (shape.ticks > 0) {
            const std::array<float, 5> ends = shape.Ends();
            const std::array<ImU32, 5> colors{healthColor, BloodPurple, IM_COL32(0xff, 0xcc, 0x33, 255), IM_COL32_WHITE, empty};
            const float gap = (std::max)(1.0f, std::round(2 * k)), tick = (width - gap * static_cast<float>(shape.ticks - 1)) / static_cast<float>(shape.ticks);
            for (int index = 0; index < shape.ticks; ++index) {
                const float first = static_cast<float>(index) / static_cast<float>(shape.ticks), last = static_cast<float>(index + 1) / static_cast<float>(shape.ticks);
                const float tickLeft = left + static_cast<float>(index) * (tick + gap);
                float from = first;
                for (std::size_t part = 0; part < ends.size() && from < last; ++part) {
                    const float to = part + 1 == ends.size() ? last : (std::min)(ends[part], last);
                    if (to <= from) continue;
                    const auto x = [&](float share) { return tickLeft + (share - first) * static_cast<float>(shape.ticks) * tick; };
                    draw->AddRectFilled({x(from), top}, {x(to), top + height}, UiColor::ScaleAlpha(colors[part], alpha));
                    from = to;
                }
            }
        }

        const std::string now = std::to_string(hud.bar.points), most = "/ " + std::to_string(hud.bar.most);
        const float nowEm = 30 * k, mostEm = 18 * k;
        HudText({stage.Left(124), stage.Bottom(930)}, nowEm, now, Palette::Text);
        HudText({stage.Left(124) + HudTextWidth(nowEm, now) + 4 * k, stage.Bottom(941)}, mostEm, most, Palette::TextMuted);
        PanelStreakOver(stage, hud.streak);
        SpectatorName(s, stage, player, blueTeam);
    }

    namespace {
        struct Spot {
            ImVec2 at;
            bool atEdge = false;
        };

        // Where a place is on the picture. What lies outside `inside`, which is about the picture's middle, goes to its edge on
        // the side it is to be found, as the game has its marks.
        std::optional<Spot> SpotWithin(const ImRect& inside, const Position& eye, const Position& place, const std::function<std::optional<ImVec2>(const Position&)>& screen) {
            // Far out on the line from the eye, as nothing projects that is level with the eye.
            constexpr double Stretch = 10'000;
            const auto along = [&](double times) { return screen({eye.x + (place.x - eye.x) * times, eye.y + (place.y - eye.y) * times, eye.z + (place.z - eye.z) * times}); };
            const auto seen = along(Stretch);
            const auto opposite = seen ? std::nullopt : along(-Stretch);
            if (!seen && !opposite) return std::nullopt;
            const ImVec2 middle = inside.GetCenter();
            const ImVec2 spot = seen ? *seen : ImVec2(2 * middle.x - opposite->x, 2 * middle.y - opposite->y);
            if (seen && inside.Contains(spot)) return Spot{spot};
            const float outX = spot.x - middle.x, outY = spot.y - middle.y;
            const float reach = std::hypot(inside.GetWidth(), inside.GetHeight()) * 0.5f / (std::max)(std::hypot(outX, outY), 1.0f);
            return Spot{{std::clamp(middle.x + outX * reach, inside.Min.x, inside.Max.x), std::clamp(middle.y + outY * reach, inside.Min.y, inside.Max.y)}, true};
        }

        // The sign's size and opacity by where it is in its life, as UIWorldOverlay eases them, and how far its ring stands off.
        struct SignPose {
            float scale = 0.8f;
            float alpha = 0.75f;
            float ringOut = 31;
            float pointerDown = 38;
        };

        SignPose PoseOf(const WorldSign& sign, bool atEdge) {
            constexpr float Comes = 0.5f, Still = 0.8f, Alpha = 0.75f;
            const auto between = [](float now, float from, float until) { return std::clamp((now - from) / (until - from), 0.0f, 1.0f); };
            SignPose pose;
            if (sign.goneFor >= 0 && sign.broughtDown) {
                const float gone = between(sign.goneFor, 0, 0.75f);
                pose.scale = std::lerp(Still, 2.0f, gone);
                pose.alpha = Alpha * (1 - gone);
            } else if (sign.goneFor >= 0) {
                pose.scale = std::lerp(std::lerp(Still, 1.25f, between(sign.goneFor, 0, 0.125f)), 0.0f, between(sign.goneFor, 0.125f, 0.5f));
                pose.alpha = Alpha * (1 - between(sign.goneFor, 0, 0.5f));
            } else if (sign.age < Comes) {
                pose.scale = std::lerp(std::lerp(0.25f, 1.25f, between(sign.age, 0, 0.165f)), Still, between(sign.age, 0.165f, Comes));
                pose.alpha = Alpha * between(sign.age, 0, 0.375f);
            } else {
                const float beat = std::abs(std::sin((sign.age - Comes) * (sign.lit ? 4 : 2)));
                pose.scale = atEdge ? 0.7f : Still;
                pose.alpha = atEdge ? 1 : Alpha;
                pose.ringOut = sign.lit ? 35.65f + 3.1f * beat : 29.45f + 2.325f * beat;
                pose.pointerDown = sign.lit ? 43.7f + 3.8f * beat : 36.1f + 2.85f * beat;
            }
            return pose;
        }

        // How far a sign at the edge turns, clockwise, for its pointer to point off the picture. In the picture's own corners.
        float EdgeTurn(ImVec2 spot, ImVec2 size, float nearEdge) {
            constexpr float Quarter = IM_PI / 2;
            const float across = spot.x / size.x, down = spot.y / size.y;
            const float turn = spot.y <= nearEdge ? across - 0.5f : spot.x >= size.x - nearEdge ? down + 0.5f : spot.y >= size.y - nearEdge ? 2.5f - across : spot.x <= nearEdge ? 3.5f - down : 0;
            return (turn + 2) * Quarter;
        }

        // Turned about a point of its movie, clockwise, which comes to lie at `middle`.
        void TurnedLayer(const HudArt::MovieLayer& layer, ImVec2 about, ImVec2 middle, float k, float turn, ImU32 tint, float alpha) {
            const float across = std::cos(turn) * k, up = std::sin(turn) * k;
            const auto corner = [&](float right, float below) {
                const ImVec2 at(layer.left - about.x + right * layer.picture.width, layer.top - about.y + below * layer.picture.height);
                return ImVec2(middle.x + at.x * across - at.y * up, middle.y + at.x * up + at.y * across);
            };
            ImGui::GetWindowDrawList()->AddImageQuad(layer.picture.texture, corner(0, 0), corner(1, 0), corner(1, 1), corner(0, 1), {0, 0}, {1, 0}, {1, 1}, {0, 1}, UiColor::ScaleAlpha(tint, alpha * ImGui::GetStyle().Alpha));
        }

        // The middle of UIWorldOverlay's Carat.
        constexpr float SignMiddleY = -56.2f;

        // The Carat: a ring of three arcs and a pointer, which turn about the middle, and the icon on its disc.
        void SignOver(const WorldSign& sign, std::span<const HudArt::MovieLayer> layers, ImVec2 middle, float k, float turn, const SignPose& pose, float alpha) {
            namespace Parts = MovieArt::WorldSignsParts;
            constexpr float RingOut = 31, PointerDown = 38;
            constexpr ImU32 Own = IM_COL32(0, 255, 255, 255), Teammates = IM_COL32(0, 255, 159, 255);
            constexpr int Lit = 1, Red = 2;
            const bool gone = sign.goneFor >= 0 && sign.broughtDown;
            const int side = gone ? Red : static_cast<int>(sign.whose), ring = side == Red ? Red : sign.lit ? Lit : 0;
            const float out = pose.ringOut - RingOut, down = pose.pointerDown - PointerDown;
            for (const HudArt::MovieLayer& layer : layers) {
                ImVec2 moved;
                bool shown = layer.frame == ring;
                switch (layer.part) {
                    case Parts::Pointer:
                        moved.y = down;
                        break;
                    case Parts::RightArc:
                        moved.x = out;
                        break;
                    case Parts::TopArc:
                        moved.y = -out;
                        break;
                    case Parts::LeftArc:
                        moved.x = -out;
                        break;
                    case Parts::Disc:
                        shown = layer.frame == side;
                        break;
                    case Parts::Icon:
                        shown = side != Red && layer.frame == sign.icon;
                        break;
                    case Parts::Shell:
                        shown = false;
                        break;
                    default:
                        shown = side == Red && layer.frame == sign.icon;
                        break;
                }
                if (!shown) continue;
                const ImU32 tint = layer.part == Parts::Icon ? sign.whose == Effects::Relation::Owner ? Own : Teammates : IM_COL32_WHITE;
                TurnedLayer(layer, {-moved.x, SignMiddleY - moved.y}, middle, k, layer.part <= Parts::LeftArc ? turn : 0, tint, alpha);
            }
        }

        // UIWorldOverlay's BarrageFrame, whose BarrageMeter fills it from below by the way the shell still has.
        void ShellOver(const WorldSign& sign, std::span<const HudArt::MovieLayer> layers, ImVec2 anchor, float k, float alpha) {
            constexpr float ClipGoesAfter = 0.5f, MeterHeight = 80;
            constexpr ImU32 Empty = IM_COL32(196, 78, 0, 255), Meter = IM_COL32(255, 222, 0, 255);
            if (sign.shellLeft < 0 || sign.goneFor >= ClipGoesAfter) return;
            const auto shell = std::ranges::find(layers, static_cast<int>(MovieArt::WorldSignsParts::Shell), &HudArt::MovieLayer::part);
            if (shell == layers.end()) return;
            const auto below = [&](float from, ImU32 color) {
                const float share = std::clamp((from - shell->top) / shell->picture.height, 0.0f, 1.0f);
                const ImVec2 to(anchor.x + (shell->left + shell->picture.width) * k, anchor.y + (shell->top + shell->picture.height) * k);
                ImGui::GetWindowDrawList()->AddImage(shell->picture.texture, {anchor.x + shell->left * k, std::lerp(anchor.y + shell->top * k, to.y, share)}, to, {0, share}, {1, 1}, UiColor::ScaleAlpha(color, alpha * ImGui::GetStyle().Alpha));
            };
            below(shell->top, Empty);
            below(-MeterHeight * sign.shellLeft, Meter);
        }

        // One of UIHudCenter's Projectiles: an arrow on a ring about the crosshair, and the icon on its disc, which stays upright.
        void ThreatSignOver(const FightHud::ThreatSign& sign, std::span<const HudArt::MovieLayer> arrows, std::span<const HudArt::MovieLayer> signs, ImVec2 middle, float k) {
            namespace Parts = MovieArt::WorldSignsParts;
            using Light = FightHud::ThreatSign::Light;
            constexpr ImVec2 StageMiddle(960, 540);
            constexpr float Size = 0.818f, Out = 134 * Size, DiscSize = 0.695f * Size;
            constexpr int ReachedDisc = 2;
            const int light = static_cast<int>(sign.light);
            const ImVec2 at(middle.x + std::sin(sign.angle) * Out * k, middle.y - std::cos(sign.angle) * Out * k);
            for (const HudArt::MovieLayer& layer : arrows)
                if (layer.frame == light) TurnedLayer(layer, {StageMiddle.x, StageMiddle.y - Out}, at, k * sign.scale, sign.angle, IM_COL32_WHITE, 1);
            for (const HudArt::MovieLayer& layer : signs) {
                const bool icon = layer.part == (sign.light == Light::Reached ? Parts::OpponentsIcon : Parts::Icon) && layer.frame == sign.icon;
                if (!icon && (layer.part != Parts::Disc || layer.frame != ReachedDisc + light)) continue;
                const ImU32 tint = icon && sign.light == Light::Near ? IM_COL32(255, 255, 0, 255) : IM_COL32_WHITE;
                TurnedLayer(layer, {0, SignMiddleY}, at, k * DiscSize * sign.scale, 0, tint, 1);
            }
        }

    } // namespace

    void WorldSignsOver(const FightPicture& picture, const std::function<std::optional<ImVec2>(const Position&)>& screen, ImVec2 at, ImVec2 size) {
        constexpr float EdgeInset = 100, TurnsWithin = 300;
        constexpr float SignUp = 56.2f, BarWidth = 120, BarHeight = 9, BarUp = 106, FadesIn = 0.25f;
        if (picture.worldSigns.empty()) return;
        const float k = HudScale(size), inset = EdgeInset * k;
        const ImRect inside({at.x + inset, at.y + inset}, {at.x + size.x - inset, at.y + size.y - inset});
        const Position eye = FightView::EyeOf(picture.camera);
        const bool marked = std::ranges::any_of(picture.worldSigns, &WorldSign::marked);
        const auto layers = marked ? HudArt::MovieLayers(MovieArt::Art::WorldSigns) : std::vector<HudArt::MovieLayer>{};
        for (const WorldSign& sign : picture.worldSigns) {
            const auto spot = SpotWithin(inside, eye, sign.place, screen);
            if (!spot || (sign.onlyAtEdge && !spot->atEdge)) continue;
            const float scale = sign.sameSize ? k : Playback::OverlayScale(sign.distance, k);
            const float alpha = sign.shown * Playback::EaseOut(std::clamp(sign.age / FadesIn, 0.0f, 1.0f)) * Playback::DistanceOpacity(sign.distance);
            const ImVec2 anchor = OnWorldOverlay(spot->at, at, size);
            if (sign.bar.ticks && !spot->atEdge) {
                BarPlace place;
                place.scale = scale;
                place.width = std::round(BarWidth * scale);
                place.height = (std::max)(4.0f, std::round(BarHeight * scale));
                place.left = std::round(anchor.x - place.width * 0.5f);
                place.top = std::round(anchor.y - (sign.marked ? BarUp * scale : 0));
                const ImU32 color = sign.whose == Effects::Relation::Enemy ? GameEnemyColor : GameAllyColor;
                BarTicks(sign.bar, place, color, color, false, alpha * ImGui::GetStyle().Alpha);
            }
            if (!sign.marked) continue;
            const SignPose pose = PoseOf(sign, spot->atEdge);
            const float turn = spot->atEdge ? EdgeTurn({spot->at.x - at.x, spot->at.y - at.y}, size, TurnsWithin * k) : 0;
            // A shell's script takes its sign off as it lands, and the shell stays until the clip is put away.
            if (sign.shellLeft < 0 || sign.goneFor < 0) SignOver(sign, layers, {anchor.x, anchor.y - SignUp * scale}, scale * pose.scale * sign.scale, turn, pose, alpha * pose.alpha);
            ShellOver(sign, layers, anchor, scale, alpha);
        }
    }

    // UIHudWaypoint. Its marks stay inside the picture while the objective is out of sight, on the side it is to be found,
    // and that of a point close by lies on the top bar's own. Its movie is as tall as the picture whatever the picture's
    // shape, and takes the places for a picture as wide as itself.
    void ObjectiveMarksOver(const FightPicture& picture, const std::function<std::optional<ImVec2>(const Position&)>& screen, ImVec2 at, ImVec2 size) {
        constexpr float Farthest = 5000, SmallestScale = 0.8f, MetersPerUnit = 0.018382354f;
        constexpr float Raised = 50, RaisedFarthest = 200;
        constexpr float NearPoint = 750, LevelWithPoint = 300, NearPointY = 110;
        constexpr float EdgeInset = 90, OutOfSightTop = 180, OutOfSightBottom = 270;
        constexpr float IconAlpha = 0.75f, PulseEvery = 2, PulseLasts = 0.5f;
        constexpr ImU32 TextColor = IM_COL32(238, 238, 238, 255);
        const HudStage stage{at, size, HudScale(size)};
        const float unit = size.y / 1080, wide = size.x / (1920 * unit);
        const ImVec2 middle(at.x + size.x * 0.5f, at.y + size.y * 0.5f);
        const Position eye = FightView::EyeOf(picture.camera);
        for (const ObjectiveMark& mark : picture.objectiveMarks) {
            const float away = static_cast<float>(std::hypot(mark.place.x - eye.x, mark.place.y - eye.y));
            const float farShare = (std::min)(away / Farthest, 1.0f);
            const bool nearPoint = !mark.payload && away < NearPoint && std::abs(mark.place.z - eye.z) < LevelWithPoint;
            ImVec2 spot(stage.Middle(960), stage.Top(NearPointY));
            if (!nearPoint) {
                const float inset = EdgeInset * stage.scale;
                const ImRect inside({at.x + inset, at.y + inset}, {at.x + size.x - inset, at.y + size.y - inset});
                const auto found = SpotWithin(inside, eye, {mark.place.x, mark.place.y, mark.place.z + Raised + RaisedFarthest * farShare}, screen);
                if (!found) continue;
                spot = found->at;
                if (found->atEdge) spot.y = std::clamp(spot.y, at.y + OutOfSightTop * unit, at.y + (size.y / stage.scale - OutOfSightBottom) * unit);
                spot.x = std::clamp(middle.x + (spot.x - middle.x) / wide, inside.Min.x, inside.Max.x);
            }

            const float scale = unit * (1 - (1 - SmallestScale) * farShare);
            const int side = mark.payload && mark.side == 1 && picture.top.payloadPushed == 0 ? 0 : mark.side;
            const auto diamond = [&](HudArt::Piece white, float half, float alpha) { HudPicture(HudArt::Get(static_cast<HudArt::Piece>(static_cast<int>(white) + side)), {spot.x - half, spot.y - half}, {spot.x + half, spot.y + half}, alpha); };
            const float pulse = static_cast<float>(std::fmod(picture.clock, PulseEvery)) / PulseLasts;
            if (pulse < 1) diamond(HudArt::Piece::ObjectivePulse, 24.5f * (1 + pulse) * scale, 1 - pulse);
            diamond(HudArt::Piece::CapturePoint, 25 * scale, IconAlpha);
            if (nearPoint) continue;
            const auto line = [&](float top, float em, const std::string& text) { HudFieldText(spot.x, spot.x, spot.y + (top + MovieAscent(HudFace::Regular) * em) * scale, em * scale, HudAlign::Center, text, TextColor, 1, HudFace::Regular); };
            line(-65.05f, 16, mark.payload ? "PAYLOAD" : "CAPTURE");
            line(-47.25f, 12, std::to_string(static_cast<int>(away * MetersPerUnit)) + "m");
        }
    }

    void FightHudOver(const Snapshot& s, const FightPicture& picture, ImVec2 at, ImVec2 size, float foot) {
        const Player* player = picture.hud ? PlayerById(s, picture.watching) : nullptr;
        if (!player) return;
        const FightHud& hud = *picture.hud;
        const ImVec2 stageSize(size.x, size.y - foot);
        const HudStage stage{at, stageSize, HudScale(stageSize)};
        const float k = stage.scale, shown = picture.hudShown;
        const HudStage shaken{{at.x + picture.hudShake[0] * k, at.y + picture.hudShake[1] * k}, stageSize, k};
        const auto label = [k](float stagePixels) {
            constexpr float SmallestLabel = 11;
            return FontPixels((std::max)(stagePixels * k, SmallestLabel));
        };

        auto* draw = ImGui::GetWindowDrawList();
        draw->PushClipRect(at, {at.x + size.x, at.y + size.y}, true);
        const ImVec2 middle(at.x + size.x * 0.5f, at.y + size.y * 0.5f);
        // Binoculars hide what stands about the crosshair.
        const bool alive = !picture.watchedDead, reticle = alive && !picture.binoculars;
        if (reticle)
            HudPart(shown, 0, {}, [&] {
                for (const auto& bearing : hud.bearings)
                    HitBearingOver(bearing, middle, k);
                if (!hud.threats.empty()) {
                    const auto arrows = HudArt::MovieLayers(MovieArt::Art::ThreatArrow), signs = HudArt::MovieLayers(MovieArt::Art::WorldSigns);
                    for (const auto& threat : hud.threats)
                        ThreatSignOver(threat, arrows, signs, middle, k);
                }
                if (hud.hit) HitMarkerOver(*hud.hit, middle, k);
                CrosshairRings(hud, middle, k, static_cast<bool>(picture.scope));
            });
        if (alive && !hud.statusSigns.empty()) HudPart(shown, 1, {}, [&] { StatusSigns(stage, hud.statusSigns); });
        if (alive && !hud.healFeed.portraits.empty()) HudPart(shown, 1, {}, [&] { HealFeedOver(s, hud.healFeed, stage, picture.clock); });
        // The panel and the items go as the death screen comes and come back as it goes, the ability bar at once.
        const auto returning = [&](const auto& part) {
            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * (picture.deathScreen ? 1 - picture.deathScreen->shown : 1));
            part();
            ImGui::PopStyleVar();
        };
        HudPart(shown, 1, {-60 * k, 0}, [&] { returning([&] { HealthPanelOver(s, *player, hud, shaken, picture.clock); }); });
        if (reticle && hud.state && hud.ammoRecorded) HudPart(shown, 2, {40 * k, 0}, [&] { RoundsOver(hud, *player, stage, middle); });
        const float rounding = Metrics::ControlRounding * k;
        HudPart(shown, 2, {0, 70 * k}, [&] {
            if (!alive) return;
            const float alpha = ImGui::GetStyle().Alpha;
            // A flat tile with the key in place of the game's icon, darkened for as much of the cooldown as is left, where
            // the game's would be.
            const float side = std::round(72 * k);
            const auto tile = [&](float squareX, const char* key, const Playback::AbilityState* ability) {
                const float centerX = squareX + AbilityBar::IconMiddle;
                const ImVec2 from(std::round(shaken.Middle(centerX) - side * 0.5f), std::round(shaken.Bottom(AbilityBar::Top + AbilityBar::IconMiddle) - side * 0.5f)), to(from.x + side, from.y + side);
                draw->AddRectFilled(from, to, UiColor::ScaleAlpha(Palette::BoxBg, alpha * 0.85f), rounding);
                draw->AddRect(from, to, UiColor::ScaleAlpha(Palette::Rim, alpha), rounding);
                const bool cooling = ability && ability->cooldownLeft > 0;
                if (cooling) {
                    const float share = std::clamp(ability->cooldownLeft / ability->cooldownLength, 0.0f, 1.0f);
                    draw->AddRectFilled(from, {to.x, from.y + side * share}, UiColor::ScaleAlpha(Palette::WindowBg, alpha * 0.75f), rounding, share > 0.95f ? ImDrawFlags_RoundCornersAll : ImDrawFlags_RoundCornersTop);
                    // The game's timer digits, thin and half an em tall.
                    HudTextCentered((from.x + to.x) * 0.5f, (from.y + to.y) * 0.5f, 48 * k, CooldownText(ability->cooldownLeft), Palette::Text, 1, HudFace::Timer);
                    const float keyEm = label(14) / MovieEm;
                    HudText({from.x + 6 * k, to.y - keyEm * MovieEm - 5 * k}, keyEm, key, Palette::TextMuted);
                } else {
                    HudTextCentered((from.x + to.x) * 0.5f, (from.y + to.y) * 0.5f, 20 * k, key, Palette::Text);
                }
                if (const int held = ability ? hud.squares[static_cast<std::size_t>(ability - hud.abilities.data()) + 1].charges : 0; held > 0) {
                    const std::string charges = std::to_string(held);
                    const float em = label(16) / MovieEm;
                    HudText({to.x - HudTextWidth(em, charges) - 6 * k, from.y + 4 * k}, em, charges, Palette::Text);
                }
                if (ability && ability->active) draw->AddRect({from.x + 1, from.y + 1}, {to.x - 1, to.y - 1}, UiColor::ScaleAlpha(Palette::Accent, alpha), rounding, ImDrawFlags_None, 2);
            };

            const bool flatAbilities = !AbilitiesArt(shaken, hud, player->profile, picture.clock);
            CastBars(shaken, hud);
            if (flatAbilities) {
                tile(AbilityBar::Lmb, "LMB", nullptr);
                tile(AbilityBar::Q, "Q", &hud.abilities[2]);
                tile(AbilityBar::F, "F", &hud.abilities[3]);
                tile(AbilityBar::Rmb, "RMB", &hud.abilities[0]);
            }
            if (flatAbilities && hud.state) {
                const PlayerStateRecord& state = *hud.state;
                const ImVec2 center(shaken.Middle(960), shaken.Bottom(925));
                constexpr float HalfPi = 1.5707963f;
                const float radius = std::round(44 * k);
                const float share = state.ultRequired > 0 ? std::clamp(static_cast<float>(state.ult) / static_cast<float>(state.ultRequired), 0.0f, 1.0f) : 0;
                const bool ready = UltReady(state);
                draw->AddCircleFilled(center, radius, UiColor::ScaleAlpha(ready ? Palette::Accent : Palette::BoxBg, alpha * (ready ? 1 : 0.85f)), 48);
                if (hud.abilities[1].active) draw->AddCircle(center, radius + 3 * k, UiColor::ScaleAlpha(Palette::Accent, alpha), 48, 2);
                if (!ready && share > 0) {
                    draw->PathArcTo(center, radius - 3 * k, -HalfPi, -HalfPi + share * 4 * HalfPi, 48);
                    draw->PathStroke(UiColor::ScaleAlpha(Palette::Accent, alpha), ImDrawFlags_None, (std::max)(2.0f, 4 * k));
                }
                const std::string percent = std::to_string(static_cast<int>(std::floor(share * 100))) + "%";
                const float em = 20 * k, keyEm = label(14) / MovieEm;
                const ImU32 ink = ready ? Palette::OnAccent : Palette::Text;
                if (state.ultRequired > 0) HudText({center.x - HudTextWidth(em, percent) * 0.5f, center.y - em * 0.8f}, em, percent, ink);
                HudText({center.x - HudTextWidth(keyEm, "E") * 0.5f, center.y + em * 0.6f}, keyEm, "E", ready ? Palette::OnAccent : Palette::TextMuted);
            }
        });
        if (hud.loadout)
            HudPart(shown, 3, {-60 * k, 0}, [&] {
                bool drawn = false;
                returning([&] { drawn = ItemsArt(shaken, *hud.loadout, player->loadoutName, hud.credits); });
                if (drawn) return;
                const float alpha = ImGui::GetStyle().Alpha;
                const float pixels = label(14), chipWidth = std::round(84 * k), chipHeight = std::round((std::max)(34 * k, pixels + 14)), pip = std::round((std::max)(5 * k, 3.0f));
                float x = shaken.Left(124);
                for (std::size_t index = 0; index < 4; ++index) {
                    const int item = hud.loadout->items[index];
                    if (item <= 0) continue;
                    const ImVec2 from(std::round(x), std::round(shaken.Bottom(866))), to(from.x + chipWidth, from.y + chipHeight);
                    draw->AddRectFilled(from, to, UiColor::ScaleAlpha(Palette::BoxBg, alpha * 0.85f), rounding);
                    std::string name(LocalAnticheat::DeviceCatalogue::NameFor(item));
                    if (name.empty()) name = "Item";
                    TextAt({from.x + 6 * k, from.y + 3 * k}, chipWidth - 12 * k, name, Palette::Text, true, pixels / ImGui::GetFontSize());
                    for (int rank = 0; rank < 3; ++rank) {
                        const ImVec2 pipAt(from.x + 6 * k + static_cast<float>(rank) * (pip + 3 * k), to.y - pip - 5 * k);
                        draw->AddRectFilled(pipAt, {pipAt.x + pip, pipAt.y + pip}, UiColor::ScaleAlpha(rank < hud.loadout->itemRanks[index] ? Palette::Accent : Palette::Fill, alpha));
                    }
                    x += chipWidth + 6 * k;
                }
            });
        draw->PopClipRect();
    }

    void PictureLabel(ImVec2 at, ImVec2 size) {
        auto* draw = ImGui::GetWindowDrawList();
        const float alpha = ImGui::GetStyle().Alpha;
        const ImVec2 end(at.x + size.x, at.y + size.y);
        draw->AddRectFilled(at, end, UiColor::ScaleAlpha(Palette::WindowBg, alpha), Metrics::ControlRounding);
        draw->AddRect({at.x + 0.5f, at.y + 0.5f}, {end.x - 0.5f, end.y - 0.5f}, UiColor::ScaleAlpha(Palette::Rim, alpha), Metrics::ControlRounding);
    }

    namespace {
        constexpr ImU32 DeathName = IM_COL32(218, 245, 255, 255);

        void DeathCardOver(const Snapshot& s, const HudStage& stage, const Player& killer) {
            const HudArt::DeathCard card = HudArt::DeathCardOf(killer.deathCard);
            HudPicture(card.art, {stage.Right(1408), stage.Bottom(1080 - card.art.height)}, {stage.Right(1920), stage.Bottom(1080)});

            const float k = stage.scale, alpha = ImGui::GetStyle().Alpha;
            const ImVec2 from(stage.Right(1490), stage.Bottom(936)), to(stage.Right(1570), stage.Bottom(991));
            auto* draw = ImGui::GetWindowDrawList();
            if (const ImTextureID portrait = ChampionPortraits::Get(killer.champion)) draw->AddImage(portrait, from, to, {0, 12.5f / 80}, {1, 67.5f / 80}, UiColor::ScaleAlpha(IM_COL32_WHITE, alpha));
            draw->AddRect(from, to, UiColor::ScaleAlpha(IM_COL32(51, 51, 51, 255), alpha), 0, ImDrawFlags_None, 2 * k);

            std::string champion = killer.champion;
            std::transform(champion.begin(), champion.end(), champion.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
            Audience::DrawName(draw, PlayerNames(s, killer), [&](const char* name) { HudTextOn(stage.Right(1579), stage.Bottom(956.6f), 20 * k, name, DeathName); });
            HudTextOn(stage.Right(1579), stage.Bottom(986), 20 * k, champion, IM_COL32(55, 175, 191, 255), 1, HudFace::Regular);

            float baseline = 1016.2f;
            for (const auto line : std::views::split(card.saying, '|')) {
                HudFieldText(stage.Right(1422), stage.Right(1898), stage.Bottom(baseline), 18 * k, HudAlign::Center, std::string(line.begin(), line.end()), IM_COL32(190, 190, 190, 255), 1, HudFace::Regular);
                baseline += 21.3f;
            }
        }
    } // namespace

    void DeathScreenOver(const Snapshot& s, const FightPicture& picture, ImVec2 at, ImVec2 size, float foot) {
        if (!picture.deathScreen) return;
        constexpr float TopHeight = 120, BottomTop = 919;
        constexpr ImU32 Band = IM_COL32(0, 0, 0, 63), BandRim = IM_COL32(51, 51, 51, 127);
        const FightPicture::DeathScreen& death = *picture.deathScreen;
        const ImVec2 stageSize(size.x, size.y - foot), end(at.x + size.x, at.y + size.y);
        const HudStage stage{at, stageSize, HudScale(stageSize)};
        const float k = stage.scale;

        auto* draw = ImGui::GetWindowDrawList();
        draw->PushClipRect(at, end, true);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * death.shown);
        const auto band = [&](float from, float to, float rim) {
            draw->AddRectFilled({at.x, from}, {end.x, to}, UiColor::ScaleAlpha(Band, ImGui::GetStyle().Alpha));
            draw->AddRectFilled({at.x, rim}, {end.x, rim + (std::max)(1.0f, k)}, UiColor::ScaleAlpha(BandRim, ImGui::GetStyle().Alpha));
        };
        const float topEnd = std::round(stage.Top(TopHeight * death.topShown)), bottomFrom = std::round(stage.Bottom(BottomTop));
        band(at.y, topEnd, topEnd);
        band(bottomFrom, end.y, bottomFrom);

        if (death.respawnIn >= 0) HudTextOn(stage.Left(82), stage.Bottom(938 + MovieAscent(HudFace::SemiBold) * 32), 32 * k, "RESPAWNING IN " + std::to_string(death.respawnIn), IM_COL32(142, 229, 252, 255));
        if (const Player* killer = PlayerById(s, death.killer)) DeathCardOver(s, stage, *killer);
        if (const Player* mate = PlayerById(s, picture.spectating)) Audience::DrawName(draw, PlayerNames(s, *mate), [&](const char* name) { HudFieldText(stage.Middle(660), stage.Middle(1260), stage.Top(202 + MovieAscent(HudFace::SemiBold) * 24), 24 * k, HudAlign::Center, std::string("Spectating ") + name, DeathName); });
        ImGui::PopStyleVar();
        draw->PopClipRect();
    }

    std::vector<ImRect> NumberKeepOut(const FightPicture& picture, ImVec2 at, ImVec2 size, float foot, bool topBar) {
        std::vector<ImRect> rects;
        if (topBar) {
            const HudStage stage{at, size, HudScale(size)};
            const float cards = stage.Top(100);
            rects.push_back({{at.x, at.y}, {stage.Left(470), cards}});
            rects.push_back({{stage.Right(1450), at.y}, {at.x + size.x, cards}});
            rects.push_back({{stage.Middle(760), at.y}, {stage.Middle(1160), stage.Top(166)}});
            if (!picture.notices.feed.empty()) rects.push_back({{stage.Right(1150), stage.Bottom(110)}, {at.x + size.x, stage.Bottom(280)}});
        }

        const float bottom = at.y + size.y;
        const ImVec2 stageSize(size.x, size.y - foot);
        const HudStage hudStage{at, stageSize, HudScale(stageSize)};
        // The kill lines and the notify clip, as wide as they can grow.
        if (!picture.notices.rewards.empty()) rects.push_back({{hudStage.Middle(660), hudStage.Center(610)}, {hudStage.Middle(1260), hudStage.Center(815)}});
        if (picture.notices.notify) rects.push_back({{hudStage.Middle(420), hudStage.Center(250)}, {hudStage.Middle(1500), hudStage.Center(395)}});
        if (picture.hud) {
            rects.push_back({{at.x, hudStage.Bottom(880)}, {at.x + size.x, bottom}});
        } else if (foot > 0) {
            rects.push_back({{at.x, bottom - foot}, {at.x + size.x, bottom}});
        }
        return rects;
    }

    std::pair<ImVec2, ImVec2> PictureCrop(ImVec2 rendered, ImVec2 size) {
        const float renderedShape = rendered.x / rendered.y, shape = size.x / size.y;
        const ImVec2 shown(shape < renderedShape ? shape / renderedShape : 1, shape > renderedShape ? renderedShape / shape : 1);
        return {{(1 - shown.x) * 0.5f, (1 - shown.y) * 0.5f}, shown};
    }

    void FrameRateLabel(ImVec2 at) {
        constexpr float TextScale = 0.82f;
        const float font = ImGui::GetFontSize(), inset = std::round(font * 0.6f), padding = std::round(font * 0.4f);
        char text[24];
        std::snprintf(text, sizeof(text), "%.0f FPS", ImGui::GetIO().Framerate);
        const float line = ImGui::GetTextLineHeight() * TextScale, width = TextWidth(text, false, TextScale) + 2;
        const ImVec2 labelAt(at.x + inset, at.y + inset), labelSize(width + padding * 2, std::round(line + padding));
        PictureLabel(labelAt, labelSize);
        TextAt({labelAt.x + padding, labelAt.y + std::floor((labelSize.y - line) * 0.5f)}, width, text, Palette::TextMuted, false, TextScale);
    }

    std::optional<ImVec2> OnPicture(const FightView::Camera& camera, ImVec2 rendered, ImVec2 at, ImVec2 size, const Position& where) {
        const auto spot = FightView::Project(camera, rendered, where);
        if (!spot) return std::nullopt;
        const auto [start, shown] = PictureCrop(rendered, size);
        return ImVec2(at.x + (spot->x / rendered.x - start.x) / shown.x * size.x, at.y + (spot->y / rendered.y - start.y) / shown.y * size.y);
    }

    void PlainPicture(ImTextureID texture, ImVec2 rendered, ImVec2 at, ImVec2 size, float rounding) {
        const auto [start, shown] = PictureCrop(rendered, size);
        ImGui::GetWindowDrawList()->AddImageRounded(texture, at, {at.x + size.x, at.y + size.y}, start, {start.x + shown.x, start.y + shown.y}, UiColor::ScaleAlpha(IM_COL32_WHITE, ImGui::GetStyle().Alpha), rounding);
    }

    void ShowFightPicture(const Snapshot& s, std::span<const FightEvent> events, ImTextureID texture, ImVec2 rendered, ImVec2 at, ImVec2 size, float rounding, bool tooltips, float hudFoot, bool marked) {
        PlainPicture(texture, rendered, at, size, rounding);
        constexpr double HeadHeight = 75;
        const auto screen = [&](const Position& where) { return OnPicture(fightPicture.camera, rendered, at, size, where); };
        const float hud = fightPicture.hudShown;
        // Bars show from outside the eyes too, so they stay as the camera goes into them.
        FightBars(s, fightPicture, at, size, screen);
        HudPart(hud, HudLastPart, {}, [&] {
            LockedHeadsOver(fightPicture, screen);
            TargetMarksOver(fightPicture, screen, HudScale(size));
            WorldSignsOver(fightPicture, screen, at, size);
            ObjectiveMarksOver(fightPicture, screen, at, size);
            FightNumbers(fightPicture.numbers, at, size, screen, NumberKeepOut(fightPicture, at, size, hudFoot, hudFoot > 0));
            FightMarkers(s, events, fightPicture.walkers, fightPicture.clock, at, size, HeadHeight, tooltips, screen, tooltips || marked ? &fightMarks : nullptr, fightPicture.bars, fightPicture.watching != 0);
        });
        FightHudOver(s, fightPicture, at, size, hudFoot);
        KillRewardsOver(s, fightPicture, at, size, hudFoot);
        DeathScreenOver(s, fightPicture, at, size, hudFoot);
        const ImVec2 middle(at.x + size.x * 0.5f, at.y + size.y * 0.5f);
        if (fightPicture.watching && !fightPicture.watchedDead && !fightPicture.binoculars) HudPart(hud, 0, {}, [&] { FightCrosshair(middle); }, middle, CrosshairGrown);
    }

    float EasedLoaded(float loaded) {
        constexpr float Speed = 14;
        const bool startedOver = loaded < fightBarShown;
        fightBarShown = startedOver || loaded >= 1 || ReduceMotion() ? loaded : fightBarShown + (loaded - fightBarShown) * UiColor::Clamp01(Speed * FrameDelta());
        return fightBarShown;
    }

    namespace {
        void LoadingBar(ImVec2 at, float width, float loaded) {
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha, height = (std::max)(2.0f, std::round(ImGui::GetFontSize() * 0.25f));
            draw->AddRectFilled(at, {at.x + width, at.y + height}, UiColor::ScaleAlpha(Palette::Fill, alpha), height * 0.5f);
            draw->AddRectFilled(at, {at.x + width * loaded, at.y + height}, UiColor::ScaleAlpha(Palette::Accent, alpha), height * 0.5f);
        }

        const char* LoadingText(const FightView::Frame& frame) {
            return *frame.loading ? frame.loading : "Starting";
        }

    } // namespace

    void LoadingWithNoPicture(ImVec2 at, ImVec2 size, const FightView::Frame& frame) {
        const float font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight(), gap = font * 0.5f, barWidth = std::round(font * 12);
        const float textY = at.y + std::floor((size.y - line - gap) * 0.5f);
        CenterText(at.x, size.x, textY, LoadingText(frame), Palette::TextMuted);
        if (frame.loadedOpacity > 0) LoadingBar({std::floor(at.x + (size.x - barWidth) * 0.5f), textY + line + gap}, barWidth, frame.loaded);
    }

    void LoadingOverPicture(ImVec2 at, ImVec2 size, const FightView::Frame& frame) {
        if (frame.loadedOpacity <= 0) return;
        constexpr float TextScale = 0.88f;
        const float font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight() * TextScale, padding = font * 0.6f, inset = font * 0.8f, gap = font * 0.7f;
        const char* text = LoadingText(frame);
        const float height = line + font * 0.6f, textWidth = TextWidth(text, false, TextScale) + 2, barWidth = std::round(std::clamp(size.x * 0.16f, font * 3, font * 5)), width = padding * 2 + textWidth + gap + barWidth;
        const ImVec2 labelAt(std::floor(at.x + size.x - inset - width), at.y + inset);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * frame.loadedOpacity);
        PictureLabel(labelAt, {width, height});
        TextAt({labelAt.x + padding, labelAt.y + (height - line) * 0.5f}, textWidth, text, Palette::TextMuted, false, TextScale);
        LoadingBar({labelAt.x + padding + textWidth + gap, std::floor(labelAt.y + height * 0.5f) - 1}, barWidth, frame.loaded);
        ImGui::PopStyleVar();
    }

    ImU32 SideColor(std::size_t side) {
        return side == 0 ? GameAllyColor : GameEnemyColor;
    }

    namespace {
        ImU32 Quarter(ImU32 color) {
            return IM_COL32((color & 0xff) / 4, ((color >> 8) & 0xff) / 4, ((color >> 16) & 0xff) / 4, 0xbf);
        }

        struct TileSizes {
            float portrait = 0, gap = 0, pad = 0, bar = 0, height = 0;
            bool details = false;
        };

        constexpr float UltScale = 0.72f;

        TileSizes TeamTileSizes(const TopBar& top) {
            const float font = ImGui::GetFontSize();
            TileSizes sizes;
            sizes.portrait = std::round(font * 2.6f);
            sizes.gap = std::round(font * 0.35f);
            sizes.pad = std::round(font * 0.45f);
            sizes.bar = (std::max)(3.0f, std::round(font * 0.3f));
            for (const auto& side : top.sides)
                for (const auto& tile : side)
                    sizes.details = sizes.details || tile.vitals || tile.ult >= 0;
            sizes.height = sizes.pad * 2 + sizes.portrait + (sizes.details ? 3 + sizes.bar + 2 + ImGui::GetTextLineHeight() * UltScale : 0);
            return sizes;
        }

        // The key that watches a player, in the corner of their card.
        void WatchKey(ImVec2 corner, std::size_t side, std::size_t index, float rounding) {
            if (index >= Keys::WatchedPerTeam) return;
            const std::string key = Keys::Hint(Keys::WatchFirst + static_cast<int>(side * Keys::WatchedPerTeam + index), "");
            if (key.empty()) return;
            constexpr float TextScale = 0.62f;
            const float height = std::round(ImGui::GetTextLineHeight() * TextScale + 2), width = (std::max)(height, std::round(TextWidth(key, true, TextScale) + 4));
            ImGui::GetWindowDrawList()->AddRectFilled(corner, {corner.x + width, corner.y + height}, UiColor::ScaleAlpha(Palette::WindowBg, ImGui::GetStyle().Alpha * 0.85f), rounding, ImDrawFlags_RoundCornersTopLeft | ImDrawFlags_RoundCornersBottomRight);
            CenterText(corner.x, width, corner.y + 1, key, Palette::TextMuted, true, TextScale);
        }

    } // namespace

    void TeamRowOver(const Snapshot& s, const FightPicture& picture, std::size_t side, float x, float y, bool fromRight, bool keys) {
        const auto& tiles = picture.top.sides[side];
        if (tiles.empty()) return;
        const TileSizes sizes = TeamTileSizes(picture.top);
        const float count = static_cast<float>(tiles.size()), width = sizes.pad * 2 + count * sizes.portrait + (count - 1) * sizes.gap;
        const ImVec2 at(fromRight ? x - width : x, y);
        PictureLabel(at, {width, sizes.height});
        auto* draw = ImGui::GetWindowDrawList();
        const float alpha = ImGui::GetStyle().Alpha, line = ImGui::GetTextLineHeight(), p = sizes.portrait;
        const ImU32 team = SideColor(side);
        for (std::size_t index = 0; index < tiles.size(); ++index) {
            const TeamTile& tile = tiles[index];
            const Player* player = PlayerById(s, tile.player);
            if (!player) continue;
            const ImVec2 icon(at.x + sizes.pad + static_cast<float>(index) * (p + sizes.gap), at.y + sizes.pad);
            const ImVec2 iconEnd(icon.x + p, icon.y + p);
            TeamPortrait(s, *player, icon, p);
            if (tile.dead) {
                draw->AddRectFilled(icon, iconEnd, UiColor::ScaleAlpha(Palette::WindowBg, alpha * 0.7f), PortraitRounding(p));
                if (tile.respawnIn >= 0) {
                    const std::string seconds = std::to_string(static_cast<int>(tile.respawnIn));
                    CenterText(icon.x, p, std::round(icon.y + (p - line * 1.2f) * 0.5f), seconds, Palette::Text, true, 1.2f);
                }
            }
            if (tile.player == picture.watching) draw->AddRect({icon.x + 1, icon.y + 1}, {iconEnd.x - 1, iconEnd.y - 1}, UiColor::ScaleAlpha(Palette::Accent, alpha), PortraitRounding(p), ImDrawFlags_None, 2);
            if (keys) fightCards.push_back({ImRect(icon, {iconEnd.x, at.y + sizes.height}), tile.player});
            if (keys) WatchKey(icon, side, index, PortraitRounding(p) * 0.6f);
            if (tile.streak.kills) StreakBadge({icon.x + p * 0.875f, icon.y + p * 0.16f}, p / 80, tile, picture.clock);
            if (!sizes.details || tile.hidden) continue;
            const float barTop = iconEnd.y + 3;
            if (tile.vitals) {
                const Playback::BarShape shape = BarOf(*player, *tile.vitals, 0);
                draw->AddRectFilled({icon.x, barTop}, {iconEnd.x, barTop + sizes.bar}, UiColor::ScaleAlpha(Quarter(team), alpha));
                const float healthEnd = icon.x + p * (shape.health + shape.blood), shieldEnd = healthEnd + p * shape.shield;
                if (shape.health > 0) draw->AddRectFilled({icon.x, barTop}, {healthEnd, barTop + sizes.bar}, UiColor::ScaleAlpha(team, alpha));
                if (shape.shield > 0) draw->AddRectFilled({healthEnd, barTop}, {shieldEnd, barTop + sizes.bar}, UiColor::ScaleAlpha(IM_COL32(0xff, 0xcc, 0x33, 255), alpha));
            }
            if (tile.ult >= 0) {
                CenterText(icon.x, p, barTop + sizes.bar + 2, std::to_string(tile.ult) + "%", tile.ultReady ? Palette::Text : Palette::TextMuted, tile.ultReady, UltScale);
            }
        }
    }

    namespace {
        std::pair<std::string, ImU32> ObjectiveLabel(const FightPicture& picture) {
            const TopBar& bar = picture.top;
            std::string state = bar.points[0] >= 0 ? "" : "Kills";
            ImU32 stateColor = Palette::TextMuted;
            const auto& objective = bar.objective;
            if (!objective) return {state, stateColor};
            const auto phase = Playback::PhaseOf(*objective);
            const auto clock = static_cast<float>(picture.clock);
            const auto active = std::find_if(std::begin(objective->points), std::end(objective->points), [](const CapturePointRecord& point) { return point.status == Playback::PointActive; });
            switch (phase) {
                case Playback::Phase::Capture:
                    state = active != std::end(objective->points) && active->contesting ? "Contested" : "Capture";
                    break;
                case Playback::Phase::Unlocking:
                    state = "Point unlocks";
                    break;
                case Playback::Phase::Payload:
                    state = "Push";
                    break;
                case Playback::Phase::RoundOver:
                    state = "Round over";
                    break;
                case Playback::Phase::MatchOver:
                    state = "Match over";
                    break;
                default:
                    break;
            }
            const bool over = phase == Playback::Phase::RoundOver || phase == Playback::Phase::MatchOver;
            if (Playback::Overtime(*objective) && !over) {
                state = "Overtime";
                stateColor = Palette::Warning;
            } else if (const float timer = Playback::TimerAt(*objective, clock); timer > 0 && !over) {
                state += (state.empty() ? "" : " ") + Duration(timer);
            }
            return {state, stateColor};
        }

        void TopCenterOver(const FightPicture& picture, float middleX, float top) {
            const TopBar& bar = picture.top;
            const float font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight(), pad = std::round(font * 0.45f);
            const float width = std::round(font * 17), column = std::round(width * 0.27f);
            constexpr float BigScale = 1.45f, SmallScale = 0.78f;
            const bool points = bar.points[0] >= 0;
            const auto phase = bar.objective ? Playback::PhaseOf(*bar.objective) : Playback::Phase::None;
            const bool progress = phase == Playback::Phase::Capture || phase == Playback::Phase::Payload;
            const float bigLine = std::round(line * BigScale), smallLine = std::round(line * SmallScale), barHeight = (std::max)(4.0f, std::round(font * 0.3f));
            const float height = pad * 2 + bigLine + smallLine + (progress ? 4 + smallLine : 0);
            const ImVec2 at(std::round(middleX - width * 0.5f), top);
            PictureLabel(at, {width, height});
            const auto& big = points ? bar.points : bar.kills;
            for (std::size_t side = 0; side < 2; ++side) {
                const float left = side == 0 ? at.x : at.x + width - column;
                CenterText(left, column, at.y + pad, std::to_string(big[side]), SideColor(side), true, BigScale);
                if (points) CenterText(left, column, at.y + pad + bigLine, Counted(static_cast<std::uint64_t>(bar.kills[side]), "kill", "kills"), Palette::TextMuted, false, SmallScale);
            }
            CenterText(at.x + column, width - column * 2, at.y + pad, Duration(picture.clock), Palette::Text, true, BigScale);
            const auto [state, stateColor] = ObjectiveLabel(picture);
            CenterText(at.x + column, width - column * 2, at.y + pad + bigLine, state, stateColor, false, SmallScale);
            if (!progress) return;

            const ObjectiveRecord& objective = *bar.objective;
            const float rowY = at.y + pad + bigLine + smallLine + 4, barY = std::round(rowY + (smallLine - barHeight) * 0.5f);
            const auto percent = [](float share) { return std::to_string(static_cast<int>(std::floor(share * 100))) + "%"; };
            const float percentWidth = TextWidth("100%", true, SmallScale) + 4;
            if (phase == Playback::Phase::Capture) {
                const float half = (width - pad * 3) * 0.5f;
                for (std::size_t side = 0; side < 2; ++side) {
                    const float share = Playback::CaptureShareOf(objective, bar.teams[side]);
                    if (share < 0) continue;
                    const float left = side == 0 ? at.x + pad : at.x + pad * 2 + half, barWidth = half - percentWidth;
                    const float barLeft = side == 0 ? left : left + percentWidth;
                    Bar({barLeft, barY}, barWidth, share, 1, SideColor(side), barHeight, side == 1);
                    const std::string text = percent(share);
                    if (side == 0)
                        RightText(left + half, rowY, text, SideColor(side), true, SmallScale);
                    else
                        TextAt({left, rowY}, percentWidth, text, SideColor(side), true, SmallScale);
                }
            } else {
                const int attackers = objective.attackers;
                const std::size_t side = attackers == bar.teams[1] ? 1 : 0;
                const float share = Playback::TrackShare(objective.payload), left = at.x + pad, barWidth = width - pad * 2 - percentWidth;
                Bar({left, barY}, barWidth, share, 1, SideColor(side), barHeight);
                auto* draw = ImGui::GetWindowDrawList();
                const float alpha = ImGui::GetStyle().Alpha;
                const std::array<std::pair<float, std::uint32_t>, 2> checkpoints{std::pair{objective.checkpoint1, static_cast<std::uint32_t>(ObjectiveCheckpoint1)}, std::pair{objective.checkpoint2, static_cast<std::uint32_t>(ObjectiveCheckpoint2)}};
                for (const auto& [where, reached] : checkpoints) {
                    if (where <= 0) continue;
                    const float x = std::round(left + barWidth * Playback::TrackShare(where));
                    draw->AddRectFilled({x - 1, barY - 3}, {x + 1, barY + barHeight + 3}, UiColor::ScaleAlpha(objective.flags & reached ? Palette::Text : Palette::TextMuted, alpha));
                }
                RightText(at.x + width - pad, rowY, percent(share), SideColor(side), true, SmallScale);
            }
        }

        // A hexagon in the team's colour, and over it, once the ultimate is ready, UIHudTeam's UltReady clip: a gem in a
        // golden ring that comes in a quarter larger.
        void UltMark(ImVec2 middle, float k, ImU32 color, const TeamTile& tile, bool blue, double clock) {
            using HudArt::Piece;
            constexpr float HalfWidth = 6.4f, HalfHeight = 7.3f, TurnSeconds = 0.25f, ClipScale = 0.7f, Larger = 0.25f;
            const ImVec2 half(HalfWidth * k, HalfHeight * k);
            const std::array<ImVec2, 6> hexagon{{{middle.x, middle.y - half.y}, {middle.x + half.x, middle.y - half.y * 0.5f}, {middle.x + half.x, middle.y + half.y * 0.5f}, {middle.x, middle.y + half.y}, {middle.x - half.x, middle.y + half.y * 0.5f}, {middle.x - half.x, middle.y - half.y * 0.5f}}};
            ImGui::GetWindowDrawList()->AddConvexPolyFilled(hexagon.data(), static_cast<int>(hexagon.size()), UiColor::ScaleAlpha(color, ImGui::GetStyle().Alpha));
            const float turned = Playback::EaseOut((std::min)((static_cast<float>(clock) - tile.ultSince) / TurnSeconds, 1.0f)), shown = tile.ultReady ? turned : 1 - turned;
            const float scale = k * ClipScale * (tile.ultReady ? 1 + Larger * (1 - turned) : 1);
            if (shown <= 0) return;
            const auto part = [&](Piece piece, float left, float top) {
                const auto art = HudArt::Get(piece);
                const ImVec2 from(middle.x + left * scale, middle.y + top * scale);
                HudPicture(art, from, {from.x + art.width * scale, from.y + art.height * scale}, shown);
            };

            part(blue ? Piece::UltReadyBlue : Piece::UltReadyRed, -16.35f, -19.75f);
            part(Piece::UltReadyRing, -15.35f, -17.8f);
            part(Piece::UltReadyGlow, -22.5f, -23.5f);
        }

    } // namespace

    void TeamCardsArt(const Snapshot& s, const FightPicture& picture, const HudStage& stage, std::size_t side, bool keys) {
        using HudArt::Piece;
        const auto& tiles = picture.top.sides[side];
        if (tiles.empty()) return;
        const bool left = side == 0;
        const ImU32 box = left ? IM_COL32(13, 37, 103, 0xff) : IM_COL32(115, 26, 26, 0xff), well = left ? IM_COL32(0x00, 0x00, 0x33, 0xd8) : IM_COL32(0x2b, 0x00, 0x00, 0xd8), ultMark = left ? IM_COL32(26, 29, 202, 0xff) : box;
        const auto health = HudArt::Get(left ? Piece::TeamHealthBlue : Piece::TeamHealthRed), healthTip = HudArt::Get(left ? Piece::TeamHealthTipBlue : Piece::TeamHealthTipRed);
        auto* draw = ImGui::GetWindowDrawList();
        const float k = stage.scale, alpha = ImGui::GetStyle().Alpha, ascent = MovieAscent(HudFace::SemiBold);
        const float plateLeft = left ? stage.Left(0) : stage.Right(1375);
        HudPicture(HudArt::Get(left ? Piece::TeamPlateBlue : Piece::TeamPlateRed), {plateLeft, stage.Top(5)}, {plateLeft + 545 * k, stage.Top(95)});
        for (std::size_t index = 0; index < tiles.size(); ++index) {
            const TeamTile& tile = tiles[index];
            const Player* player = PlayerById(s, tile.player);
            if (!player) continue;
            const float edge = left ? 17 + 90 * static_cast<float>(index) : 1823 - 90 * static_cast<float>(tiles.size() - 1 - index);
            const auto at = [&](float x, float y) { return ImVec2(std::round(left ? stage.Left(edge + x) : stage.Right(edge + x)), std::round(stage.Top(y))); };
            const ImVec2 boxFrom = at(0, 7), boxTo = at(80, 57), portraitFrom = at(1, 8), portraitTo = at(79, 56);
            draw->AddRectFilled(boxFrom, boxTo, UiColor::ScaleAlpha(box, alpha));
            // The square portrait is placed 78 high from y -7, and its box shows the band from 8 to 56.
            const auto grey = tile.dead ? HudArt::DeadPortrait(player->profile) : HudArt::Picture{};
            if (const ImTextureID portrait = grey ? grey.texture : ChampionPortraits::Get(player->champion)) draw->AddImage(portrait, portraitFrom, portraitTo, {0, 15.0f / 78}, {1, 63.0f / 78}, UiColor::ScaleAlpha(IM_COL32_WHITE, alpha));
            if (tile.dead) {
                draw->AddRectFilled(portraitFrom, portraitTo, UiColor::ScaleAlpha(IM_COL32(0, 0, 0, 0x7f), alpha));
                if (tile.respawnIn >= 0) HudFieldText(at(3, 0).x, at(77, 0).x, stage.Top(15.4f + ascent * 30), 30 * k, HudAlign::Center, std::to_string(static_cast<int>(tile.respawnIn)), HudWhite);
            }
            if (tile.player == picture.watching) draw->AddRect(boxFrom, boxTo, UiColor::ScaleAlpha(Palette::Accent, alpha), 0, ImDrawFlags_None, 2);
            if (keys) fightCards.push_back({ImRect(boxFrom, at(80, 70)), tile.player});
            if (keys) WatchKey(boxFrom, side, index, 0);
            if (tile.hidden) continue;
            draw->AddRectFilled(at(0, 57), at(80, 70), UiColor::ScaleAlpha(box, alpha));
            draw->AddRectFilled(at(1, 58), at(79, 69), UiColor::ScaleAlpha(well, alpha));
            // The movie's bar is flipped about its left end, so it fills from the left, stretching its picture.
            if (const float filled = 78 * tile.health; filled > 0) {
                HudPicture(health, at(1, 58), at(1 + filled, 69), 1, true);
                draw->AddCallback(HudArt::AddBlend, nullptr);
                HudPicture(healthTip, at(filled - 16.5f, 48), at(filled + 14.5f, 78), 1, false, ImRect(at(-9, 45.5f), at(89, 85.5f)));
                draw->AddCallback(HudArt::EndAddBlend, nullptr);
            }

            if (tile.ult >= 0) {
                UltMark(at(9.6f, 81.8f), k, ultMark, tile, left, picture.clock);
                HudFieldText(at(21.2f, 0).x, at(74, 0).x, stage.Top(71.6f + ascent * 16), (std::max)(9.0f, 16 * k), HudAlign::Left, std::to_string(tile.ult) + "%", HudWhite);
            }
            if (tile.streak.kills) StreakBadge(at(70, 20), 0.7f * k, tile, picture.clock);
        }
    }

    namespace {
        constexpr float MovieFrames = 30; // A second.

        // A clip of the top bar (UIHudScore) by its place on the movie's stage. One shrinks from twice its size as it comes
        // in, and grows back as it goes.
        SceneStage TopClip(const HudStage& stage, float x, float y, float shown = 1) {
            return {stage.Middle(x), stage.Top(y), stage.scale * (2 - shown)};
        }

        // No smaller than half its size at 1080p, so it can still be read in a small picture.
        void ClipText(const SceneStage& clip, float left, float right, float lineTop, float em, HudAlign align, const std::string& text, ImU32 color = HudWhite, float alpha = 1) {
            HudFieldText(clip.At(left, 0).x, clip.At(right, 0).x, clip.At(0, lineTop + MovieAscent(HudFace::SemiBold) * em).y, (std::max)(em * 0.5f, em * clip.k), align, text, color, alpha);
        }

        void ClipPicture(const SceneStage& clip, HudArt::Piece piece, float left, float top, float alpha = 1, bool mirrored = false) {
            const auto art = HudArt::Get(piece);
            HudPicture(art, clip.At(left, top), clip.At(left + art.width, top + art.height), alpha, mirrored);
        }

        // Whole seconds alone below a limit, minutes and seconds from there on.
        std::string HudTime(float seconds, int minutesFrom) {
            return seconds < static_cast<float>(minutesFrom) ? std::to_string(static_cast<int>(seconds)) : Duration(seconds);
        }

        // The glow over the tips of the bars, 32 frames there and back.
        float TipGlow(float clock) {
            constexpr float Frames = 32, Least = 0.25f;
            return Least + (1 - Least) * std::abs(1 - 2 * std::fmod(clock * MovieFrames, Frames) / Frames);
        }

        void CaptureClip(const HudStage& stage, const TopBar& bar, float clock) {
            using HudArt::Piece;
            constexpr float IconAlpha = 0.35f, TrackAlpha = 0.75f, HalfWidth = 200;
            constexpr float FillLeft = 3.2f, FillTop = 1.8f, FillRight = 184.2f, FillFoot = 35.8f;
            const float shown = bar.captureShown;
            const SceneStage clip = TopClip(stage, 960, 60, shown);
            const ObjectiveRecord& objective = *bar.objective;
            const auto point = std::find_if(std::begin(objective.points), std::end(objective.points), [](const CapturePointRecord& each) { return each.status != 0; });
            const int holder = point == std::end(objective.points) ? 0 : point->controlling;
            ClipPicture(clip, holder == bar.teams[0] ? Piece::CapturePointBlue : holder == bar.teams[1] ? Piece::CapturePointRed : Piece::CapturePoint, -25, 25, IconAlpha * shown);
            if (point != std::end(objective.points) && point->count) ClipText(clip, -23, 23, 40.4f, 16, HudAlign::Center, std::to_string(point->count), HudWhite, shown);
            // Both bars fill from their outer ends toward the point, the right one a mirror of the left but for the pictures
            // of its fill and its tip, which are drawn for the right.
            for (std::size_t side = 0; side < 2; ++side) {
                const float share = Playback::CaptureShareOf(objective, bar.teams[side]);
                if (share < 0) continue;
                const bool right = side == 1;
                const auto at = [&](float x, float y) { return clip.At(right ? HalfWidth - x : x - HalfWidth, y); };
                const auto place = [&](Piece piece, float left, float top, float size, float alpha, bool mirrored = false) {
                    const auto art = HudArt::Get(piece);
                    const float end = left + art.width * size;
                    HudPicture(art, at(right ? end : left, top), at(right ? left : end, top + art.height * size), alpha * shown, mirrored);
                };

                place(Piece::CaptureTrack, 0, 0, 1, TrackAlpha, right);
                const float percent = std::floor(share * 100);
                if (percent < 1) continue;
                // The clip has a frame for each percent. Its mask's slanted edge runs from the first pair of corners to the
                // second, and the tip over it from its first place and size to its last.
                const float run = (std::min)((percent - 1) / 98, 1.0f);
                const auto along = [run](float first, float last) { return first + (last - first) * run; };
                const ImVec2 upper(along(13.7f, 190), along(0, 20.5f)), lower(along(3.7f, 167.75f), along(10.3f, 41.8f));
                const auto edge = [&](float y) { return std::clamp(upper.x + (lower.x - upper.x) * (y - upper.y) / (lower.y - upper.y), FillLeft, FillRight); };
                const std::array<ImVec2, 4> filled{at(FillLeft, FillTop), at(edge(FillTop), FillTop), at(edge(FillFoot), FillFoot), at(FillLeft, FillFoot)};
                HudPictureWithin(HudArt::Get(right ? Piece::CaptureRed : Piece::CaptureBlue), filled, at(right ? FillRight : FillLeft, FillTop), at(right ? FillLeft : FillRight, FillFoot), shown);
                const float tipLeft = along(-2.9f, 164.1f), tipTop = along(-2.2f, 17.9f), tipSize = along(0.625f, 1);
                place(right ? Piece::CaptureTipRed : Piece::CaptureTipBlue, tipLeft, tipTop, tipSize, 1);
                Added([&] { place(right ? Piece::CaptureTipGlowRed : Piece::CaptureTipGlowBlue, tipLeft - 1.9f * tipSize, tipTop - 2.2f * tipSize, tipSize, TipGlow(clock)); });
                ClipText(clip, right ? 39 : -85, right ? 85 : -39, 40, 18, right ? HudAlign::Left : HudAlign::Right, std::to_string(static_cast<int>(percent)) + "%", HudWhite, shown);
            }
        }

        void OvertimeClip(const HudStage& stage, const TopBar& bar, float top, float clock) {
            constexpr float Frames = 30, Brightest = 14;
            constexpr ImVec4 Dark{1, 0.25f, 0, 1}, Bright{1, 0.62f, 0.49f, 1};
            const float shown = bar.overtimeShown;
            if (shown <= 0) return;
            const SceneStage clip = TopClip(stage, 960, top, shown);
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = shown * ImGui::GetStyle().Alpha;
            ClipText(clip, -119, 119, 2, 24, HudAlign::Center, "OVERTIME", HudWhite, shown);
            draw->AddRectFilled(clip.At(-121, 40), clip.At(121, 54), UiColor::ScaleAlpha(IM_COL32(0, 0, 0, 0x3f), alpha));
            const float frame = std::fmod(clock * MovieFrames, Frames);
            const ImVec4 color = ImLerp(Dark, Bright, frame < Brightest ? frame / Brightest : (Frames - frame) / (Frames - Brightest));
            if (bar.overtimeLeft > 0) draw->AddRectFilled(clip.At(-120, 41), clip.At(-120 + 240 * bar.overtimeLeft, 53), UiColor::ScaleAlpha(ImGui::ColorConvertFloat4ToU32(color), alpha));
        }

        // The movie's arrowhead, pointing right or, at a size below zero, left.
        void Arrowhead(const SceneStage& clip, float x, float y, float size, float alpha) {
            constexpr std::array<ImVec2, 6> Corners{{{0.15f, -4.25f}, {4.4f, 0}, {0.15f, 4.25f}, {-4.4f, 4.25f}, {-0.15f, 0}, {-4.4f, -4.25f}}};
            std::array<ImVec2, Corners.size()> corners;
            for (std::size_t index = 0; index < corners.size(); ++index)
                corners[size < 0 ? corners.size() - 1 - index : index] = clip.At(x + Corners[index].x * size, y + Corners[index].y * std::abs(size));
            ImGui::GetWindowDrawList()->AddConcavePolyFilled(corners.data(), static_cast<int>(corners.size()), UiColor::ScaleAlpha(IM_COL32(0xed, 0xed, 0xed, 0xff), alpha * ImGui::GetStyle().Alpha));
        }

        // Which way the payload goes, over the push's tip: its ring takes the attackers' colour while it rolls forward.
        void PayloadStatus(const SceneStage& clip, const TopBar& bar, bool red, float x, float shown) {
            constexpr float Size = 0.7f, Outer = 15.72f, Inner = 7.12f, RingY = -1.6f, ArrowX = 22, ArrowSize = 1.5f;
            constexpr ImU32 Still = IM_COL32(0xe4, 0xe4, 0xe4, 0xff), Blue = IM_COL32(48, 164, 217, 0xff), Red = IM_COL32(211, 46, 50, 0xff);
            const ImVec2 middle = clip.At(x, -16.4f);
            const SceneStage status{middle.x, middle.y, clip.k * Size};
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = shown * ImGui::GetStyle().Alpha;
            const ImU32 ring = UiColor::ScaleAlpha(bar.payloadPushed <= 0 ? Still : red ? Red : Blue, alpha);
            for (const auto [side, down] : {std::pair{-1.0f, -1.0f}, std::pair{1.0f, -1.0f}, std::pair{1.0f, 1.0f}, std::pair{-1.0f, 1.0f}})
                draw->AddQuadFilled(status.At(side * Outer, RingY), status.At(0, RingY + down * Outer), status.At(0, RingY + down * Inner), status.At(side * Inner, RingY), ring);
            const std::array<ImVec2, 5> mark{status.At(-2.3f, 16.4f), status.At(2.5f, 16.4f), status.At(2.5f, 18), status.At(0, 20.1f), status.At(-2.3f, 18)};
            draw->AddConvexPolyFilled(mark.data(), static_cast<int>(mark.size()), UiColor::ScaleAlpha(IM_COL32(0xed, 0xed, 0xed, 0xff), alpha));
            if (bar.payloadPushed) Arrowhead(status, ArrowX * static_cast<float>(bar.payloadPushed), RingY, ArrowSize * static_cast<float>(bar.payloadPushed), shown);
        }

        // Arrowheads beside the word run in on it and back out, 20 frames each time.
        void ContestingClip(const HudStage& stage, float y, float clock, float shown) {
            constexpr float Frames = 20, Gap = 2;
            constexpr std::array<std::array<float, 3>, 5> Steps{{{0, -4.4f, 1}, {7, -13.7f, 0.5f}, {10, -15, 0.5f}, {17, -2.4f, 1}, {Frames, -4.4f, 1}}}; // Frame, x and alpha.
            const std::string text = "CONTESTING";
            const SceneStage clip = TopClip(stage, 960, y);
            ClipText(clip, -103, 103, -9.8f, 16, HudAlign::Center, text, HudWhite, shown);
            const float frame = std::fmod(clock * MovieFrames, Frames), side = HudTextWidth(16 * clip.k, text) * 0.5f / clip.k + Gap;
            const auto next = std::find_if(Steps.begin() + 1, Steps.end() - 1, [frame](const auto& step) { return frame < step[0]; });
            const auto& last = *(next - 1);
            const float share = (frame - last[0]) / ((*next)[0] - last[0]), x = last[1] + ((*next)[1] - last[1]) * share, alpha = last[2] + ((*next)[2] - last[2]) * share;
            Arrowhead(clip, x - side, 0, 1, alpha * shown);
            Arrowhead(clip, side - x, 0, -1, alpha * shown);
        }

        void PushClip(const HudStage& stage, const TopBar& bar, float y, float clock, bool timed) {
            using HudArt::Piece;
            constexpr float BarLeft = -162, BarWidth = 324, TipMiddle = 9;
            const float shown = bar.pushShown;
            const SceneStage clip = TopClip(stage, 960, y, shown);
            const ObjectiveRecord& objective = *bar.objective;
            const bool red = (objective.attackers == Playback::NoTeam ? objective.lastAttacker : objective.attackers) == bar.teams[1];
            ClipPicture(clip, red ? Piece::PushTrackRed : Piece::PushTrackBlue, -166, 0, shown);
            const float tip = BarLeft + BarWidth * bar.payload;
            const ImVec2 from = clip.At(BarLeft, 2.8f), to = clip.At(BarLeft + BarWidth, 15.8f);
            HudPicture(HudArt::Get(red ? Piece::PushRed : Piece::PushBlue), from, to, shown, false, ImRect(from, clip.At(tip, 15.8f)));
            ClipPicture(clip, Piece::PushTip, tip - TipMiddle, -1, shown);
            Added([&] { ClipPicture(clip, red ? Piece::PushTipGlowRed : Piece::PushTipGlowBlue, tip - TipMiddle, -3, shown * TipGlow(clock)); });
            // How far the other team had got, in a match of pushes that has had one.
            if (!timed && objective.pushDistance > 0) {
                constexpr float MarkerFoot = 30;
                const float marker = BarLeft + BarWidth * Playback::TrackShare(objective.pushDistance);
                HudPicture(HudArt::Get(Piece::PushTip), clip.At(marker - TipMiddle, -10), clip.At(marker + TipMiddle, MarkerFoot), shown);
            }

            if (objective.attackers != Playback::NoTeam) PayloadStatus(clip, bar, red, tip, shown);
            if (bar.payloadContested) ContestingClip(stage, y + 30.2f, clock, shown);
            OvertimeClip(stage, bar, y + 36.5f, clock);
            if (!timed || bar.overtimeShown >= 1) return;
            // The time jumps at each second it counts loud: two minutes, one, a half, and the last ten.
            constexpr float JumpSeconds = 0.25f;
            const float left = Playback::SecondTimerLeft(objective, clock);
            const int whole = static_cast<int>(left);
            const bool loud = whole <= 10 || whole == 30 || whole == 60 || whole == 120;
            const float settled = loud ? Playback::EaseOut((std::min)((static_cast<float>(whole + 1) - left) / JumpSeconds, 1.0f)) : 1;
            ClipText(TopClip(stage, 960, y + 28, settled), -164, 164, 2, 40, HudAlign::Center, HudTime(left, 61), HudWhite, shown * (1 - bar.overtimeShown));
        }

        // A box leaning on the middle for each side, filling from there toward its outer edge with its share of the kills
        // that win.
        void KillsBoxes(const HudStage& stage, const TopBar& bar) {
            using HudArt::Piece;
            constexpr float Width = 140, Height = 44, Lean = 0.174f, Flat = 0.985f;
            auto* draw = ImGui::GetWindowDrawList();
            const ImU32 white = UiColor::ScaleAlpha(IM_COL32_WHITE, ImGui::GetStyle().Alpha);
            for (std::size_t side = 0; side < 2; ++side) {
                const bool right = side == 1;
                const auto team = std::find_if(std::begin(bar.objective->teams), std::end(bar.objective->teams), [&](const TeamObjectiveRecord& each) { return each.team == bar.teams[side]; });
                if (team == std::end(bar.objective->teams)) continue;
                const int kills = bar.goal - team->score;
                const SceneStage clip = right ? TopClip(stage, 1016.8f, 25.5f) : TopClip(stage, 903.7f, 25.1f);
                const auto at = [&](float x, float y) { return right ? clip.At(-x - Lean * y, y * Flat) : clip.At(x + Lean * y, y * Flat); };
                // From the box's inner edge outward x falls, on either side.
                const auto picture = [&](Piece piece, float left, float end, float top, float foot, float outer, float inner) {
                    if (const auto art = HudArt::Get(piece)) draw->AddImageQuad(art.texture, at(left, top), at(end, top), at(end, foot), at(left, foot), {outer, 0}, {inner, 0}, {inner, 1}, {outer, 1}, white);
                };

                picture(right ? Piece::KillsBoxRed : Piece::KillsBoxBlue, -Width, 0, 0, Height, right ? 1.0f : 0.0f, right ? 0.0f : 1.0f);
                const float reach = (Width - 1) * std::clamp(static_cast<float>(kills) / static_cast<float>((std::max)(bar.goal, 1)), 0.0f, 1.0f), shown = (reach - 1) / (Width - 2);
                if (reach > 1) picture(right ? Piece::KillsFillRed : Piece::KillsFillBlue, -reach, -1, 1, Height - 1, right ? 1.0f : 0.0f, right ? 1 - shown : shown);
                ClipText(TopClip(stage, right ? 1025 : 895, 32.2f), 0, 0, 0, 24, right ? HudAlign::Left : HudAlign::Right, std::to_string(kills), IM_COL32(242, 253, 253, 0xff));
            }
        }

        void TopCenterArt(const FightPicture& picture, const HudStage& stage) {
            using HudArt::Piece;
            constexpr ImU32 Title = IM_COL32(164, 255, 250, 0xff);
            const TopBar& bar = picture.top;
            const ObjectiveRecord* objective = bar.objective ? &*bar.objective : nullptr;
            const auto clock = static_cast<float>(picture.clock);
            const bool pushes = objective && Playback::PayloadMode(*objective);
            const SceneStage clip = TopClip(stage, 960, 0);
            if (bar.setupSeconds) {
                constexpr float GlowSize = 0.6f;
                const NumberStyle glowing{.color = HudWhite, .glow = IM_COL32(0x80, 0xff, 0xff, 0xff)};
                const auto line = [&](float lineTop, float em, const std::string& text) {
                    const ImVec2 at = TopClip(stage, 960, 93.5f).At(0, lineTop + MovieAscent(HudFace::SemiBold) * em);
                    NumberText(at.x - HudTextWidth(em * stage.scale, text) * 0.5f, at.y, GlowSize * stage.scale, em * stage.scale, text, glowing, 1);
                };

                line(2, 24, pushes ? "PAYLOAD SPAWNING IN" : "MATCH STARTING IN");
                line(22, 72, std::to_string(bar.setupSeconds));
            }
            if (objective && Playback::DeathmatchMode(*objective)) {
                KillsBoxes(stage, bar);
                ClipText(clip, -148, 148, 5.8f, 14, HudAlign::Center, "TIME REMAINING", Title);
                ClipText(clip, -48, 48, 27.1f, 32, HudAlign::Center, HudTime(Playback::SecondTimerLeft(*objective, clock), 60));
                ClipText(clip, -248, 248, 71.8f, 16, HudAlign::Center, std::to_string(bar.goal) + " to Win", IM_COL32(235, 235, 235, 0xff));
                return;
            }

            ClipPicture(clip, Piece::ScoreWings, -193, pushes ? 4.5f : 0.0f, 0.5f);
            if (pushes) {
                ClipText(clip, -148, 148, 5.8f, 14, HudAlign::Center, "TIME REMAINING", Title);
                const float left = Playback::SecondTimerLeft(*objective, clock);
                ClipText(clip, -48, 48, 21.5f, 32, HudAlign::Center, left >= 1 ? HudTime(left, 60) : "-");
                const bool ours = objective->attackers == bar.teams[0];
                for (const bool attacks : {true, false}) {
                    const float way = attacks ? objective->payload : objective->pushDistance;
                    const float from = attacks == ours ? -138.0f : 67.0f;
                    ClipText(clip, from, from + 76, 28.5f, 18, HudAlign::Center, way > 0 ? std::to_string(static_cast<int>(Playback::TrackShare(way) * 100)) + "%" : "-", IM_COL32(238, 238, 238, 0xff));
                }
                if (bar.pushShown > 0 && !bar.setupSeconds) PushClip(stage, bar, 100, clock, false);
                return;
            }

            ClipPicture(clip, Piece::ScoreShade, -64, 4, 0.215f);
            if (!objective) {
                ClipText(clip, -48, 48, 9, 18, HudAlign::Center, Duration(picture.clock));
            } else if (!bar.setupSeconds) {
                const float left = Playback::MainTimerLeft(*objective, clock);
                ClipText(clip, -48, 48, 9, 18, HudAlign::Center, objective->phase >= Playback::MatchRuns ? HudTime(objective->clockLength - left, 60) : left >= 1 ? std::to_string(static_cast<int>(left)) : "-");
            }

            const bool points = bar.points[0] >= 0;
            const auto& big = points ? bar.points : bar.kills;
            for (std::size_t side = 0; side < 2; ++side) {
                const float shift = side == 0 ? 0.0f : 120.0f;
                ClipText(clip, -88 + shift, -60 + shift, 14, 36, HudAlign::Right, std::to_string(big[side]));
                if (!points || bar.goal <= 0) continue;
                ClipText(clip, -63 + shift, -51 + shift, 33.5f, 14, HudAlign::Right, "/");
                ClipText(clip, -48 + shift, -20 + shift, 31, 18, HudAlign::Left, std::to_string(bar.goal));
            }
            if (bar.captureShown > 0) CaptureClip(stage, bar, clock);
            if (bar.pushShown > 0)
                PushClip(stage, bar, 94, clock, true);
            else if (objective)
                OvertimeClip(stage, bar, 150, clock);
        }

    } // namespace

    float TopOver(const Snapshot& s, const FightPicture& picture, const ImRect& area, bool keys) {
        const HudStage stage{area.Min, area.GetSize(), HudScale(area.GetSize())};
        if (HudArt::Get(HudArt::Piece::TeamHealthBlue) && HudArt::Get(HudArt::Piece::TeamHealthRed) && HudArt::Get(HudArt::Piece::ScoreWings)) {
            TeamCardsArt(s, picture, stage, 0, keys);
            TeamCardsArt(s, picture, stage, 1, keys);
            TopCenterArt(picture, stage);
            return stage.Top(98);
        }

        const float inset = std::round(ImGui::GetFontSize() * 0.8f);
        TeamRowOver(s, picture, 0, area.Min.x + inset, area.Min.y + inset, false, keys);
        TeamRowOver(s, picture, 1, area.Max.x - inset, area.Min.y + inset, true, keys);
        TopCenterOver(picture, std::round((area.Min.x + area.Max.x) * 0.5f), area.Min.y + inset);
        return area.Min.y + inset + TeamTileSizes(picture.top).height;
    }

    namespace {
        constexpr ImU32 NoticeOwn = IM_COL32(0xff, 0xcc, 0x00, 0xff);

        ImU32 NoticeColor(const Snapshot& s, const Player& player, const KillNotices& notices, int watching) {
            if (player.id == watching) return NoticeOwn;
            if (notices.viewersTeam < 0) return ViewTeamColor(s, player);
            return player.team == notices.viewersTeam ? GameAllyColor : GameEnemyColor;
        }

    } // namespace

    float KillFeedOver(const Snapshot& s, const FightPicture& picture, const ImRect& area) {
        // Every line keeps its middle in one place, and the names go outward from it.
        constexpr float NewestTop = 235, KillerEnd = 1493, KillerRight = 1555, CrossRight = 1605, VictimRight = 1655, VictimStart = 1663;
        constexpr float Lowest = NewestTop + Playback::FeedRise + Playback::FeedSpacing;
        const HudStage stage{area.Min, area.GetSize(), HudScale(area.GetSize())};
        const float k = stage.scale, styleAlpha = ImGui::GetStyle().Alpha, em = (std::max)(8.0f, 18 * k);
        auto* draw = ImGui::GetWindowDrawList();
        draw->PushClipRect(area.Min, area.Max, true);
        for (const auto& line : picture.notices.feed) {
            const Player* killer = PlayerById(s, line.killer);
            const Player* victim = PlayerById(s, line.victim);
            if (!killer || !victim || line.alpha <= 0) continue;
            const float top = NewestTop + line.y, baseline = stage.Bottom(top + 21);
            const auto at = [&](float x, float y) { return ImVec2(std::round(stage.Right(x)), std::round(stage.Bottom(y))); };
            const auto portrait = [&](const Player& player, float right) {
                const ImVec2 from = at(right - 50, top + 3.35f), to = at(right, top + 39.35f);
                if (const ImTextureID texture = ChampionPortraits::Get(player.champion)) draw->AddImage(texture, from, to, {0, 7.0f / 50}, {1, 43.0f / 50}, UiColor::ScaleAlpha(IM_COL32_WHITE, line.alpha * styleAlpha));
                draw->AddRect({from.x - 0.5f, from.y - 0.5f}, {to.x + 0.5f, to.y + 0.5f}, UiColor::ScaleAlpha(NoticeColor(s, player, picture.notices, picture.watching), line.alpha * styleAlpha));
            };

            Audience::DrawName(draw, HudNames(s, *killer), [&](const char* name) { HudFieldText(0, stage.Right(KillerEnd), baseline, em, HudAlign::Right, name, NoticeColor(s, *killer, picture.notices, picture.watching), line.alpha); });
            portrait(*killer, KillerRight);
            HudPicture(HudArt::Get(HudArt::Piece::KillCross), at(CrossRight - 50, top + 10), at(CrossRight, top + 34.25f), line.alpha);
            portrait(*victim, VictimRight);
            Audience::DrawName(draw, HudNames(s, *victim), [&](const char* name) { HudTextOn(stage.Right(VictimStart), baseline, em, name, NoticeColor(s, *victim, picture.notices, picture.watching), line.alpha); });
        }

        draw->PopClipRect();
        return stage.Bottom(Lowest);
    }

    std::string AccoladeText(Accolade what) {
        switch (what) {
            case Accolade::FirstBlood:
                return "FIRST BLOOD";
            case Accolade::DoubleKill:
                return "DOUBLE KILL";
            case Accolade::TripleKill:
                return "TRIPLE KILL";
            case Accolade::QuadraKill:
                return "QUADRA KILL";
            case Accolade::PentaKill:
                return "PENTA KILL";
            case Accolade::HexaKill:
                return "HEXA KILL";
            case Accolade::KillingSpree:
                return "KILLING SPREE (X3)";
            case Accolade::Rampage:
                return "RAMPAGE (X5)";
            case Accolade::Unstoppable:
                return "UNSTOPPABLE (X7)";
            case Accolade::Savage:
                return "SAVAGE (X9)";
            case Accolade::Immortal:
                return "IMMORTAL (X11)";
            case Accolade::Godlike:
                return "GODLIKE (X13)";
            case Accolade::Annihilation:
                return "ANNIHILATION!! (X15)";
            case Accolade::Shutdown:
                return "SHUTDOWN";
        }
        return {};
    }

    namespace {
        // The line's white words, its coloured ones, and whether those are red.
        std::tuple<std::string, std::string, bool> RewardWords(Playback::Reward what) {
            using Playback::Reward;
            switch (what) {
                case Reward::Kill:
                    return {"KILLED", "", true};
                case Reward::Assist:
                    return {"Eliminated", "", true};
                case Reward::Durable:
                    return {"", "DURABLE", true};
                case Reward::Healer:
                    return {"", "HEALER", true};
                case Reward::StrongDefense:
                    return {"Strong", "DEFENSE", true};
                case Reward::DamageDealer:
                    return {"Damage", "DEALER", true};
                case Reward::PointCaptured:
                    return {"Point", "CAPTURED", false};
                case Reward::PointControl:
                    return {"Point", "CONTROL", false};
                case Reward::PointContesting:
                    return {"Point", "CONTESTING", false};
                case Reward::PushPayload:
                    return {"", "PUSH PAYLOAD", false};
                case Reward::PayloadContesting:
                    return {"", "PAYLOAD CONTESTING", false};
            }
            return {};
        }

        // It grows out of the crosshair as it goes.
        void KillMarkOver(ImVec2 middle, float k, float age) {
            constexpr float GrowSeconds = 0.5f, FadeAfter = 0.4f, FadeSeconds = 0.25f, Smallest = 0.1f, Largest = 0.85f, X = -2, Y = -1, Left = -16.3f, Top = -21.6f;
            const float scale = Smallest + (Largest - Smallest) * (std::min)(age / GrowSeconds, 1.0f), alpha = Largest * std::clamp(1 - (age - FadeAfter) / FadeSeconds, 0.0f, 1.0f);
            if (alpha <= 0) return;
            const auto mark = HudArt::Get(HudArt::Piece::KillMark);
            const ImVec2 from(middle.x + (X + Left * scale) * k, middle.y + (Y + Top * scale) * k);
            HudPicture(mark, from, {from.x + mark.width * scale * k, from.y + mark.height * scale * k}, alpha);
        }

    } // namespace

    void KillRewardsOver(const Snapshot& s, const FightPicture& picture, ImVec2 at, ImVec2 size, float foot, float lowest) {
        const KillNotices& notices = picture.notices;
        if (notices.rewards.empty() && !notices.notify) return;
        const ImVec2 stageSize(size.x, size.y - foot);
        const HudStage stage{at, stageSize, HudScale(stageSize)};
        const float k = stage.scale;
        auto* draw = ImGui::GetWindowDrawList();
        draw->PushClipRect(at, {at.x + size.x, at.y + size.y}, true);
        constexpr float Gap = 10, FieldTop = -19, MarkTop = -13.8f, MarkGap = 5;
        const auto emOf = [k](float scale) { return FontPixels(24 * k * scale); };
        float raised = 0;
        for (const auto& line : notices.rewards)
            if (line.alpha > 0) raised = (std::max)(raised, stage.Center(line.y) + 12 * k * line.scale - lowest);
        for (const auto& line : notices.rewards) {
            const Player* victim = PlayerById(s, line.note.victim);
            const auto [title, told, red] = RewardWords(line.note.what);
            const StreamerMode::Names subtitle = victim ? HudNames(s, *victim) : StreamerMode::Names{told, told};
            const ImU32 color = victim ? NoticeColor(s, *victim, notices, picture.watching) : red ? GameEnemyColor : GameAllyColor;
            const std::string amount = line.note.amount ? std::to_string(line.note.amount) : "";
            const float em = emOf(line.scale), unit = k * line.scale, titleWidth = HudTextWidth(em, title), subtitleWidth = Audience::NameWidth(subtitle, [&](const char* name) { return HudTextWidth(em, name); });
            const float width = subtitleWidth + (titleWidth > 0 ? titleWidth + Gap * unit : 0) + (amount.empty() ? 0 : HudTextWidth(em, amount) + Gap * unit);
            const float top = stage.Center(line.y) - raised, baseline = top + FieldTop * unit + MovieAscent(HudFace::SemiBold) * em;
            float x = stage.Middle(960) - width * 0.5f;
            const auto write = [&](const std::string& text, float textWidth, ImU32 textColor) {
                if (textWidth <= 0) return;
                HudTextOn(x, baseline, em, text, textColor, line.alpha);
                x += textWidth + Gap * unit;
            };

            write(title, titleWidth, IM_COL32_WHITE);
            if (subtitleWidth > 0) {
                Audience::DrawName(draw, subtitle, [&](const char* name) { HudTextOn(x, baseline, em, name, color, line.alpha); });
                x += subtitleWidth + Gap * unit;
            }
            if (amount.empty()) continue;
            write(amount, HudTextWidth(em, amount), IM_COL32_WHITE);
            CreditsMark({x - (Gap - MarkGap) * unit, top + MarkTop * unit}, unit, line.alpha);
        }
        if (notices.killAge) KillMarkOver({at.x + size.x * 0.5f, at.y + size.y * 0.5f}, k, *notices.killAge);
        if (const auto& notify = notices.notify; notify && notify->alpha > 0) {
            constexpr float ClipY = 320, TextTop = -45.9f;
            const NumberStyle style{.color = IM_COL32(0xee, 0xee, 0xee, 0xff), .glow = notify->opponents ? 0 : IM_COL32(80, 219, 239, 0xff)};
            const float unit = k * notify->scale, em = FontPixels(72 * unit);
            const HudArt::Picture behind = HudArt::Get(notify->opponents ? HudArt::Piece::NotifyGlowRed : HudArt::Piece::NotifyGlowBlue);
            const ImVec2 middle(stage.Middle(960), stage.Center(ClipY)), half(behind.width * 0.5f * unit, behind.height * 0.5f * unit);
            Added([&] { HudPicture(behind, {middle.x - half.x, middle.y - half.y}, {middle.x + half.x, middle.y + half.y}, notify->alpha * 0.5f); });
            NumberText(middle.x - HudTextWidth(em, notify->text) * 0.5f, middle.y + TextTop * unit + MovieAscent(HudFace::SemiBold) * em, unit, em, notify->text, style, notify->alpha);
        }

        draw->PopClipRect();
    }

} // namespace MatchLedger::Ui::Detail
