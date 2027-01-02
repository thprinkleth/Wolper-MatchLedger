#include "Ui/MatchLedgerUiCommon.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <string>
#include <vector>

#include "FightView/MatchLedgerKillcamLayer.h"
#include "Model/MatchLedgerCombat.h"
#include "Model/MatchLedgerPlayback.h"
#include "src/Overlay/Audience.h"
#include "src/Overlay/HudCard.h"

namespace MatchLedger::Ui::Detail {

    namespace {
        // The cards over the game.
        enum class CardKind {
            None,
            Death,
            Round,
            Players,
            Report
        };

        // A card's measures are given at the menu's own font size and grow with the interface.
        constexpr float BaseFont = 17.0f;
        constexpr float Body = 15.0f / BaseFont;
        constexpr float Small = 12.0f / BaseFont;
        constexpr float Large = 20.0f / BaseFont;
        constexpr float CapsPixels = 11.0f;
        constexpr float CapsTracking = 0.14f;
        constexpr float CardOpacity = 0.94f;
        constexpr float CardRounding = 10.0f;
        constexpr float BandHeight = 30.0f;
        constexpr float HeadHeight = 24.0f;
        constexpr float FootHeight = 28.0f;
        constexpr float RowHeight = 40.0f;
        constexpr float SlimRow = 32.0f;
        constexpr float RailWidth = 26.0f;
        constexpr float Pad = 14.0f;
        // A card fades out over its last moments instead of cutting.
        constexpr double FadeOutSeconds = 0.3;

        struct Card {
            HudCard::Palette palette;
            ImDrawList* draw = nullptr;
            ImVec2 origin;
            float width = 0;
            float unit = 1;
            float alpha = 1;
            int rows = 0;
            bool open = false;

            float Right() const {
                return origin.x + width;
            }
        };

        enum class Edge {
            Top,
            Middle,
            Bottom
        };

        ImGuiWindowFlags CardFlags() {
            constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoMove;
            // Only the pointer the game shows can reach a card's close button.
            return KillcamLayer::GameCursorShown() ? flags : flags | ImGuiWindowFlags_NoInputs;
        }

        bool BeginCard(Card& card, const char* id, float width, float anchorY, bool fromBottom, float presence) {
            const ImGuiViewport* viewport = ImGui::GetMainViewport();
            card.unit = ImGui::GetFontSize() / BaseFont;
            card.width = std::round((std::min)(width * card.unit, viewport->WorkSize.x - 40));
            card.palette = HudCard::DefaultPalette(CardOpacity);
            const float appear = AppearAnimation(ImHashStr(id), 16.0f);
            card.alpha = appear * presence;
            // It settles from the edge it hangs from.
            const float left = (1.0f - appear) * (1.0f - appear);
            const float slide = ReduceMotion() ? 0.0f : left * 10.0f * card.unit * (fromBottom ? 1.0f : -1.0f);
            ImGui::SetNextWindowPos({std::round(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f), std::round(anchorY + slide)}, ImGuiCond_Always, {0.5f, fromBottom ? 1.0f : 0.0f});
            ImGui::SetNextWindowSize({card.width, 0});
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {0, 0});
            ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, {1, 1});
            card.open = ImGui::Begin(id, nullptr, CardFlags());
            if (!card.open) return false;

            card.draw = ImGui::GetWindowDrawList();
            card.origin = ImGui::GetWindowPos();
            card.rows = 0;
            // The window's height is last frame's, which must not clip a card that grew.
            card.draw->PushClipRectFullScreen();
            // The slab goes under everything once the card's height is known.
            card.draw->ChannelsSplit(2);
            card.draw->ChannelsSetCurrent(1);
            return true;
        }

        void EndCard(Card& card) {
            if (card.open) {
                const float rounding = CardRounding * card.unit;
                const ImVec2 maximum(card.Right(), ImGui::GetCursorScreenPos().y);
                card.draw->ChannelsSetCurrent(0);
                card.draw->AddRectFilled(card.origin, maximum, card.palette.panel, rounding);
                card.draw->ChannelsMerge();
                card.draw->AddRect(card.origin, maximum, card.palette.border, rounding, 0, 1.0f);
                card.draw->PopClipRect();
                if (card.alpha < 1.0f) {
                    for (ImDrawVert& vertex : card.draw->VtxBuffer)
                        vertex.col = UiColor::ScaleAlpha(vertex.col, card.alpha);
                }
            }

            ImGui::End();
            ImGui::PopStyleVar(4);
        }

        // A darker strip across the card. Returns its top left corner.
        ImVec2 Strip(Card& card, float height, Edge edge) {
            const ImVec2 at(card.origin.x, ImGui::GetCursorScreenPos().y);
            const ImVec2 maximum(card.Right(), at.y + height);
            const ImDrawFlags corners = edge == Edge::Top ? ImDrawFlags_RoundCornersTop : edge == Edge::Bottom ? ImDrawFlags_RoundCornersBottom : ImDrawFlags_RoundCornersNone;
            card.draw->AddRectFilled(at, maximum, card.palette.band, edge == Edge::Middle ? 0.0f : CardRounding * card.unit, corners);
            if (edge != Edge::Top) card.draw->AddLine(at, {maximum.x, at.y}, card.palette.hairline, 1.0f);
            if (edge != Edge::Bottom) card.draw->AddLine({at.x, maximum.y - 1}, {maximum.x, maximum.y - 1}, card.palette.hairline, 1.0f);
            ImGui::Dummy({card.width, height});
            card.rows = 0;
            return at;
        }

        // One row of the card, tinted towards `accent` where it is not zero. Returns its top left corner.
        ImVec2 Row(Card& card, float height, ImU32 accent = 0, float tint = 0.22f) {
            const ImVec2 at(card.origin.x, ImGui::GetCursorScreenPos().y);
            HudCard::RowBackground(card.palette, at, {card.Right(), at.y + height}, card.rows, accent, tint, card.rows > 0);
            ImGui::Dummy({card.width, height});
            ++card.rows;
            return at;
        }

        float CapsWidth(const Card& card, const std::string& text) {
            return HudCard::TrackedWidth(StrongFont(), CapsPixels * card.unit, CapsTracking, text.c_str());
        }

        // Tracked capitals, as the scoreboard labels its teams. Returns the right edge.
        float Caps(const Card& card, float x, float centerY, const std::string& text, ImU32 color) {
            const float size = CapsPixels * card.unit;
            HudCard::TrackedText(card.draw, StrongFont(), size, CapsTracking, {std::round(x), std::round(centerY - size * 0.5f)}, color, text.c_str());
            return x + CapsWidth(card, text);
        }

        float LineTop(float centerY, float scale) {
            return centerY - ImGui::GetFontSize() * scale * 0.5f;
        }

        // The card's first strip: its name in capitals and what it is about at the right end.
        void Header(Card& card, std::string title, const std::vector<UiWidgets::Fact>& facts) {
            const float height = std::round(BandHeight * card.unit), pad = Pad * card.unit;
            const ImVec2 at = Strip(card, height, Edge::Top);
            const float centerY = at.y + height * 0.5f;
            std::transform(title.begin(), title.end(), title.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
            const float titleEnd = Caps(card, at.x + pad, centerY, title, card.palette.text);
            const float factsWidth = (std::min)(card.Right() - pad - titleEnd - pad, UiWidgets::FactLineWidth(facts, Small));
            UiWidgets::FactLine({card.Right() - pad - factsWidth, LineTop(centerY, Small)}, factsWidth, facts, Small);
        }

        // A strip that names the rows under it.
        ImVec2 SectionHead(Card& card, const std::string& title, const std::string& note = {}, ImU32 noteColor = 0) {
            const float height = std::round(HeadHeight * card.unit), pad = Pad * card.unit;
            const ImVec2 at = Strip(card, height, Edge::Middle);
            const float centerY = at.y + height * 0.5f;
            if (!title.empty()) TextAt({at.x + pad, LineTop(centerY, Small)}, card.width * 0.6f, title, card.palette.textMuted, false, Small);
            if (!note.empty()) RightText(card.Right() - pad, LineTop(centerY, Small), note, noteColor ? noteColor : card.palette.textMuted, noteColor != 0, Small);
            return at;
        }

        ImU32 SideColor(const Snapshot& s, const Player& p) {
            return p.team >= 0 && p.team == Sides(s).first ? HudCard::Ally : HudCard::Enemy;
        }

        // A champion portrait in its team's frame, as the scoreboard draws them.
        void CardPortrait(const Card& card, const Snapshot& s, const Player& p, ImVec2 at, float size) {
            Portrait(p.champion, at, size);
            card.draw->AddRect(at, {at.x + size, at.y + size}, UiColor::WithAlpha(SideColor(s, p), 190u), PortraitRounding(size));
        }

        void NameAt(ImVec2 position, float width, const StreamerMode::Names& names, ImU32 color, float scale) {
            Audience::DrawName(ImGui::GetWindowDrawList(), names, [&](const char* name) { TextAt(position, width, name, color, true, scale); });
        }

        // A small portrait and a name inside a line of small text. Returns where the line goes on.
        float InlinePlayer(const Card& card, const Snapshot& s, const Player& p, float x, float centerY, float right) {
            const float icon = std::round(15.0f * card.unit), gap = 5.0f * card.unit;
            if (x + icon > right) return x;
            CardPortrait(card, s, p, {x, std::round(centerY - icon * 0.5f)}, icon);
            x += icon + gap;
            const StreamerMode::Names names = PlayerNames(s, p);
            const float width = (std::min)(right - x, Audience::NameWidth(names, [](const char* name) { return TextWidth(name, true, Small); }) + 2);
            NameAt({x, LineTop(centerY, Small)}, width, names, NameColor(p), Small);
            return x + width + gap;
        }

        // "Heals <player> most": small text, a player, and the rest of the text.
        void LineWithPlayer(const Card& card, const Snapshot& s, float x, float centerY, float width, const std::string& before, const Player& p, const std::string& after) {
            const float right = x + width, textY = LineTop(centerY, Small);
            TextAt({x, textY}, width, before, card.palette.textMuted, false, Small);
            x = InlinePlayer(card, s, p, x + TextWidth(before, false, Small) + 5.0f * card.unit, centerY, right);
            if (x < right) TextAt({x, textY}, right - x, after, card.palette.textMuted, false, Small);
        }

        // Portrait, name and a muted line under the name, centred on the row.
        void PlayerLines(const Card& card, const Snapshot& s, const Player& p, float x, float centerY, float width, const std::string& detail, ImU32 detailColor = 0, float portrait = 30.0f) {
            const float size = std::round(portrait * card.unit), gap = 10.0f * card.unit;
            CardPortrait(card, s, p, {x, std::round(centerY - size * 0.5f)}, size);
            const float textX = x + size + gap, textWidth = width - size - gap;
            if (detail.empty()) {
                NameAt({textX, LineTop(centerY, Body)}, textWidth, PlayerNames(s, p), NameColor(p), Body);
                return;
            }
            const float font = ImGui::GetFontSize();
            NameAt({textX, centerY - font * Body - 1}, textWidth, PlayerNames(s, p), NameColor(p), Body);
            TextAt({textX, centerY + 1}, textWidth, detail, detailColor ? detailColor : card.palette.textMuted, false, Small);
        }

        // "4 : 2" centred on a point, each number in its own colour.
        void PairText(const Card& card, float centerX, float y, const std::string& left, const std::string& right, ImU32 leftColor, ImU32 rightColor, float scale = Body) {
            const float leftWidth = TextWidth(left, true, scale), colonWidth = TextWidth(" : ", true, scale), rightWidth = TextWidth(right, true, scale);
            float x = std::round(centerX - (leftWidth + colonWidth + rightWidth) * 0.5f);
            TextAt({x, y}, leftWidth + 2, left, leftColor, true, scale);
            x += leftWidth;
            TextAt({x, y}, colonWidth + 2, " : ", card.palette.textFaint, true, scale);
            x += colonWidth;
            TextAt({x, y}, rightWidth + 2, right, rightColor, true, scale);
        }

        // A value over its label, centred in a cell.
        void StatCell(const Card& card, float left, float width, float centerY, const std::string& label, const std::string& value, ImU32 color) {
            const float font = ImGui::GetFontSize();
            CenterText(left, width, centerY - font * Body - 1, value, color, true, Body);
            CenterText(left, width, centerY + 2, label, card.palette.textMuted, false, Small);
        }

        void PairCell(const Card& card, float left, float width, float centerY, const std::string& label, const std::string& yours, const std::string& theirs) {
            const float font = ImGui::GetFontSize();
            PairText(card, left + width * 0.5f, centerY - font * Body - 1, yours, theirs, HudCard::Ally, HudCard::Enemy);
            CenterText(left, width, centerY + 2, label, card.palette.textMuted, false, Small);
        }

        void SlimBar(const Card& card, ImVec2 at, float width, double value, double maximum, ImU32 color, bool fromRight = false) {
            const float height = std::round(6.0f * card.unit);
            card.draw->AddRectFilled(at, {at.x + width, at.y + height}, card.palette.slot, height * 0.5f);
            if (maximum <= 0 || value <= 0) return;
            const float fill = (std::max)(height, width * static_cast<float>(std::clamp(value / maximum, 0.0, 1.0)));
            card.draw->AddRectFilled({fromRight ? at.x + width - fill : at.x, at.y}, {fromRight ? at.x + width : at.x + fill, at.y + height}, color, height * 0.5f);
        }

        struct MomentState {
            std::uint64_t session = 0;
            double instance = 0;
            double remaining = HudPopupSeconds;
            bool shown = false;
            bool closed = false;
            std::chrono::steady_clock::time_point lastDrawnAt{};
            int lastFrame = -2;
        };

        std::array<MomentState, 5> momentStates{};

        MomentState& StateOf(CardKind kind) {
            return momentStates[static_cast<std::size_t>(kind)];
        }

        double MomentInstance(const Snapshot& s, CardKind kind) {
            if (kind == CardKind::Death) return s.recap.diedAt;
            if (kind == CardKind::Round) return static_cast<double>(s.points.size());
            return 0;
        }

        // The share of its time a card that showed by itself has left. Time stands still under the pointer.
        float StepMomentTimer(const Snapshot& s, CardKind kind, bool hovered) {
            auto& state = StateOf(kind);
            const double instance = MomentInstance(s, kind);
            const auto now = std::chrono::steady_clock::now();
            const int frame = ImGui::GetFrameCount();
            if (!state.shown || state.session != s.session || state.instance != instance) {
                state = {s.session, instance, HudPopupSeconds, true, false, now, frame};
                return 1.0f;
            }
            if (state.lastFrame == frame - 1 && !hovered) {
                const double elapsed = std::chrono::duration<double>(now - state.lastDrawnAt).count();
                state.remaining = (std::max)(0.0, state.remaining - std::clamp(elapsed, 0.0, 0.25));
            }
            state.lastDrawnAt = now;
            state.lastFrame = frame;
            if (state.remaining <= 0.0) state.closed = true;
            return static_cast<float>(std::clamp(state.remaining / HudPopupSeconds, 0.0, 1.0));
        }

        void CloseMoment(const Snapshot& s, CardKind kind) {
            auto& state = StateOf(kind);
            state.session = s.session;
            state.instance = MomentInstance(s, kind);
            state.shown = true;
            state.closed = true;
        }

        // How far a card that showed by itself has faded as its time runs out.
        float MomentPresence(const Snapshot& s, CardKind kind) {
            const auto& state = StateOf(kind);
            if (!state.shown || state.session != s.session || state.instance != MomentInstance(s, kind)) return 1.0f;
            return static_cast<float>(std::clamp(state.remaining / FadeOutSeconds, 0.0, 1.0));
        }

        // The card's last strip, its time running out along its top edge.
        void Foot(Card& card, const Snapshot& s, CardKind kind) {
            const float u = card.unit, height = std::round(FootHeight * u), pad = Pad * u;
            const ImVec2 at = Strip(card, height, Edge::Bottom);
            const float centerY = at.y + height * 0.5f;
            const bool hovered = KillcamLayer::GameCursorShown() && ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
            const float left = StepMomentTimer(s, kind, hovered);
            card.draw->AddRectFilled(at, {at.x + card.width * left, at.y + std::round(2.0f * u)}, hovered ? card.palette.textFaint : Palette::Accent);
            if (!KillcamLayer::GameCursorShown()) return;

            const float size = std::round(20.0f * u);
            const ImVec2 button(card.Right() - pad * 0.5f - size, std::round(centerY - size * 0.5f));
            ImGui::SetCursorScreenPos(button);
            const bool pressed = ImGui::InvisibleButton("##closeCard", {size, size});
            const bool over = ImGui::IsItemHovered();
            if (over) {
                card.draw->AddRectFilled(button, {button.x + size, button.y + size}, card.palette.rowEven, 5.0f * u);
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            }
            const ImVec2 center(button.x + size * 0.5f, button.y + size * 0.5f);
            const float arm = size * 0.2f;
            const ImU32 cross = over ? card.palette.text : card.palette.textMuted;
            card.draw->AddLine({center.x - arm, center.y - arm}, {center.x + arm, center.y + arm}, cross, 1.5f);
            card.draw->AddLine({center.x - arm, center.y + arm}, {center.x + arm, center.y - arm}, cross, 1.5f);
            ImGui::SetCursorScreenPos({at.x, at.y + height});
            ImGui::Dummy({0, 0});
            if (pressed) CloseMoment(s, kind);
        }

        float TopAnchor() {
            const ImGuiViewport* viewport = ImGui::GetMainViewport();
            return viewport->WorkPos.y + viewport->WorkSize.y * 0.09f;
        }

        const SourceSlot* SlotOf(int slot) {
            const auto found = std::find_if(DamageSourceSlots.begin(), DamageSourceSlots.end(), [slot](const SourceSlot& entry) { return entry.slot == slot; });
            return found == DamageSourceSlots.end() ? nullptr : &*found;
        }

        // What was found, and how sure the check is in a chip at the right end.
        void Finding(const Card& card, float right, float centerY, const Player& p) {
            const ImU32 color = DetectionColor(p.combat.detection);
            const char* level = DetectionLabel(p.combat.detection);
            const float chipX = right - HudCard::ChipWidth(level, card.unit);
            HudCard::Chip(chipX, centerY, level, color, UiColor::WithAlpha(color, 44u), card.unit);
            RightText(chipX - 8.0f * card.unit, LineTop(centerY, Small), CheatKindLabel(p.combat, true), card.palette.text, true, Small);
        }

        void DeathCard(const Snapshot& s, const Player& local, const DeathRecap& recap, float foot) {
            const ImGuiViewport* viewport = ImGui::GetMainViewport();
            const float anchor = foot > 0 ? foot : viewport->WorkPos.y + viewport->WorkSize.y * 0.95f;
            Card card;
            if (BeginCard(card, "###WolperLedgerDeathCard", 540, anchor, true, MomentPresence(s, CardKind::Death))) {
                const float u = card.unit, pad = Pad * u;
                const auto* killer = PlayerById(s, recap.killer);
                Header(card, killer ? "Killed by" : "You died", {{"This life", card.palette.textFaint}, {Duration(recap.lifeSeconds), card.palette.text, true}, {Counted(static_cast<std::uint64_t>(recap.lifeKills), "kill", "kills"), card.palette.textMuted}});
                if (killer) {
                    const float height = std::round(58.0f * u);
                    const ImVec2 at = Row(card, height, HudCard::Enemy);
                    const float centerY = at.y + height * 0.5f, cell = 96.0f * u, cells = cell * 3;
                    PlayerLines(card, s, *killer, at.x + pad, centerY, card.width - pad * 2 - cells, ChampionName(*killer), 0, 40.0f);
                    const Pair theirs = Relationship(s, killer->id, local.id), yours = Relationship(s, local.id, killer->id);
                    const float cellsX = card.Right() - pad * 0.5f - cells;
                    PairCell(card, cellsX, cell, centerY, "Kills", std::to_string(yours.kills), std::to_string(theirs.kills));
                    PairCell(card, cellsX + cell, cell, centerY, "Damage", Compact(yours.damage), Compact(theirs.damage));
                    StatCell(card, cellsX + cell * 2, cell, centerY, "Their hit rate", Rate(theirs.aim.hits, theirs.aim.shots), card.palette.text);
                    if (Flagged(*killer)) {
                        const ImVec2 flagged = Row(card, std::round(SlimRow * u), DetectionColor(killer->combat.detection), 0.12f);
                        const float flaggedY = flagged.y + std::round(SlimRow * u) * 0.5f;
                        TextAt({flagged.x + pad, LineTop(flaggedY, Small)}, card.width * 0.5f, "Cheat check", card.palette.textMuted, false, Small);
                        Finding(card, card.Right() - pad, flaggedY, *killer);
                    }
                }

                constexpr std::size_t MostSources = 5;
                const std::size_t shown = (std::min)(recap.hits.size(), MostSources);
                if (shown) {
                    double total = 0;
                    for (const auto& hit : recap.hits)
                        total += hit.amount;
                    SectionHead(card, "What hit you, last 5 seconds", Number(total), HudCard::Damage);
                    const float rowHeight = std::round(SlimRow * u), amountWidth = 58.0f * u, barWidth = 110.0f * u, chipRoom = 78.0f * u;
                    for (std::size_t i = 0; i < shown; ++i) {
                        const auto& hit = recap.hits[i];
                        const auto* attacker = PlayerById(s, hit.attacker);
                        const ImVec2 at = Row(card, rowHeight, HudCard::Enemy, 0.10f);
                        const float centerY = at.y + rowHeight * 0.5f;
                        const float nameWidth = card.width - pad * 2 - amountWidth - barWidth - chipRoom - 20.0f * u;
                        if (attacker)
                            PlayerLines(card, s, *attacker, at.x + pad, centerY, nameWidth, {}, 0, 24.0f);
                        else
                            TextAt({at.x + pad, LineTop(centerY, Body)}, nameWidth, "Unknown", card.palette.textMuted, false, Body);
                        const float chipX = at.x + pad + nameWidth + 8.0f * u;
                        if (const auto* source = SlotOf(hit.slot))
                            HudCard::Chip(chipX, centerY, source->name, UiColor::Lerp(source->color, IM_COL32_WHITE, 0.45f), UiColor::WithAlpha(source->color, 60u), u);
                        else
                            HudCard::Chip(chipX, centerY, "Other", card.palette.textMuted, card.palette.slot, u);
                        const float barX = card.Right() - pad - amountWidth - barWidth;
                        SlimBar(card, {barX, std::round(centerY - 3.0f * u)}, barWidth, hit.amount, recap.hits.front().amount, HudCard::Damage);
                        RightText(card.Right() - pad, LineTop(centerY, Body), Number(hit.amount), HudCard::Damage, true, Body);
                    }
                }

                if (const auto* healer = PlayerById(s, recap.topHealer)) {
                    SectionHead(card, "Who kept you alive");
                    const float rowHeight = std::round(SlimRow * u);
                    const ImVec2 at = Row(card, rowHeight, HudCard::Ally, 0.10f);
                    const float centerY = at.y + rowHeight * 0.5f;
                    PlayerLines(card, s, *healer, at.x + pad, centerY, card.width * 0.6f, {}, 0, 24.0f);
                    RightText(card.Right() - pad, LineTop(centerY, Body), Number(recap.topHealing), HudCard::Healing, true, Body);
                }
                Foot(card, s, CardKind::Death);
            }

            EndCard(card);
        }

        struct RoundNote {
            const Player* player;
            std::string text;
            const Player* other = nullptr;
            std::string after;
        };

        std::vector<RoundNote> RoundNotes(const Snapshot& s, const Player& local) {
            std::vector<RoundNote> notes;
            const Player* mostKills = nullptr;
            const Player* mostDamaged = nullptr;
            std::uint64_t kills = 0;
            double damage = 0;
            for (const auto& [id, other] : s.players) {
                if (!Opponents(local, other)) continue;
                if (const auto theirs = Relationship(s, id, local.id).kills; theirs > kills) {
                    kills = theirs;
                    mostKills = &other;
                }
                if (const auto yours = Relationship(s, local.id, id).damage; yours > damage) {
                    damage = yours;
                    mostDamaged = &other;
                }
            }
            if (mostKills) notes.push_back({mostKills, "Killed you most, " + Counted(kills, "time", "times")});
            for (const auto* support : Supports(s, -1)) {
                if (!Opponents(local, *support)) continue;
                const auto recipients = Recipients(s, *support);
                if (recipients.empty()) continue;
                double total = 0;
                for (const auto& recipient : recipients)
                    total += recipient.healing;
                notes.push_back({support, "Heals", recipients.front().player, "most, " + Percent(100.0 * recipients.front().healing / total)});
                break;
            }
            if (mostDamaged) notes.push_back({mostDamaged, "You hit them hardest, " + Compact(damage)});
            if (const auto versus = VersusAverage(s, local); !versus.empty()) notes.push_back({&local, versus});
            constexpr std::size_t MostNotes = 3;
            if (notes.size() > MostNotes) notes.resize(MostNotes);
            return notes;
        }

        // A stat's two sides, mirrored about its name.
        void MirrorLine(const Card& card, float x, float centerY, float width, const char* label, double left, double right, bool counted) {
            const float u = card.unit, labelWidth = 84.0f * u, valueWidth = 54.0f * u, gap = 8.0f * u;
            const float barWidth = (width - labelWidth - (valueWidth + gap) * 2) * 0.5f;
            const float center = x + width * 0.5f, largest = static_cast<float>((std::max)(left, right));
            const auto text = [counted](double value) { return counted ? Number(value) : Compact(value); };
            const float textY = LineTop(centerY, Body), barY = std::round(centerY - 3.0f * u);
            RightText(x + valueWidth, textY, text(left), left >= right ? card.palette.text : card.palette.textMuted, left >= right, Body);
            SlimBar(card, {x + valueWidth + gap, barY}, barWidth, left, largest, HudCard::Ally, true);
            CenterText(center - labelWidth * 0.5f, labelWidth, LineTop(centerY, Small), label, card.palette.textMuted, false, Small);
            SlimBar(card, {center + labelWidth * 0.5f, barY}, barWidth, right, largest, HudCard::Enemy);
            TextAt({x + width - valueWidth, textY}, valueWidth, text(right), right >= left ? card.palette.text : card.palette.textMuted, right >= left, Body);
        }

        void CheatCheckCell(const Card& card, const Snapshot& s, float x, float width, float top) {
            const float u = card.unit, font = ImGui::GetFontSize();
            const Player* worst = nullptr;
            std::size_t checked = 0;
            for (const auto& [id, p] : s.players) {
                checked += p.combat.detection != Detection::Unavailable;
                if (Flagged(p) && (!worst || p.combat.detection > worst->combat.detection)) worst = &p;
            }
            TextAt({x, top}, width, "Cheat check", card.palette.textMuted, false, Small);
            const float valueY = top + font * Small + 3.0f * u;
            if (!worst) {
                TextAt({x, valueY}, width, checked ? "Nothing unusual" : "No data yet", checked ? HudCard::Win : card.palette.textMuted, true, Body);
                if (checked) TextAt({x, valueY + font * Body + 3.0f * u}, width, std::to_string(checked) + " of " + std::to_string(s.players.size()) + " checked", card.palette.textMuted, false, Small);
                return;
            }
            TextAt({x, valueY}, width, DetectionLabel(worst->combat.detection), DetectionColor(worst->combat.detection), true, Body);
            const float lineY = valueY + font * Body + 3.0f * u, icon = std::round(18.0f * u);
            CardPortrait(card, s, *worst, {x, lineY}, icon);
            NameAt({x + icon + 6.0f * u, lineY + (icon - font * Small) * 0.5f}, width - icon - 6.0f * u, PlayerNames(s, *worst), card.palette.text, Small);
        }

        void RoundCard(const Snapshot& s, const Player& local) {
            Card card;
            if (BeginCard(card, "###WolperLedgerRoundCard", 920, TopAnchor(), false, MomentPresence(s, CardKind::Round))) {
                const float u = card.unit, pad = Pad * u, font = ImGui::GetFontSize();
                const int firstTeam = Sides(s).first;
                const bool yoursScored = !s.points.empty() && s.points.back().team == firstTeam;
                Header(card, "Between rounds", {{MapName(s), card.palette.textMuted}, {Duration(s.seconds), card.palette.text, true}});

                const float lineHeight = std::round(30.0f * u), bodyHeight = lineHeight * 4 + std::round(HeadHeight * u);
                const ImVec2 at = Row(card, bodyHeight);
                const float scoreWidth = 200.0f * u, notesWidth = 290.0f * u, roundWidth = card.width - scoreWidth - notesWidth;
                const float roundX = at.x + scoreWidth, notesX = roundX + roundWidth, headY = at.y + std::round(HeadHeight * u) * 0.5f;
                card.draw->AddLine({roundX, at.y}, {roundX, at.y + bodyHeight}, card.palette.hairline, 1.0f);
                card.draw->AddLine({notesX, at.y}, {notesX, at.y + bodyHeight}, card.palette.hairline, 1.0f);

                // Who scored, the score and the points so far.
                const float headTextY = LineTop(headY, Small);
                TextAt({at.x + pad, headTextY}, scoreWidth - pad * 2, std::string(SideName(s, yoursScored)) + " scored", yoursScored ? HudCard::Ally : HudCard::Enemy, true, Small);
                TextAt({at.x + pad, at.y + std::round(HeadHeight * u) + 2.0f * u}, scoreWidth - pad * 2, Score(s), card.palette.text, true, 40.0f / BaseFont);
                constexpr std::size_t MostPoints = 9;
                if (s.points.size() <= MostPoints) {
                    const float pip = std::round(16.0f * u), pipGap = 4.0f * u, pipY = at.y + bodyHeight - pad - pip;
                    for (std::size_t i = 0; i < s.points.size(); ++i) {
                        const float x = at.x + pad + static_cast<float>(i) * (pip + pipGap);
                        card.draw->AddRectFilled({x, pipY}, {x + pip, pipY + pip}, s.points[i].team == firstTeam ? HudCard::Ally : HudCard::Enemy, 4.0f * u);
                    }
                }

                // This round, as totals since it began.
                TextAt({roundX + pad, headTextY}, roundWidth * 0.3f, SideName(s, true), HudCard::Ally, true, Small);
                CenterText(roundX, roundWidth, headTextY, "This round", card.palette.textMuted, false, Small);
                RightText(notesX - pad, headTextY, SideName(s, false), HudCard::Enemy, true, Small);
                const int firstSide = s.timelineTeams[1] == firstTeam ? 1 : 0;
                const auto since = [&](int Scores::* score, const std::array<int, 2>& start, int side) {
                    int total = 0;
                    for (const auto& [id, p] : s.players)
                        if (p.team == s.timelineTeams[side]) total += p.scores.*score;
                    return static_cast<double>((std::max)(0, total - start[side]));
                };

                float lineY = at.y + std::round(HeadHeight * u) + lineHeight * 0.5f - 2.0f * u;
                const auto line = [&](const char* label, int Scores::* score, const std::array<int, 2>& start, bool counted) {
                    MirrorLine(card, roundX + pad, lineY, roundWidth - pad * 2, label, since(score, start, firstSide), since(score, start, 1 - firstSide), counted);
                    lineY += lineHeight;
                };

                line("Kills", &Scores::kills, s.roundStart.kills, true);
                line("Damage", &Scores::damage, s.roundStart.damage, false);
                line("Healing", &Scores::healing, s.roundStart.healing, false);
                line("Shielding", &Scores::shielding, s.roundStart.shielding, false);

                // What is worth knowing for the next round.
                TextAt({notesX + pad, headTextY}, notesWidth - pad * 2, "Worth knowing", card.palette.textMuted, false, Small);
                const float noteHeight = std::round(38.0f * u), icon = std::round(28.0f * u);
                float noteY = at.y + std::round(HeadHeight * u) + 2.0f * u;
                for (const auto& note : RoundNotes(s, local)) {
                    const float centerY = noteY + noteHeight * 0.5f, textX = notesX + pad + icon + 10.0f * u, textWidth = notesWidth - pad * 2 - icon - 10.0f * u;
                    CardPortrait(card, s, *note.player, {notesX + pad, std::round(centerY - icon * 0.5f)}, icon);
                    NameAt({textX, centerY - font * Body - 1}, textWidth, PlayerNames(s, *note.player), NameColor(*note.player), Body);
                    if (note.other)
                        LineWithPlayer(card, s, textX, centerY + 1 + font * Small * 0.5f, textWidth, note.text, *note.other, note.after);
                    else
                        TextAt({textX, centerY + 1}, textWidth, note.text, card.palette.textMuted, false, Small);
                    noteY += noteHeight;
                }

                // The match so far: its leaders and the cheat check.
                SectionHead(card, "This match");
                const float leadersHeight = std::round(70.0f * u);
                const ImVec2 bottom = Row(card, leadersHeight);
                const float cellWidth = card.width / 4, top = bottom.y + 9.0f * u;
                struct Leader {
                    const char* title;
                    const char* category;
                    ImU32 color;
                };
                const Leader leaders[] = {{"Most damage", "Damage", HudCard::Damage}, {"Most kills", "Kills", HudCard::Kills}, {"Most healing", "Healing", HudCard::Healing}};
                for (std::size_t i = 0; i < std::size(leaders); ++i) {
                    const auto& c = CategoryNamed(leaders[i].category);
                    const auto first = Ranked(s, c, 1, false);
                    const float x = bottom.x + pad + static_cast<float>(i) * cellWidth, width = cellWidth - pad;
                    if (i) card.draw->AddLine({x - pad, bottom.y}, {x - pad, bottom.y + leadersHeight}, card.palette.hairline, 1.0f);
                    TextAt({x, top}, width, leaders[i].title, card.palette.textMuted, false, Small);
                    const float valueY = top + font * Small + 3.0f * u;
                    TextAt({x, valueY}, width, first.empty() ? "--" : CategoryText(c, *first.front(), false), leaders[i].color, true, Body);
                    if (first.empty()) continue;
                    const float lineTop = valueY + font * Body + 3.0f * u, icon = std::round(18.0f * u);
                    CardPortrait(card, s, *first.front(), {x, lineTop}, icon);
                    NameAt({x + icon + 6.0f * u, lineTop + (icon - font * Small) * 0.5f}, width - icon - 6.0f * u, PlayerNames(s, *first.front()), NameColor(*first.front()), Small);
                }
                const float checkX = bottom.x + pad + cellWidth * 3;
                card.draw->AddLine({checkX - pad, bottom.y}, {checkX - pad, bottom.y + leadersHeight}, card.palette.hairline, 1.0f);
                CheatCheckCell(card, s, checkX, cellWidth - pad * 2, top);
                Foot(card, s, CardKind::Round);
            }

            EndCard(card);
        }

    } // namespace

    std::vector<std::pair<const Player*, const Archive::MetPlayer*>> KnownPlayers(const Snapshot& s) {
        std::vector<std::pair<const Player*, const Archive::MetPlayer*>> known;
        for (const auto& [id, p] : s.players)
            if (!p.local)
                if (const auto* person = KnownPlayer(p)) known.push_back({&p, person});
        std::stable_sort(known.begin(), known.end(), [](const auto& a, const auto& b) { return a.second->games > b.second->games; });
        return known;
    }

    namespace {
        void PlayersCard(const Snapshot& s) {
            const auto known = KnownPlayers(s);
            Card card;
            if (BeginCard(card, "###WolperLedgerPlayersCard", 660, TopAnchor(), false, MomentPresence(s, CardKind::Players))) {
                const float u = card.unit, pad = Pad * u, rail = std::round(RailWidth * u);
                Header(card, "Players you know", {{Counted(known.size(), "player", "players") + " in this match", card.palette.textMuted}});
                const float gamesWidth = 64.0f * u, pairWidth = 104.0f * u;
                const float killsX = card.Right() - pad * 0.5f - pairWidth, againstX = killsX - pairWidth, withX = againstX - pairWidth, gamesX = withX - gamesWidth;
                const float nameX = card.origin.x + rail + 10.0f * u;
                const ImVec2 head = SectionHead(card, {});
                const float headY = LineTop(head.y + std::round(HeadHeight * u) * 0.5f, Small);
                TextAt({nameX, headY}, gamesX - nameX, "Player", card.palette.textMuted, false, Small);
                CenterText(gamesX, gamesWidth, headY, "Games", card.palette.textMuted, false, Small);
                // Every pair is the player's own: wins and losses, kills and deaths.
                CenterText(withX, pairWidth, headY, "W : L with them", card.palette.textMuted, false, Small);
                CenterText(againstX, pairWidth, headY, "W : L against", card.palette.textMuted, false, Small);
                CenterText(killsX, pairWidth, headY, "Kills : deaths", card.palette.textMuted, false, Small);

                constexpr std::size_t MostRows = 8;
                const float rowHeight = std::round(RowHeight * u);
                const int firstTeam = Sides(s).first;
                std::size_t drawn = 0;
                for (const bool allies : {true, false}) {
                    const float groupTop = ImGui::GetCursorScreenPos().y;
                    const ImU32 accent = allies ? HudCard::Ally : HudCard::Enemy;
                    for (const auto& [player, person] : known) {
                        if ((player->team == firstTeam) != allies || drawn >= MostRows) continue;
                        ++drawn;
                        const ImVec2 at = Row(card, rowHeight, accent);
                        const float centerY = at.y + rowHeight * 0.5f, textY = LineTop(centerY, Body);
                        const std::string flagged = FlaggedBefore(*person);
                        PlayerLines(card, s, *player, nameX, centerY, gamesX - nameX - 8.0f * u, flagged.empty() ? ChampionName(*player) : flagged, flagged.empty() ? 0 : Palette::Warning);
                        CenterText(gamesX, gamesWidth, textY, std::to_string(person->games), card.palette.text, true, Body);
                        const auto record = [&](float x, int wins, int losses) {
                            if (wins + losses)
                                PairText(card, x + pairWidth * 0.5f, textY, std::to_string(wins), std::to_string(losses), HudCard::Win, HudCard::Loss);
                            else
                                CenterText(x, pairWidth, textY, "--", card.palette.textFaint, false, Body);
                        };

                        record(withX, person->winsWith, person->lossesWith);
                        record(againstX, person->winsAgainst, person->lossesAgainst);
                        if (person->killsOn + person->deathsTo)
                            PairText(card, killsX + pairWidth * 0.5f, textY, std::to_string(person->killsOn), std::to_string(person->deathsTo), HudCard::Kills, HudCard::Deaths);
                        else
                            CenterText(killsX, pairWidth, textY, "--", card.palette.textFaint, false, Body);
                    }
                    const float groupBottom = ImGui::GetCursorScreenPos().y;
                    if (groupBottom > groupTop) HudCard::TeamRail({card.origin.x, groupTop}, {card.origin.x + rail, groupBottom}, accent, allies ? "ALLIES" : "ENEMIES", u);
                    card.rows = 0;
                }
                Foot(card, s, CardKind::Players);
            }

            EndCard(card);
        }

        std::vector<std::string> ReportHighlights(const Snapshot& s) {
            std::vector<std::string> lines;
            const auto* local = LocalPlayer(s);
            if (local) {
                std::string firsts;
                int count = 0;
                for (const auto& c : Categories()) {
                    const auto top = Ranked(s, c, 1, false);
                    if (top.empty() || top.front() != local) continue;
                    if (count < 4) firsts += std::string(count ? ", " : "") + c.title;
                    ++count;
                }
                if (count) lines.push_back("You came first in " + firsts + (count > 4 ? " and " + std::to_string(count - 4) + " more" : ""));
                if (const auto versus = VersusAverage(s, *local); !versus.empty()) lines.push_back(versus);
                const auto record = std::find_if(archive->champions.begin(), archive->champions.end(), [local](const Archive::ChampionRecord& r) { return r.champion == local->champion; });
                if (record != archive->champions.end() && s.seconds > 0 && local->scores.damage * 60.0 / s.seconds >= record->bestDamagePerMinute) lines.push_back("Your best damage per minute on " + local->champion + ": " + Number(local->scores.damage * 60.0 / s.seconds));
                const auto bestLife = std::max_element(local->lives.begin(), local->lives.end(), [](const Life& a, const Life& b) { return a.kills < b.kills; });
                if (bestLife != local->lives.end() && bestLife->kills > 0) lines.push_back("Your best life: " + Counted(static_cast<std::uint64_t>(bestLife->kills), "kill", "kills") + " in " + Duration(bestLife->end - bestLife->start));
            }
            const auto fights = ReadFights(s);
            if (!fights.empty()) {
                int won = 0, lost = 0, diedFirst = 0;
                for (const auto& fight : fights) {
                    won += fight.Winner() == 0;
                    lost += fight.Winner() == 1;
                    if (local && fight.Winner() == 1 && fight.firstVictim == local->id) ++diedFirst;
                }
                std::string text = "Won " + std::to_string(won) + " of " + Counted(fights.size(), "fight", "fights");
                if (local && lost) text += ", died first in " + std::to_string(diedFirst) + " of the " + std::to_string(lost) + " lost";
                lines.push_back(text);
            }

            // The largest change in the damage lead over about half a minute.
            constexpr std::size_t SwingPoints = 6;
            if (s.timeline.size() > SwingPoints && s.timelineTeams[1] >= 0) {
                const int side = s.timelineTeams[1] == Sides(s).first ? 1 : 0;
                const auto lead = [side](const TimelinePoint& point) { return point.damage[side] - point.damage[1 - side]; };
                int biggest = 0;
                double when = 0;
                for (std::size_t i = SwingPoints; i < s.timeline.size(); ++i) {
                    const int change = lead(s.timeline[i]) - lead(s.timeline[i - SwingPoints]);
                    if (std::abs(change) <= std::abs(biggest)) continue;
                    biggest = change;
                    when = s.timeline[i].at;
                }
                if (biggest) lines.push_back("Biggest swing at " + Duration(when) + ": " + SideName(s, biggest > 0) + " +" + Compact(std::abs(biggest)) + " damage");
            }
            return lines;
        }

        void KdaText(const Card& card, float right, float y, const Player& p) {
            const std::string kills = std::to_string(p.scores.kills), deaths = std::to_string(p.scores.deaths), assists = std::to_string(p.scores.assists);
            const float slash = TextWidth(" / ", true, Body);
            float x = right - TextWidth(kills, true, Body) - TextWidth(deaths, true, Body) - TextWidth(assists, true, Body) - slash * 2;
            const auto part = [&](const std::string& text, ImU32 color, bool last) {
                const float width = TextWidth(text, true, Body);
                TextAt({x, y}, width + 2, text, color, true, Body);
                x += width;
                if (last) return;
                TextAt({x, y}, slash + 2, " / ", card.palette.textFaint, true, Body);
                x += slash;
            };

            part(kills, HudCard::Kills, false);
            part(deaths, HudCard::Deaths, false);
            part(assists, HudCard::Assists, true);
        }

        void ReportCard(const Snapshot& s) {
            Card card;
            if (BeginCard(card, "###WolperLedgerReportCard", 600, TopAnchor(), false, MomentPresence(s, CardKind::Report))) {
                const float u = card.unit, pad = Pad * u, font = ImGui::GetFontSize();
                Header(card, "Match report", {{MapName(s), card.palette.textMuted}, {Duration(s.seconds), card.palette.text, true}});
                const auto result = MatchResult(s);
                const ImU32 resultColor = result == Result::Win ? HudCard::Win : result == Result::Loss ? HudCard::Loss : card.palette.textMuted;
                const float heroHeight = std::round(62.0f * u);
                const ImVec2 hero = Row(card, heroHeight, result == Result::Unknown ? 0 : resultColor, 0.12f);
                const float heroY = hero.y + heroHeight * 0.5f;
                const std::string label = result == Result::Win ? "Victory" : result == Result::Loss ? "Defeat" : "Match over";
                const float labelWidth = TextWidth(label, true, 26.0f / BaseFont) + 2;
                TextAt({hero.x + pad, LineTop(heroY, 26.0f / BaseFont)}, labelWidth, label, resultColor, true, 26.0f / BaseFont);
                TextAt({hero.x + pad + labelWidth + 12.0f * u, LineTop(heroY, 26.0f / BaseFont)}, card.width * 0.3f, Score(s), card.palette.text, true, 26.0f / BaseFont);
                if (const auto* local = LocalPlayer(s)) {
                    KdaText(card, card.Right() - pad, heroY - font * Body - 1, *local);
                    RightText(card.Right() - pad, heroY + 2, Compact(local->scores.damage) + " damage", card.palette.textMuted, false, Small);
                }

                const Player* best = nullptr;
                for (const auto& [id, p] : s.players)
                    if (!best || OverallScore(s, p) > OverallScore(s, *best)) best = &p;
                if (best) {
                    SectionHead(card, "Best overall", Number(OverallScore(s, *best)) + " of 100");
                    const float rowHeight = std::round(RowHeight * u);
                    const ImVec2 at = Row(card, rowHeight, SideColor(s, *best));
                    const float centerY = at.y + rowHeight * 0.5f;
                    PlayerLines(card, s, *best, at.x + pad, centerY, card.width * 0.55f, ChampionName(*best));
                    KdaText(card, card.Right() - pad, centerY - font * Body - 1, *best);
                    RightText(card.Right() - pad, centerY + 2, Compact(best->scores.damage) + " damage", card.palette.textMuted, false, Small);
                }

                const auto highlights = ReportHighlights(s);
                if (!highlights.empty()) SectionHead(card, "Highlights");
                const float lineHeight = std::round(SlimRow * u);
                for (const auto& highlight : highlights) {
                    const ImVec2 at = Row(card, lineHeight);
                    TextAt({at.x + pad, LineTop(at.y + lineHeight * 0.5f, Body)}, card.width - pad * 2, highlight, card.palette.text, false, Body);
                }
                Foot(card, s, CardKind::Report);
            }

            EndCard(card);
        }

        bool GatesOpenWithin(const Snapshot& s, float seconds) {
            // The wait for the gates counts down on the player's HUD alone. A mode without that runs a clock of the match's.
            if (s.setupLeft > 0) return s.setupLeft <= seconds;
            if (!s.streams) return false;
            const float clock = static_cast<float>(s.seconds);
            const auto* objective = LastAt(s.streams->Objective().View(), clock);
            if (!objective || (objective->clockEndsAt <= 0 && objective->secondEndsAt <= 0)) return false;
            const float left = Playback::TimerAt(*objective, clock);
            return left > 0 && left <= seconds;
        }

    } // namespace

    bool RoundStartsWithin(const Snapshot& s, float seconds) {
        if (!s.active || s.practice || s.replay || s.winningTeam >= 0 || !s.streams) return false;
        const auto* objective = LastAt(s.streams->Objective().View(), static_cast<float>(s.seconds));
        constexpr std::uint32_t Playing = ObjectiveGatesOpen | ObjectiveAttackerGatesOpen | ObjectiveDefenderGatesOpen | ObjectiveRoundEnding | ObjectiveMatchOver;
        return objective && !(objective->flags & Playing) && GatesOpenWithin(s, seconds);
    }

    namespace {
        // The card that shows by itself at this moment of the match, whether or not it has run out.
        CardKind MomentDue(const Snapshot& s) {
            if (s.replay || s.practice || !LocalPlayer(s)) return CardKind::None;
            if (!s.active) {
                const auto& state = StateOf(CardKind::Report);
                const bool started = state.shown && state.session == s.session && !state.closed;
                const bool justEnded = s.winningTeam >= 0 && s.finishedAt > 0 && (started || std::time(nullptr) - s.finishedAt <= ReportStartWindowSeconds);
                return justEnded && showReport.load(std::memory_order_relaxed) ? CardKind::Report : CardKind::None;
            }
            if (s.winningTeam >= 0) return CardKind::None;
            // Gone in the last seconds before the gates, which the player spends getting ready.
            constexpr float PlayersGoneBeforeGates = 10;
            if (s.beforeFirstRound && showRivals.load(std::memory_order_relaxed) && !KnownPlayers(s).empty() && !GatesOpenWithin(s, PlayersGoneBeforeGates)) return CardKind::Players;
            if (s.betweenRounds && !s.points.empty() && s.timelineTeams[1] >= 0) return showRoundCard.load(std::memory_order_relaxed) ? CardKind::Round : CardKind::None;
            if (s.recap.active && showDeathRecap.load(std::memory_order_relaxed)) return CardKind::Death;
            return CardKind::None;
        }

        CardKind MomentNow(const Snapshot& s) {
            const CardKind kind = MomentDue(s);
            if (kind == CardKind::None) return CardKind::None;
            const auto& state = StateOf(kind);
            const bool closed = state.closed && state.session == s.session && state.instance == MomentInstance(s, kind);
            return closed ? CardKind::None : kind;
        }

    } // namespace

    bool CardsWanted(const Snapshot& s) {
        return MomentNow(s) != CardKind::None;
    }

    void RenderCards(const Snapshot& s, float deathCardFoot) {
        const auto* local = LocalPlayer(s);
        if (!local) return;

        switch (MomentNow(s)) {
            case CardKind::Death:
                // Drawn only where the game's own death screen leaves room for it.
                if (deathCardFoot >= 0) DeathCard(s, *local, s.recap, deathCardFoot);
                break;
            case CardKind::Round:
                RoundCard(s, *local);
                break;
            case CardKind::Players:
                PlayersCard(s);
                break;
            case CardKind::Report:
                ReportCard(s);
                break;
            default:
                break;
        }
    }

} // namespace MatchLedger::Ui::Detail
