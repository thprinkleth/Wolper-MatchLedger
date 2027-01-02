#include "Ui/MatchLedgerUiCommon.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "Model/MatchLedgerCombat.h"
#include "Storage/MatchLedgerReports.h"
#include "src/Game/ChampionNames.h"
#include "src/Game/MapNames.h"
#include "src/Overlay/ChampionPortraits.h"
#include "src/Overlay/UiFeedback.h"
#include "src/State/OverlayState.h"
#include "src/State/StreamerMode.h"

namespace MatchLedger::Ui::Detail {

    std::string Number(double value) {
        char buffer[64];
        std::snprintf(buffer, sizeof(buffer), "%.0f", value);
        std::string result = buffer;
        for (int i = static_cast<int>(result.size()) - 3; i > 0; i -= 3)
            if (result[i - 1] != '-') result.insert(i, ",");
        return result;
    }

    std::string Counted(std::uint64_t count, const char* singular, const char* plural) {
        return Number(static_cast<double>(count)) + " " + (count == 1 ? singular : plural);
    }

    std::string Compact(double value) {
        char buffer[48];
        if (std::abs(value) >= 1000000)
            std::snprintf(buffer, sizeof(buffer), "%.1fm", value / 1000000);
        else if (std::abs(value) >= 10000)
            std::snprintf(buffer, sizeof(buffer), "%.1fk", value / 1000);
        else
            return Number(value);
        return buffer;
    }

    std::string Rate(std::uint64_t numerator, std::uint64_t denominator, bool available) {
        if (!available || !denominator) return "--";
        char buffer[32];
        std::snprintf(buffer, sizeof(buffer), "%.1f%%", 100.0 * static_cast<double>(numerator) / static_cast<double>(denominator));
        return buffer;
    }

    const char* DetectionLabel(Detection detection) {
        switch (detection) {
            case Detection::NoUnusualActivity:
                return "No unusual activity";
            case Detection::Suspicious:
                return "Suspicious";
            case Detection::Cheater:
                return "Cheater";
            default:
                return "Detection unavailable";
        }
    }

    ImU32 DetectionColor(Detection detection) {
        switch (detection) {
            case Detection::Suspicious:
                return Palette::Warning;
            case Detection::Cheater:
                return Palette::Danger;
            default:
                return Palette::TextMuted;
        }
    }

    const char* CheatKindLabel(const CombatStats& combat, bool shortForm) {
        return CheatLabel(combat.findings.empty() ? CheatKind::Ability : combat.findings.front().kind, shortForm);
    }

    void OpenPlayer(int playerId) {
        selected = playerId;
        page = Players;
        UiFeedback::Play(UiFeedback::Sound::Click);
    }

    std::string Duration(double seconds) {
        const auto total = static_cast<unsigned>(std::clamp(seconds, 0.0, 864000.0));
        char buffer[32];
        std::snprintf(buffer, sizeof(buffer), "%u:%02u", total / 60, total % 60);
        return buffer;
    }

    bool LocalDay(std::int64_t unix, std::tm& day) {
        const auto time = static_cast<std::time_t>(unix);
        if (unix <= 0) return false;
#ifdef _WIN32
        return localtime_s(&day, &time) == 0;
#else
        return localtime_r(&time, &day) != nullptr;
#endif
    }

    std::string ShortDay(std::int64_t unix) {
        std::tm day{};
        if (!LocalDay(unix, day)) return {};
        std::tm today{};
        const bool thisYear = LocalDay(static_cast<std::int64_t>(std::time(nullptr)), today) && today.tm_year == day.tm_year;
        char buffer[32];
        return std::strftime(buffer, sizeof(buffer), thisYear ? "%d %b" : "%d %b %Y", &day) ? buffer : std::string{};
    }

    std::string Date(std::int64_t unix) {
        std::tm local{};
        char buffer[48];
        if (!LocalDay(unix, local) || !std::strftime(buffer, sizeof(buffer), "%d %b %Y, %H:%M", &local)) return "Date unknown";
        return buffer;
    }

    std::vector<UiWidgets::Fact> MatchDetail(const Snapshot& s) {
        std::string kind = archived ? (archivedPath.empty() ? "Live stream" : "Saved match") : s.active ? "Live" : "Last match";
        if (!archived && !s.streams) kind += ", stats only";
        return {{kind, Palette::Text}, {!s.active && s.finishedAt > 0 ? Date(s.finishedAt) : std::string{}, Palette::TextMuted}, {Duration(s.seconds), Palette::TextFaint}};
    }

    namespace {
        std::pair<std::string, const char*> DistanceParts(double units) {
            const double metres = units * MetresPerUnit;
            char buffer[32];
            if (metres >= 1000) {
                std::snprintf(buffer, sizeof(buffer), "%.2f", metres / 1000);
                return {buffer, "km"};
            }

            std::snprintf(buffer, sizeof(buffer), "%.0f", metres);
            return {buffer, "m"};
        }

        std::string Distance(const Player& p) {
            const auto [total, totalUnit] = DistanceParts(p.distance);
            const auto [flat, flatUnit] = DistanceParts(p.horizontalDistance);
            if (std::string_view(totalUnit) == flatUnit) return total + " (" + flat + ") " + totalUnit;
            return total + " " + totalUnit + " (" + flat + " " + flatUnit + ")";
        }

    } // namespace

    std::string Distance(double units) {
        const auto [value, unit] = DistanceParts(units);
        return value + " " + unit;
    }

    std::string Units(double units) {
        char buffer[48];
        std::snprintf(buffer, sizeof(buffer), "%.0f u (%.2f m)", units, units * MetresPerUnit);
        return buffer;
    }

    std::string Speed(double units) {
        char buffer[48];
        std::snprintf(buffer, sizeof(buffer), "%.0f u/s (%.1f m/s)", units, units * MetresPerUnit);
        return buffer;
    }

    std::string Kda(const Player& p) {
        return std::to_string(p.scores.kills) + " / " + std::to_string(p.scores.deaths) + " / " + std::to_string(p.scores.assists);
    }

    namespace {
        std::string KnownName(const Player& p) {
            return p.name.empty() ? "Player " + std::to_string(p.id) : p.name;
        }
    } // namespace

    std::string PlayerName(const Snapshot& s, const Player& p) {
        const std::string name = KnownName(p);
        if (p.local || !StreamerMode::Hides(name)) return StreamerMode::PlayerName(name, p.local);

        std::vector<StreamerMode::LineupPlayer> match;
        const auto rows = TeamRows(s);
        for (const bool ally : {true, false}) {
            for (const Player* other : rows[ally ? 0 : 1])
                if (!other->local) match.push_back({KnownName(*other), ally});
        }
        return StreamerMode::PlayerName(name, false, p.team == Sides(s).first, match);
    }

    StreamerMode::Names PlayerNames(const Snapshot& s, const Player& p) {
        std::string viewers = PlayerName(s, p);
        return {StreamerMode::OnlyFromViewers() ? KnownName(p) : viewers, viewers};
    }

    std::string DisplayMapName(std::string internal) {
        return MapNames::Display(std::move(internal));
    }

    std::string MapName(const Snapshot& s) {
        return DisplayMapName(s.map);
    }

    const Player* LocalPlayer(const Snapshot& s) {
        return s.LocalPlayer();
    }

    int LocalTeam(const Snapshot& s) {
        const auto* local = LocalPlayer(s);
        return local ? local->team : -1;
    }

    namespace {
        bool SupportChampion(std::string_view champion) {
            static constexpr std::string_view supports[] = {"Corvus", "Furia", "Grohk", "Grover", "Io", "Jenos", "Lillith", "Mal'Damba", "Moji", "Pip", "Rei", "Seris", "Ying"};
            return std::find(std::begin(supports), std::end(supports), champion) != std::end(supports);
        }

    } // namespace

    std::pair<std::uint64_t, std::uint64_t> HitCounts(const Player& p) {
        if (p.primaryHits > p.primaryShots) return {0, 0};
        return {p.primaryHits, p.primaryShots};
    }

    bool ShowsHeadshotRate(const Player& p) {
        // Flames and beams, like Fernando's, never land one, so none reads as "-" rather than 0%.
        return !p.ProjectileWeapon() && p.aim.hits >= 10 && p.aim.headshots > 0;
    }

    bool Flagged(const Player& p) {
        return p.combat.detection == Detection::Suspicious || p.combat.detection == Detection::Cheater;
    }

    bool Healer(const Player& p) {
        if (!p.champion.empty()) return SupportChampion(p.champion);
        const double others = p.healingDone - p.selfHealing;
        return others > 0 && others > p.selfHealing;
    }

    bool Opponents(const Player& a, const Player& b) {
        return a.team >= 0 && b.team >= 0 && a.team != b.team;
    }

    namespace {
        bool Allies(const Player& a, const Player& b) {
            return a.id != b.id && a.team >= 0 && a.team == b.team;
        }

    } // namespace

    Pair Relationship(const Snapshot& s, int from, int to) {
        const auto it = s.pairs.find({from, to});
        return it == s.pairs.end() ? Pair{} : it->second;
    }

    bool HealsAllies(const Snapshot& s, const Player& p) {
        if (Healer(p)) return true;
        for (const auto& [id, other] : s.players)
            if (Allies(p, other) && Relationship(s, p.id, id).healing > 0) return true;
        return false;
    }

    float TextWidth(const std::string& text, bool strong, float scale) {
        ImFont* font = strong ? StrongFont() : ImGui::GetFont();
        return font->CalcTextSizeA(ImGui::GetFontSize() * scale, FLT_MAX, 0, text.c_str()).x;
    }

    namespace {
        // A report by hand waits here while the reporter says what they saw.
        struct ReportDraft {
            std::shared_ptr<const Snapshot> match;
            int player = 0;
            std::string name;
            std::array<bool, std::size(Reports::SeenReasons)> seen{};
            std::array<char, Reports::MaximumNoteBytes + 1> note{};
            bool writingNote = false;
            bool focusNote = false;
            bool loadoutChecked = false;
            bool sure = false;
        };

        std::optional<ReportDraft> reportDraft;

        // A pop-up of the menu's page, so that it fades and closes with the menu.
        const ImGuiID ReportSheetId = ImHashStr("##matchLedgerReport");

        // In the order of Reports::SeenReasons.
        constexpr const char* SeenLabels[] = {"Aimbot", "Wallhack", "Speedhack", "Respawn Hack", "Shieldhack", "Healhack", "Cooldownhack", "Something else"};
        constexpr std::size_t OtherReason = std::size(SeenLabels) - 1;
        static_assert(std::size(SeenLabels) == std::size(Reports::SeenReasons));

        const char* ReportTooltip(Reports::State state, bool flagged, bool watched) {
            if (state == Reports::State::Limited) return "25 reports can be sent in 24 hours.";
            if (state == Reports::State::Failed) return "The report did not arrive.";
            if (state == Reports::State::Sending || state == Reports::State::Sent) return "Sends this match's stats and recording to the report server.";
            if (flagged) return "Sends this match's stats and recording to the report server. Sent during a match, it is completed when the match ends.";
            if (!watched) return "Watch this match's replay for a minute first, so you have seen it for yourself.";
            return "Say what you saw in the replay, then send this match's stats and recording to the report server.";
        }

        // A switch with its label at `at`; returns the y below it.
        float SwitchLine(ImVec2 at, const char* id, const char* label, bool* value, float width) {
            const float frame = ImGui::GetFrameHeight();
            ImGui::SetCursorScreenPos(at);
            UiWidgets::ToggleSwitch(id, value);
            const float textX = ImGui::GetItemRectMax().x + ImGui::GetFontSize() * 0.6f;
            TextAt({textX, at.y + (frame - ImGui::GetFontSize()) * 0.5f}, at.x + width - textX, label, Palette::Text);
            return at.y + frame + ImGui::GetStyle().ItemSpacing.y;
        }

        // "Something else" turns into the field for what they saw when picked, and back when left empty.
        void OtherReasonTile(ReportDraft& draft, ImVec2 at, ImVec2 size) {
            ImGui::SetCursorScreenPos(at);
            if (!draft.writingNote && draft.note[0] == '\0') {
                if (UiWidgets::ChoiceTile("##other", SeenLabels[OtherReason], false, size)) draft.writingNote = draft.focusNote = true;
                return;
            }

            const float font = ImGui::GetFontSize();
            if (std::exchange(draft.focusNote, false)) ImGui::SetKeyboardFocusHere();
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {std::round(font * 0.6f), (std::max)(0.0f, (size.y - font) * 0.5f)});
            UiWidgets::TextField("##note", "What did you see?", draft.note.data(), draft.note.size(), 0, size.x);
            ImGui::PopStyleVar();
            if (ImGui::IsItemDeactivated()) draft.writingNote = false;
            if (!ImGui::IsItemActive() && draft.note[0] != '\0') {
                const ImVec2 minimum = ImGui::GetItemRectMin();
                const ImVec2 maximum = ImGui::GetItemRectMax();
                ImGui::GetWindowDrawList()->AddRect({minimum.x + 1.0f, minimum.y + 1.0f}, {maximum.x - 1.0f, maximum.y - 1.0f}, UiColor::ScaleAlpha(Palette::Accent, ImGui::GetStyle().Alpha), Metrics::ControlRounding, 0, 2.0f);
            }
        }
    } // namespace

    bool ReportOffered(const Player& p) {
        const auto& match = archived ? archived : liveMatch;
        // Only other players with an account: a bot has none, and nobody reports themselves.
        return p.id > 0 && !p.local && match && Reports::Reportable(*match);
    }

    float ReportButtonWidth() {
        return TextWidth("Limit reached", true) + ImGui::GetFontSize() * 1.8f;
    }

    float ReportButton(const Player& p, float right, float y, float height, float width) {
        if (!ReportOffered(p)) return 0;
        const auto& match = archived ? archived : liveMatch;
        const bool flagged = Flagged(p);
        const bool watched = flagged || Reports::ReplayWatched(match->matchId);
        const auto state = Reports::StateOf(*match, p.id);
        const bool idle = state == Reports::State::None || state == Reports::State::Failed;
        const char* const label = state == Reports::State::Sending ? "Sending" : state == Reports::State::Sent ? "Reported" : state == Reports::State::Limited ? "Limit reached" : state == Reports::State::Failed ? "Try again" : "Report";
        if (width <= 0) width = TextWidth(label, true) + ImGui::GetFontSize() * 1.8f;
        ImGui::SetCursorScreenPos({right - width, y});
        ImGui::PushID(p.id);
        ImGui::BeginDisabled(!idle || !watched);
        if (UiWidgets::Button(label, {width, height})) {
            if (flagged)
                Reports::ReportPlayer(match, p.id);
            else {
                reportDraft = ReportDraft{match, p.id, PlayerName(*match, p)};
                ImGui::OpenPopupEx(ReportSheetId);
            }
        }
        ImGui::EndDisabled();
        ImGui::PopID();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) UiWidgets::Tooltip(ReportTooltip(state, flagged, watched));
        return width;
    }

    // A report by hand asks the reporter what they saw and whether they are sure, in a sheet over the page.
    void ReportSheet() {
        // A sheet left open as the menu closed fades out with it, and is gone when the menu opens again.
        static bool closedWithMenu = false;
        const bool menuOpen = overlayState.menuOpen.load(std::memory_order_acquire);
        if (menuOpen && std::exchange(closedWithMenu, false)) reportDraft.reset();
        if (!menuOpen && reportDraft) closedWithMenu = true;
        if (!ImGui::IsPopupOpen(ReportSheetId, ImGuiPopupFlags_AnyPopupLevel)) {
            reportDraft.reset();
            return;
        }

        const ImVec2 display = ImGui::GetIO().DisplaySize;
        const float font = ImGui::GetFontSize(), frame = ImGui::GetFrameHeight();
        const float pad = std::round(font * 1.5f);
        const float width = std::round((std::min)(font * 28.0f, display.x - 32.0f));
        const float inner = width - pad * 2.0f;
        const float appear = OverlayMenuTheme::AppearAnimation(ReportSheetId, 16.0f);
        // Centred on the height it had last frame; the sheet fades in over the first.
        static float lastHeight = 0;

        ImGui::SetNextWindowPos({0, 0});
        ImGui::SetNextWindowSize(display);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * appear);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
        ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 0);
        constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoNav;
        const bool shown = ImGui::BeginPopupEx(ReportSheetId, flags);
        ImGui::PopStyleVar(2);
        if (!shown) {
            ImGui::PopStyleVar();
            return;
        }
        // Esc in the note only leaves the note.
        if (!reportDraft || (!ImGui::GetIO().WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Escape, false))) {
            reportDraft.reset();
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
            ImGui::PopStyleVar();
            return;
        }

        auto& draft = *reportDraft;
        bool send = false;
        bool cancel = false;
        auto* draw = ImGui::GetWindowDrawList();
        const float alpha = ImGui::GetStyle().Alpha;
        draw->AddRectFilled({0, 0}, display, UiColor::ScaleAlpha(IM_COL32(0, 0, 0, 150), alpha));

        const float lift = OverlayMenuTheme::ReduceMotion() ? 0.0f : (1.0f - appear) * 12.0f;
        const ImVec2 minimum{std::floor((display.x - width) * 0.5f), std::floor((std::max)(16.0f, (display.y - lastHeight) * 0.5f) + lift)};
        const float left = minimum.x + pad;
        draw->ChannelsSplit(2);
        draw->ChannelsSetCurrent(1);

        float y = minimum.y + pad;
        const float titleScale = 1.3f;
        TextAt({left, y}, inner, "Report " + draft.name, Palette::Text, true, titleScale);
        y += font * titleScale + font * 1.1f;

        const float tileHeight = std::round(frame * 1.15f);
        const float tileGap = std::round(font * 0.5f);
        const float tileWidth = std::floor((inner - tileGap) * 0.5f);
        for (std::size_t i = 0; i < std::size(SeenLabels); ++i) {
            const bool right = i % 2 == 1;
            const ImVec2 at{right ? left + tileWidth + tileGap : left, y};
            const ImVec2 size{right ? inner - tileWidth - tileGap : tileWidth, tileHeight};
            ImGui::PushID(static_cast<int>(i));
            if (i == OtherReason) {
                OtherReasonTile(draft, at, size);
                draft.seen[i] = draft.note[0] != '\0';
            } else {
                ImGui::SetCursorScreenPos(at);
                if (UiWidgets::ChoiceTile("##seen", SeenLabels[i], draft.seen[i], size)) draft.seen[i] = !draft.seen[i];
            }
            ImGui::PopID();
            if (right || i + 1 == std::size(SeenLabels)) y += tileHeight + tileGap;
        }
        y += font * 0.5f;
        y = SwitchLine({left, y}, "##loadout", "Their cards and talent don't explain it", &draft.loadoutChecked, inner);
        y = SwitchLine({left, y}, "##sure", "I'm sure this is cheating", &draft.sure, inner);
        y += font * 1.0f;

        const bool anySeen = std::ranges::any_of(draft.seen, [](bool seen) { return seen; });
        const float spacing = std::round(font * 0.6f);
        const float buttonWidth = std::floor((inner - spacing) * 0.5f);
        ImGui::SetCursorScreenPos({left, y});
        cancel = UiWidgets::Button("Cancel", {buttonWidth, frame});
        ImGui::SameLine(0, spacing);
        ImGui::BeginDisabled(!anySeen || !draft.loadoutChecked || !draft.sure);
        send = UiWidgets::Button("Send report", {inner - buttonWidth - spacing, frame}, UiWidgets::ButtonKind::Primary);
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) && !anySeen) UiWidgets::Tooltip("Pick what you saw.");
        y += frame + font * 0.7f;

        const float noteScale = 0.86f;
        CenterText(left, inner, y, "Misusing reports can get you blocked from reporting.", Palette::Danger, false, noteScale);
        y += font * noteScale + font * 0.9f;

        lastHeight = y - minimum.y;
        const ImVec2 maximum{minimum.x + width, y};
        draw->ChannelsSetCurrent(0);
        UiWidgets::DrawShadow(draw, minimum, maximum, Metrics::WindowRounding, 0.55f * alpha);
        draw->AddRectFilled(minimum, maximum, UiColor::ScaleAlpha(Palette::Popup, alpha), Metrics::WindowRounding);
        draw->AddRect({minimum.x + 0.5f, minimum.y + 0.5f}, {maximum.x - 0.5f, maximum.y - 0.5f}, UiColor::ScaleAlpha(Palette::Rim, alpha), Metrics::WindowRounding, 0, 1.0f);
        draw->ChannelsMerge();

        if (send) {
            std::vector<int> seen;
            for (std::size_t i = 0; i < draft.seen.size(); ++i)
                if (draft.seen[i]) seen.push_back(static_cast<int>(i));
            Reports::ReportPlayer(draft.match, draft.player, seen, draft.seen[OtherReason] ? std::string_view(draft.note.data()) : std::string_view());
        }
        if (send || cancel) {
            reportDraft.reset();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
        ImGui::PopStyleVar();
    }

    void TextAt(ImVec2 position, float width, const std::string& text, ImU32 color, bool strong, float scale) {
        if (width <= 1.0f) return;
        const float fontSize = ImGui::GetFontSize() * scale;
        ImFont* font = strong ? StrongFont() : ImGui::GetFont();
        const bool clipped = font->CalcTextSizeA(fontSize, FLT_MAX, 0, text.c_str()).x > width;
        std::string visible = text;
        if (clipped) {
            const float dots = font->CalcTextSizeA(fontSize, FLT_MAX, 0, "...").x;
            const char* remaining = text.c_str();
            if (width > dots) font->CalcTextSizeA(fontSize, width - dots, 0, text.c_str(), nullptr, &remaining);
            visible.assign(text.c_str(), remaining);
            visible += "...";
        }

        auto* draw = ImGui::GetWindowDrawList();
        draw->PushClipRect(position, {position.x + width, position.y + fontSize * 1.35f}, true);
        draw->AddText(font, fontSize, position, UiColor::ScaleAlpha(color, ImGui::GetStyle().Alpha), visible.c_str());
        draw->PopClipRect();
    }

    void RightText(float right, float y, const std::string& text, ImU32 color, bool strong, float scale) {
        const float width = TextWidth(text, strong, scale) + 2;
        TextAt({right - width, y}, width + 1, text, color, strong, scale);
    }

    void CenterText(float left, float width, float y, const std::string& text, ImU32 color, bool strong, float scale) {
        const float shown = (std::min)(width, TextWidth(text, strong, scale) + 2);
        TextAt({left + (width - shown) * 0.5f, y}, shown + 1, text, color, strong, scale);
    }

    void Hairline(ImVec2 at, float width) {
        ImGui::GetWindowDrawList()->AddLine(at, {at.x + width, at.y}, UiColor::ScaleAlpha(Palette::Divider, ImGui::GetStyle().Alpha));
    }

    void HoverTooltip(ImVec2 at, ImVec2 size, const std::string& text) {
        if (ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(at, {at.x + size.x, at.y + size.y})) UiWidgets::Tooltip(text.c_str());
    }

    // A frame of film: the picture between two rows of holes.
    void FilmIcon(ImDrawList* draw, ImVec2 center, float radius, ImU32 ink, ImU32 cut) {
        const float halfWidth = std::round(radius * 1.5f);
        const float halfHeight = std::round(radius * 1.15f);
        const float edge = (std::max)(2.0f, std::round(radius * 0.55f));
        const float hole = (std::max)(1.0f, std::round(radius * 0.3f));
        draw->AddRectFilled({center.x - halfWidth, center.y - halfHeight}, {center.x + halfWidth, center.y + halfHeight}, ink, radius * 0.25f);
        draw->AddRectFilled({center.x - halfWidth + edge, center.y - halfHeight + hole}, {center.x + halfWidth - edge, center.y + halfHeight - hole}, cut);
        for (const float side : {-1.0f, 1.0f}) {
            const float x = std::round(center.x + side * (halfWidth - edge * 0.5f) - hole * 0.5f);
            for (const float row : {-1.0f, 0.0f, 1.0f}) {
                const float y = std::round(center.y + row * (halfHeight - hole * 1.5f) - hole * 0.5f);
                draw->AddRectFilled({x, y}, {x + hole, y + hole}, cut);
            }
        }
    }

    float PillHeight(float scale) {
        return std::round(ImGui::GetTextLineHeight() * scale + ImGui::GetFontSize() * 0.42f);
    }

    float PillWidth(const std::string& label, bool strong, float scale, bool withDot) {
        const float font = ImGui::GetFontSize();
        return (withDot ? font * 0.68f : 0.0f) + TextWidth(label, strong, scale) + font * 1.1f;
    }

    float DrawPill(ImVec2 at, const std::string& label, ImU32 textColor, ImU32 tintColor, float tintStrength, bool strong, float scale, std::optional<ImU32> dot, float dotAlpha) {
        const float font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight() * scale;
        const float h = PillHeight(scale);
        const float w = PillWidth(label, strong, scale, dot.has_value());
        auto* draw = ImGui::GetWindowDrawList();
        const float alpha = ImGui::GetStyle().Alpha;
        const ImU32 bg = UiColor::Lerp(Palette::BoxBg, tintColor, tintStrength);
        draw->AddRectFilled(at, {at.x + w, at.y + h}, UiColor::ScaleAlpha(bg, alpha), (std::min)(Metrics::ControlRounding, h * 0.5f));
        float tx = at.x + font * 0.55f;
        if (dot) {
            draw->AddCircleFilled({tx + 3, at.y + h * 0.5f}, 3.2f, UiColor::ScaleAlpha(*dot, alpha * dotAlpha));
            tx += font * 0.68f;
        }

        TextAt({tx, at.y + (h - line) * 0.5f}, w - font * 0.55f, label, textColor, strong, scale);
        return w;
    }

    float PortraitRounding(float size) {
        return (std::min)(Metrics::ControlRounding, size * 0.25f);
    }

    void Portrait(const std::string& champion, ImVec2 position, float size, ImDrawFlags corners) {
        auto* draw = ImGui::GetWindowDrawList();
        const ImVec2 end(position.x + size, position.y + size);
        const float rounding = PortraitRounding(size);
        if (const ImTextureID texture = ChampionPortraits::Get(champion)) {
            draw->AddImageRounded(texture, position, end, {0, 0}, {1, 1}, ImGui::GetColorU32(ImVec4(1, 1, 1, 1)), rounding, corners);
        } else {
            draw->AddRectFilled(position, end, UiColor::ScaleAlpha(Palette::Raised, ImGui::GetStyle().Alpha), rounding, corners);
            const auto extent = ImGui::CalcTextSize("?");
            TextAt({position.x + (size - extent.x) * 0.5f, position.y + (size - extent.y) * 0.5f}, size, "?", Palette::TextMuted);
        }
    }

    ImU32 TeamColor(const Snapshot& s, const Player& p) {
        if (p.team < 0) return Palette::Raised;
        int reference = LocalTeam(s);
        if (reference < 0)
            for (const auto& [id, other] : s.players)
                if (other.team >= 0 && (reference < 0 || other.team < reference)) reference = other.team;
        return p.team == reference ? AllyColor : EnemyColor;
    }

    ImU32 ViewTeamColor(const Snapshot& s, const Player& p, int viewersTeam) {
        if (viewersTeam >= 0 && p.team >= 0) return p.team == viewersTeam ? GameAllyColor : GameEnemyColor;
        const ImU32 color = TeamColor(s, p);
        return color == AllyColor ? GameAllyColor : color == EnemyColor ? GameEnemyColor : color;
    }

    void PortraitFrame(ImVec2 at, float size, ImU32 color, ImDrawFlags corners) {
        const float thickness = std::clamp(size * 0.05f, 1.5f, 2.5f);
        // Keeps the whole line inside the portrait; AddRect already sets it in by half a pixel.
        const float inset = (thickness - 1) * 0.5f;
        ImGui::GetWindowDrawList()->AddRect({at.x + inset, at.y + inset}, {at.x + size - inset, at.y + size - inset}, UiColor::ScaleAlpha(color, ImGui::GetStyle().Alpha), PortraitRounding(size) - thickness * 0.5f, corners, thickness);
    }

    void TeamPortrait(const Snapshot& s, const Player& p, ImVec2 at, float size, bool inView, ImDrawFlags corners) {
        Portrait(p.champion, at, size, corners);
        PortraitFrame(at, size, inView ? ViewTeamColor(s, p) : TeamColor(s, p), corners);
    }

    std::string ChampionName(const Player& p) {
        return p.champion.empty() ? "Champion unknown" : p.champion;
    }

    ImU32 NameColor(const Player& p) {
        return p.local ? Palette::AccentBright : Palette::Text;
    }

    float LineIcon() {
        return std::round(ImGui::GetFontSize() * 1.4f);
    }

    float BlockIcon() {
        return std::round(ImGui::GetFontSize() * 2);
    }

    float BlockRowHeight() {
        return std::round(ImGui::GetFontSize() * 2.15f);
    }

    void PlayerCell(const Snapshot& s, const Player& p, ImVec2 at, float width, float rowHeight) {
        const float line = ImGui::GetTextLineHeight(), center = at.y + rowHeight * 0.5f;
        const bool block = rowHeight >= BlockRowHeight();
        const float icon = block ? BlockIcon() : (std::min)(LineIcon(), rowHeight - 2);
        TeamPortrait(s, p, {at.x, center - icon * 0.5f}, icon);
        const float textX = at.x + icon + IconGap, textWidth = width - icon - IconGap;
        const float nameY = block ? center - line - 1 : center - line * 0.5f;
        const std::string name = PlayerName(s, p);
        const float dotRoom = Flagged(p) ? 12.0f : 0.0f;
        const float nameWidth = (std::min)(textWidth - dotRoom, TextWidth(name, true) + 2);
        TextAt({textX, nameY}, nameWidth, name, NameColor(p), true);
        if (Flagged(p)) ImGui::GetWindowDrawList()->AddCircleFilled({textX + nameWidth + 6, nameY + line * 0.5f}, 3.5f, UiColor::ScaleAlpha(DetectionColor(p.combat.detection), ImGui::GetStyle().Alpha));
        if (block) TextAt({textX, center + 1}, textWidth, ChampionName(p), Palette::TextMuted, false, 0.85f);
    }

    float Px(float pixels) {
        return std::round(pixels * ImGui::GetFontSize() / 13.5f);
    }

    void WhoCell(const Snapshot& s, const Player& p, ImVec2 at, float width, float height, float scale) {
        const float line = ImGui::GetTextLineHeight();
        const float top = at.y + (height - line * scale) * 0.5f;
        // Streamer mode already names the local player "You".
        if (!p.local || StreamerMode::Hides(p.name, true)) {
            TextAt({at.x, top}, width, PlayerName(s, p), NameColor(p), true, scale);
            return;
        }
        const std::string name = PlayerName(s, p);
        const float youWidth = TextWidth("you", false, 0.92f) + 2;
        const float nameWidth = (std::min)(TextWidth(name, true, scale) + 2, (std::max)(0.0f, width - youWidth - Px(6)));
        TextAt({at.x, top}, nameWidth, name, Palette::Text, true, scale);
        TextAt({at.x + nameWidth + Px(6), top + line * (scale - 0.92f) * 0.8f}, youWidth, "you", Palette::TextFaint, false, 0.92f);
    }

    void KdaText(const Player& p, float right, float y) {
        const std::string rest = " / " + std::to_string(p.scores.deaths) + " / " + std::to_string(p.scores.assists);
        RightText(right, y, rest, Palette::TextMuted);
        RightText(right - TextWidth(rest), y, std::to_string(p.scores.kills), Palette::Text, true);
    }

    void PanelBox(ImVec2 at, ImVec2 size, bool rim) {
        ImGui::GetWindowDrawList()->AddRectFilled(at, {at.x + size.x, at.y + size.y}, UiColor::ScaleAlpha(Palette::BoxBg, ImGui::GetStyle().Alpha), Metrics::CardRounding);
        if (rim) PanelRim(at, size);
    }

    void PanelRim(ImVec2 at, ImVec2 size) {
        ImGui::GetWindowDrawList()->AddRect({at.x + 0.5f, at.y + 0.5f}, {at.x + size.x - 0.5f, at.y + size.y - 0.5f}, UiColor::ScaleAlpha(Palette::Rim, ImGui::GetStyle().Alpha), Metrics::CardRounding, 0, 1.0f);
    }

    void PanelLabel(ImVec2 at, const std::string& text, ImU32 color) {
        TextAt(at, TextWidth(text, true, 0.89f) + 2, text, color, true, 0.89f);
    }

    float PanelPadding() {
        return Px(16);
    }

    void ChampionCell(const std::string& champion, const std::string& name, ImVec2 at, float width, float rowHeight, ImU32 color) {
        const float icon = (std::min)(LineIcon(), rowHeight - 2);
        Portrait(champion, {at.x, at.y + (rowHeight - icon) * 0.5f}, icon);
        TextAt({at.x + icon + IconGap, at.y + (rowHeight - ImGui::GetTextLineHeight()) * 0.5f}, width - icon - IconGap, name, color, true);
    }

    void PlayerTooltip(const Snapshot& s, const Player& p, bool inView) {
        UiWidgets::BeginTooltip();
        const std::string name = PlayerName(s, p);
        const float icon = LineIcon(), nameWidth = TextWidth(name, true) + 2;
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::Dummy({icon + IconGap + nameWidth, icon});
        TeamPortrait(s, p, at, icon, inView);
        TextAt({at.x + icon + IconGap, at.y + (icon - ImGui::GetTextLineHeight()) * 0.5f}, nameWidth, name, NameColor(p), true);
        UiWidgets::EndTooltip();
    }

    void TextWithPlayer(const Snapshot& s, ImVec2 at, float width, const std::string& before, const Player& p, const std::string& after, ImU32 color, float scale) {
        const float end = at.x + width, icon = LineIcon() * 0.85f, line = ImGui::GetTextLineHeight() * scale, center = at.y + line * 0.5f;
        float x = at.x;
        if (!before.empty()) {
            TextAt({x, at.y}, end - x, before, color, false, scale);
            x += TextWidth(before, false, scale) + 4;
        }
        if (x + icon < end) TeamPortrait(s, p, {x, center - icon * 0.5f}, icon);
        x += icon + 5;
        const std::string name = PlayerName(s, p);
        TextAt({x, at.y}, end - x, name, NameColor(p), true, scale);
        x += TextWidth(name, true, scale) + 4;
        if (!after.empty()) TextAt({x, at.y}, end - x, after, color, false, scale);
    }

    const char* SideName(const Snapshot& s, bool first) {
        if (LocalTeam(s) >= 0) return first ? "Your team" : "Enemy team";
        return first ? "First team" : "Second team";
    }

    void Bar(ImVec2 at, float width, double value, double maximum, ImU32 color, float height, bool fromRight) {
        auto* draw = ImGui::GetWindowDrawList();
        const float alpha = ImGui::GetStyle().Alpha;
        const float rounding = (std::min)(3.0f, height * 0.5f);
        const float end = at.x + width;
        draw->AddRectFilled(at, {end, at.y + height}, UiColor::ScaleAlpha(Palette::Fill, alpha), rounding);
        const float fill = maximum > 0 ? static_cast<float>(std::clamp(value / maximum, 0.0, 1.0)) * width : 0;
        if (fill <= 0) return;
        const float shown = (std::min)(width, (std::max)(fill, height));
        draw->AddRectFilled({fromRight ? end - shown : at.x, at.y}, {fromRight ? end : at.x + shown, at.y + height}, UiColor::ScaleAlpha(color, alpha), rounding);
    }

    void CardTitle(const std::string& title, const char* note) {
        const auto at = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        float noteWidth = 0;
        if (note && *note) {
            noteWidth = (std::min)(width * 0.5f, TextWidth(note, false, 0.88f) + 2);
            TextAt({at.x + width - noteWidth, at.y + ImGui::GetFontSize() * 0.08f}, noteWidth, note, Palette::TextFaint, false, 0.88f);
        }

        TextAt(at, width - noteWidth - 10, title, Palette::Text, true);
        ImGui::Dummy({width, ImGui::GetTextLineHeightWithSpacing()});
    }

    namespace {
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

        std::unordered_map<ImGuiID, Morph> morphs;

    } // namespace

    float OpenProgress(ImGuiID id, bool open) {
        const float target = open ? 1.0f : 0.0f;
        const double now = ImGui::GetTime();
        // Started a frame back, so the frame of the click already moves.
        const double start = now - OverlayMenuTheme::FrameDelta();
        auto found = morphs.find(id);
        if (found == morphs.end()) {
            if (!open) return 0.0f;
            found = morphs.emplace(id, Morph{0.0f, 1.0f, start}).first;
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

    void Stats(const std::vector<Stat>& values, int preferredColumns, float width) {
        const auto origin = ImGui::GetCursorScreenPos();
        if (width <= 0) width = ImGui::GetContentRegionAvail().x;
        const float gap = ImGui::GetStyle().ItemSpacing.x;
        const int fit = (std::max)(1, (std::min)(preferredColumns, static_cast<int>((width + gap) / (ImGui::GetFontSize() * 6.5f))));
        // A single row keeps the page's columns. Wrapped values spread evenly
        // over their rows instead of leaving one alone.
        const int count = (std::max)(1, static_cast<int>(values.size()));
        const int rows = (count + fit - 1) / fit;
        const int columns = rows == 1 ? fit : (count + rows - 1) / rows;
        const float cell = (width + gap) / static_cast<float>(columns);
        const float line = ImGui::GetTextLineHeight();
        float rowY = origin.y;
        for (std::size_t first = 0; first < values.size(); first += columns) {
            const std::size_t end = (std::min)(values.size(), first + columns);
            const bool details = std::any_of(values.begin() + first, values.begin() + end, [](const Stat& v) { return !v.detail.empty(); });
            const float rowHeight = line * (details ? 3.9f : 2.8f);
            for (std::size_t i = first; i < end; ++i) {
                const auto& v = values[i];
                const ImVec2 at(origin.x + static_cast<float>(i - first) * cell, rowY);
                TextAt(at, cell - gap, v.label, Palette::TextMuted, false, 0.88f);
                TextAt({at.x, at.y + line * 1.05f}, cell - gap, v.value, v.color, true, 1.12f);
                if (!v.detail.empty()) TextAt({at.x, at.y + line * 2.4f}, cell - gap, v.detail, Palette::TextMuted, false, 0.88f);
                if (v.help) HoverTooltip(at, {cell - gap, rowHeight}, v.help);
            }
            rowY += rowHeight;
        }

        ImGui::Dummy({width, rowY - origin.y - line * 0.5f});
    }

    float TitleWithControl(const std::string& title, float controlWidth) {
        const float inner = ImGui::GetContentRegionAvail().x;
        const auto at = ImGui::GetCursorScreenPos();
        controlWidth = (std::min)(inner, controlWidth);
        const bool inlineControl = inner - controlWidth >= ImGui::GetFontSize() * 8;
        const float titleY = at.y + (ImGui::GetFrameHeight() - ImGui::GetTextLineHeight()) * 0.5f;
        TextAt({at.x, inlineControl ? titleY : at.y}, inlineControl ? inner - controlWidth - 10 : inner, title, Palette::Text, true);
        if (!inlineControl) {
            ImGui::Dummy({inner, ImGui::GetTextLineHeightWithSpacing()});
            return inner;
        }

        ImGui::SetCursorScreenPos({at.x + inner - controlWidth, at.y});
        return controlWidth;
    }

    void SelectPlayer(const Player& p) {
        if (selected == p.id) return;
        selected = p.id;
        UiFeedback::Play(UiFeedback::Sound::Click);
    }

    float ScrollGutter() {
        return std::round(ImGui::GetFontSize() * 0.9f);
    }

    float ScrollInner() {
        // Last frame's overflow decides, so the bar never lies over the content.
        return ImGui::GetContentRegionAvail().x - (ImGui::GetScrollMaxY() > 1.0f ? ScrollGutter() : 0.0f);
    }

    namespace {
        constexpr float MinimumPageFonts = 24;

        constexpr ImGuiWindowFlags ScrollCardFlags = ImGuiWindowFlags_NoScrollbar;

    } // namespace

    float PageHeight() {
        // The spacer the menu adds after the page brings item spacing and the window's padding.
        const float spacer = Metrics::PageBottomSpacing + ImGui::GetStyle().ItemSpacing.y * 2 + 4;
        return (std::max)(ImGui::GetContentRegionAvail().y - spacer, ImGui::GetFontSize() * MinimumPageFonts);
    }

    namespace {
        struct PageFoot {
            float top = 0;
            float height = 0;
            ImVec2 contentMax;
            ImVec2 idealMax;
        };

        PageFoot pageFoot;

    } // namespace

    float BeginPageToFoot() {
        ImGuiWindow* page = ImGui::GetCurrentWindow();
        pageFoot = {ImGui::GetCursorScreenPos().y, PageHeight(), page->DC.CursorMaxPos, page->DC.IdealMaxPos};
        return (std::max)(ImGui::GetContentRegionAvail().y, pageFoot.height);
    }

    float BeginCardsToFoot() {
        const float toFoot = BeginPageToFoot();
        const ImGuiWindow* menu = ImGui::GetCurrentWindow()->RootWindow;
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float margin = at.x - menu->Pos.x;
        return std::clamp(menu->Pos.y + menu->Size.y - margin - at.y, pageFoot.height, toFoot);
    }

    void EndPageToFoot() {
        // The menu leaves room for the dock after the page itself, so the page counts only as tall as PageHeight().
        ImGuiWindow* page = ImGui::GetCurrentWindow();
        const float pageEnd = pageFoot.top + pageFoot.height;
        page->DC.CursorMaxPos = {(std::max)(pageFoot.contentMax.x, page->DC.CursorMaxPos.x), (std::max)(pageFoot.contentMax.y, pageEnd)};
        page->DC.IdealMaxPos = {(std::max)(pageFoot.idealMax.x, page->DC.IdealMaxPos.x), (std::max)(pageFoot.idealMax.y, pageEnd)};
        page->DC.CursorPos.y = pageEnd + ImGui::GetStyle().ItemSpacing.y;
    }

    bool BeginPageScroll(const char* id) {
        const ImVec2 size(ImGui::GetContentRegionAvail().x, BeginPageToFoot());
        UiWidgets::PrepareSmoothScroll(id);
        const bool open = ImGui::BeginChild(id, size, 0, ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
        UiWidgets::FinishSmoothScroll();
        return open;
    }

    void EndPageScroll() {
        // Room to scroll the end clear of the dock, which leaves content no taller than PageHeight() still.
        const float under = ImGui::GetWindowHeight() - pageFoot.height - ImGui::GetStyle().ItemSpacing.y;
        if (under > 0) ImGui::Dummy({0, under});
        UiWidgets::ScrollAffordance(Metrics::DockHeight, Palette::WindowBg);
        ImGui::EndChild();
        EndPageToFoot();
    }

    bool SortHeader(const char* id, ImVec2 at, ImVec2 size, const std::string& title, bool sorted, bool ascending, bool alignRight, const char* help, bool namesTable) {
        ImGui::SetCursorScreenPos(at);
        const bool pressed = ImGui::InvisibleButton(id, size);
        const bool hovered = ImGui::IsItemHovered();
        const float scale = namesTable ? SortTitleScale : 0.89f;
        const float line = ImGui::GetTextLineHeight() * scale;
        const float y = at.y + size.y - line - Px(6);
        const float arrow = sorted ? Px(10) : 0.0f;
        const float textWidth = (std::min)(TextWidth(title, true, scale) + 2, size.x - arrow);
        const float textX = alignRight ? at.x + size.x - textWidth - arrow : at.x;
        TextAt({textX, y}, textWidth, title, sorted || hovered || namesTable ? Palette::Text : Palette::TextMuted, true, scale);
        if (sorted) {
            // A small chevron after the title: down while the largest comes first.
            const float cx = textX + textWidth + Px(5);
            const float cy = y + line * 0.5f;
            const float reach = Px(3);
            const float rise = ascending ? -Px(2) : Px(2);
            const ImVec2 points[] = {{cx - reach, cy - rise}, {cx, cy + rise}, {cx + reach, cy - rise}};
            ImGui::GetWindowDrawList()->AddPolyline(points, 3, UiColor::ScaleAlpha(Palette::Text, ImGui::GetStyle().Alpha), ImDrawFlags_None, 1.5f);
        }
        if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (hovered && help) UiWidgets::Tooltip((title + "\n" + help).c_str());
        if (pressed) UiFeedback::Play(UiFeedback::Sound::Click);
        return pressed;
    }

    float ColumnGap() {
        return std::round(ImGui::GetStyle().ItemSpacing.x * 1.5f);
    }

    std::vector<Column> Columns(float x, float width, std::initializer_list<float> shares) {
        const float gap = ColumnGap(), usable = (std::max)(0.0f, width - gap * static_cast<float>(shares.size() - 1));
        std::vector<Column> columns;
        columns.reserve(shares.size());
        float left = x;
        for (const float share : shares) {
            const float columnWidth = std::floor(usable * share);
            columns.push_back({left, columnWidth});
            left += columnWidth + gap;
        }

        // The last column takes the rounding remainder, so the row ends on the page's edge.
        if (!columns.empty()) columns.back().width = x + width - columns.back().x;
        return columns;
    }

    bool BeginScrollCard(const char* id, ImVec2 size) {
        UiWidgets::PrepareSmoothScroll(id);
        const bool open = UiWidgets::BeginCard(id, size, 0, ScrollCardFlags);
        UiWidgets::FinishSmoothScroll();
        return open;
    }

    void EndScrollCard() {
        UiWidgets::ScrollAffordance(0.0f, Palette::BoxBg);
        UiWidgets::EndCard();
    }

    bool BeginScrollList(const char* id) {
        UiWidgets::PrepareSmoothScroll(id);
        const bool open = ImGui::BeginChild(id, ImGui::GetContentRegionAvail(), 0, ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
        UiWidgets::FinishSmoothScroll();
        return open;
    }

    void EndScrollList(bool underDock) {
        float covered = 0;
        if (underDock) {
            // The part of the list the dock floats over: the rows can scroll clear of it and fade out above it.
            const ImGuiWindow* list = ImGui::GetCurrentWindow();
            const ImGuiWindow* menu = list->RootWindow;
            covered = (std::max)(0.0f, list->Pos.y + list->Size.y - (menu->Pos.y + menu->Size.y - Metrics::DockHeight));
            if (covered > 0) ImGui::Dummy({0, covered});
        }
        UiWidgets::ScrollAffordance(covered, Palette::BoxBg);
        ImGui::EndChild();
    }

    float HeightLeft(float top, float pageHeight) {
        return (std::max)(ImGui::GetFontSize() * 4, top + pageHeight - ImGui::GetCursorScreenPos().y);
    }

    std::pair<int, int> Sides(const Snapshot& s) {
        std::vector<int> teams;
        for (const auto& [id, p] : s.players)
            if (p.team >= 0 && std::find(teams.begin(), teams.end(), p.team) == teams.end()) teams.push_back(p.team);
        std::sort(teams.begin(), teams.end());
        const int local = LocalTeam(s);
        const int first = local >= 0 ? local : teams.empty() ? -1 : teams.front();
        const auto other = std::find_if(teams.begin(), teams.end(), [first](int team) { return team != first; });
        return {first, other == teams.end() ? -1 : *other};
    }

    std::vector<const Player*> PlayersByTeam(const Snapshot& s) {
        const int first = Sides(s).first;
        std::vector<const Player*> ordered;
        for (const auto& [id, p] : s.players)
            ordered.push_back(&p);
        std::stable_sort(ordered.begin(), ordered.end(), [first](const Player* a, const Player* b) { return (a->team == first) != (b->team == first) ? a->team == first : a->team < b->team; });
        return ordered;
    }

    std::array<std::vector<const Player*>, 2> TeamRows(const Snapshot& s) {
        const auto [first, second] = Sides(s);
        std::array<std::vector<const Player*>, 2> rows;
        for (const auto& [id, p] : s.players)
            if (p.team >= 0 && (p.team == first || p.team == second)) rows[p.team == first ? 0 : 1].push_back(&p);
        for (auto& row : rows)
            std::stable_sort(row.begin(), row.end(), [](const Player* a, const Player* b) { return a->local != b->local ? a->local : a->teamPlace < b->teamPlace; });
        return rows;
    }

    RosterHit Roster(const Snapshot& s, ImVec2 at, float height, float right, int focused) {
        auto* draw = ImGui::GetWindowDrawList();
        const float alpha = ImGui::GetStyle().Alpha;
        const auto rows = TeamRows(s);
        const float size = (std::min)(LineIcon() + 2, height - 4);
        const float y = at.y + (height - size) * 0.5f;
        RosterHit hit;
        float x = at.x;
        for (int side = 0; side < 2; ++side) {
            if (side == 1 && !rows[0].empty() && !rows[1].empty()) {
                x += 4;
                if (x + 12 < right) {
                    draw->AddLine({x, at.y + 4}, {x, at.y + height - 4}, UiColor::ScaleAlpha(Palette::Divider, alpha));
                    x += 8;
                }
            }
            for (const Player* player : rows[side]) {
                if (x + size > right) break;
                ImGui::SetCursorScreenPos({x, y});
                ImGui::PushID(player->id);
                const bool clicked = ImGui::InvisibleButton("##roster", {size, size});
                const bool hovered = ImGui::IsItemHovered();
                ImGui::PopID();
                TeamPortrait(s, *player, {x, y}, size);
                const bool ringed = focused == player->id;
                if (ringed || hovered) draw->AddRect({x - 1, y - 1}, {x + size + 1, y + size + 1}, UiColor::ScaleAlpha(ringed ? Palette::AccentBright : TeamColor(s, *player), alpha), PortraitRounding(size) + 1, 0, ringed ? 1.8f : 1.2f);
                if (hovered) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    hit = {player, clicked};
                }
                x += size + 4;
            }
        }
        return hit;
    }

    namespace {
        int TeamKills(const Snapshot& s, int team) {
            int kills = 0;
            for (const auto& [id, p] : s.players)
                if (p.team == team) kills += p.scores.kills;
            return kills;
        }

    } // namespace

    std::string Percent(double value) {
        char buffer[32];
        std::snprintf(buffer, sizeof(buffer), "%.0f%%", value);
        return buffer;
    }

    namespace {
        double KillShare(const Player& p) {
            const int team = shownMatch ? TeamKills(*shownMatch, p.team) : 0;
            return team > 0 ? 100.0 * (p.scores.kills + p.scores.assists) / team : 0;
        }

        int BestStreak(const Player& p) {
            int best = 0;
            for (const auto& life : p.lives)
                best = (std::max)(best, life.kills);
            return best;
        }

        bool HasFights(const Player&) {
            return shownMatch && !shownMatch->killLog.empty();
        }

        std::pair<int, int> FightOpener(const Player& p);

        const Category categories[] = {
            {"Damage", nullptr, "Fighting", [](const Player& p) { return static_cast<double>(p.scores.damage); }, nullptr, false, nullptr, false, true},
            {"Damage on shields", nullptr, "Fighting", [](const Player& p) { return p.damageToShields; }, [](const Player& p) { return p.damageToShields > 0; }, false, nullptr, false, true},
            {"Kills", nullptr, "Fighting", [](const Player& p) { return static_cast<double>(p.scores.kills); }, nullptr, true, nullptr, false, true},
            {"Kill share", "Of team kills", "Fighting", KillShare, nullptr, false, [](const Player& p) { return Percent(KillShare(p)); }},
            {"Damage per death", nullptr, "Fighting", [](const Player& p) { return static_cast<double>(p.scores.damage) / (std::max)(1, p.scores.deaths); }, nullptr, true},
            {"Dealt per taken", nullptr, "Fighting", [](const Player& p) { return static_cast<double>(p.scores.damage) / static_cast<double>((std::max)(std::int64_t{1}, p.scores.EstimatedDamageTaken())); }, [](const Player& p) { return p.scores.EstimatedDamageTaken() > 0; }, false,
             [](const Player& p) {
                 char buffer[32];
                 std::snprintf(buffer, sizeof(buffer), "%.2f", static_cast<double>(p.scores.damage) / static_cast<double>((std::max)(std::int64_t{1}, p.scores.EstimatedDamageTaken())));
                 return std::string(buffer);
             }},
            {"Assists", nullptr, "Fighting", [](const Player& p) { return static_cast<double>(p.scores.assists); }, nullptr, true, nullptr, false, true},
            {"Solo kills", nullptr, "Fighting", [](const Player& p) { return static_cast<double>(p.scores.soloKills); }, nullptr, true, nullptr, false, true},
            {"Best streak", "In one life", "Fighting", [](const Player& p) { return static_cast<double>(BestStreak(p)); }, [](const Player& p) { return !p.lives.empty(); }, true},
            {"First kills", "Who opened each fight", "Fighting", [](const Player& p) { return static_cast<double>(FightOpener(p).first); }, HasFights, true, nullptr, false, true},
            {"Healing", "Supports only", "Helping", [](const Player& p) { return static_cast<double>(p.scores.healing); }, Healer, false, nullptr, false, true},
            {"Shielding", nullptr, "Helping", [](const Player& p) { return static_cast<double>(p.scores.shielding); }, [](const Player& p) { return p.scores.shielding > 0; }, false, nullptr, false, true},
            {"Self healing", nullptr, "Helping", [](const Player& p) { return p.selfHealing; }, nullptr, false, nullptr, false, true},
            {"Objective", nullptr, "Helping", [](const Player& p) { return static_cast<double>(p.scores.objective); }, nullptr, true, nullptr, false, true},
            {"Least overheal", "Wasted healing", "Helping", [](const Player& p) { return 100.0 * p.overhealing / (p.overhealing + p.healingDone - p.selfHealing); }, [](const Player& p) { return Healer(p) && p.overhealing > 0 && p.healingDone > p.selfHealing; }, false, [](const Player& p) { return Percent(100.0 * p.overhealing / (p.overhealing + p.healingDone - p.selfHealing)); }, true},
            {"Average life", nullptr, "Staying alive", [](const Player& p) { return p.aliveSeconds / (p.scores.deaths + 1); }, [](const Player& p) { return p.aliveSeconds > 0; }, false, [](const Player& p) { return Duration(p.aliveSeconds / (p.scores.deaths + 1)); }},
            {"Time alive", nullptr, "Staying alive", [](const Player& p) { return p.observedSeconds > 0 ? 100.0 * p.aliveSeconds / p.observedSeconds : 0.0; }, [](const Player& p) { return p.observedSeconds > 0; }, false, [](const Player& p) { return Percent(100.0 * p.aliveSeconds / p.observedSeconds); }},
            {"Fewest deaths", nullptr, "Staying alive", [](const Player& p) { return static_cast<double>(p.scores.deaths); }, nullptr, true, nullptr, true, true},
            {"First deaths", "Who died first in each fight", "Staying alive", [](const Player& p) { return static_cast<double>(FightOpener(p).second); }, HasFights, true, nullptr, true, true},
            {"Damage taken", nullptr, "Staying alive", [](const Player& p) { return static_cast<double>(p.scores.EstimatedDamageTaken()); }, nullptr, false, nullptr, false, true},
            // Rates need enough shots that a lucky few cannot top them.
            {"Hit rate", "20+ shots", "Aim and activity",
             [](const Player& p) {
                 const auto [hits, shots] = HitCounts(p);
                 return shots ? static_cast<double>(hits) / static_cast<double>(shots) : 0.0;
             },
             [](const Player& p) { return HitCounts(p).second >= 20; }, false,
             [](const Player& p) {
                 const auto [hits, shots] = HitCounts(p);
                 return Rate(hits, shots);
             }},
            {"Headshot rate", "10+ hits", "Aim and activity", [](const Player& p) { return p.aim.hits ? static_cast<double>(p.aim.headshots) / static_cast<double>(p.aim.hits) : 0.0; }, ShowsHeadshotRate, false, [](const Player& p) { return Rate(p.aim.headshots, p.aim.hits); }},
            {"Abilities used", nullptr, "Aim and activity", [](const Player& p) { return static_cast<double>(p.abilities); }, nullptr, true, nullptr, false, true},
            {"Distance", nullptr, "Aim and activity", [](const Player& p) { return p.distance; }, nullptr, false, [](const Player& p) { return Distance(p); }},
        };

    } // namespace

    const Category& CategoryNamed(std::string_view title) {
        const auto found = std::find_if(std::begin(categories), std::end(categories), [title](const Category& c) { return title == c.title; });
        return found == std::end(categories) ? categories[0] : *found;
    }

    std::vector<const Player*> Ranked(const Snapshot& s, const Category& c, std::size_t limit, bool includeZero) {
        std::vector<const Player*> result;
        for (const auto& [id, p] : s.players)
            if ((!c.eligible || c.eligible(p)) && (includeZero || c.lowerIsBetter || c.value(p) > 0)) result.push_back(&p);
        std::stable_sort(result.begin(), result.end(), [&](const Player* a, const Player* b) {
            const double va = c.value(*a), vb = c.value(*b);
            if (va != vb) return c.lowerIsBetter ? va < vb : va > vb;
            return a->scores.deaths < b->scores.deaths;
        });
        if (result.size() > limit) result.resize(limit);
        return result;
    }

    std::string CategoryText(const Category& c, const Player& p, bool exact) {
        if (c.format) return c.format(p);
        return c.count || exact ? Number(c.value(p)) : Compact(c.value(p));
    }

    double OverallScore(const Snapshot& s, const Player& p) {
        std::vector<double> parts;
        for (const char* title : {"Kills", "Kill share", "Damage", "Damage per death", "Dealt per taken", "Healing", "Shielding", "Objective", "Assists"}) {
            const auto& c = CategoryNamed(title);
            double best = 0;
            for (const auto& [id, other] : s.players)
                best = (std::max)(best, c.value(other));
            parts.push_back(best > 0 ? c.value(p) / best : 0);
        }

        std::sort(parts.rbegin(), parts.rend());
        return 25 * (parts[0] + parts[1] + parts[2] + parts[3]);
    }

    void MirrorRow(float width, const std::string& label, const std::string& left, const std::string& right, double leftValue, double rightValue, double maximum, ImU32 leftColor, ImU32 rightColor, bool leftStrong, bool rightStrong, float rankWidth, const std::string& leftRank, const std::string& rightRank, float valueFonts, float rowHeight) {
        const float font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight();
        const float height = rowHeight > 0 ? rowHeight : std::round(font * 1.7f), labelWidth = std::clamp(width * 0.24f, font * 7, font * 11), valueWidth = font * valueFonts, gap = font * 0.5f;
        const auto at = ImGui::GetCursorScreenPos();
        const float textY = at.y + (height - line) * 0.5f, barY = at.y + (height - 8) * 0.5f;
        const float center = at.x + width * 0.5f;
        const float barWidth = (width - labelWidth - (valueWidth + rankWidth + gap) * 2) * 0.5f;
        const float leftBar = center - labelWidth * 0.5f - barWidth, rightBar = center + labelWidth * 0.5f;
        if (rankWidth > 0) {
            TextAt({at.x, textY}, rankWidth, leftRank, Palette::TextFaint, false, 0.85f);
            RightText(at.x + width, textY, rightRank, Palette::TextFaint, false, 0.85f);
        }

        RightText(leftBar - gap, textY, left, leftStrong ? Palette::Text : Palette::TextMuted, leftStrong);
        TextAt({rightBar + barWidth + gap, textY}, valueWidth, right, rightStrong ? Palette::Text : Palette::TextMuted, rightStrong);
        Bar({leftBar, barY}, barWidth, leftValue, maximum, leftColor, 8, true);
        Bar({rightBar, barY}, barWidth, rightValue, maximum, rightColor, 8);
        CenterText(at.x + width * 0.5f - labelWidth * 0.5f, labelWidth, textY, label, Palette::TextMuted, false, 0.88f);
        ImGui::Dummy({width, height - ImGui::GetStyle().ItemSpacing.y});
    }

    Role ChampionRole(std::string_view champion) {
        static constexpr std::string_view frontline[] = {"Ash", "Atlas", "Azaan", "Barik", "Fernando", "Inara", "Khan", "Makoa", "Nyx", "Raum", "Ruckus", "Terminus", "Torvald", "Yagorath"};
        static constexpr std::string_view flank[] = {"Androxus", "Buck", "Caspian", "Evie", "Koga", "Lex", "Maeve", "Skye", "Talus", "Vatu", "VII", "Vora", "Zhin"};
        if (SupportChampion(champion)) return Role::Support;
        if (std::find(std::begin(frontline), std::end(frontline), champion) != std::end(frontline)) return Role::Frontline;
        if (std::find(std::begin(flank), std::end(flank), champion) != std::end(flank)) return Role::Flank;
        return Role::Damage;
    }

    const Archive::MetPlayer* KnownPlayer(const Player& p) {
        const auto it = archive->met.find(p.id);
        return p.id > 0 && it != archive->met.end() ? &it->second : nullptr;
    }

    std::string FlaggedBefore(const Archive::MetPlayer& person) {
        if (!person.flagged) return {};
        return "Flagged in " + std::to_string(person.flagged) + " of " + Counted(static_cast<std::uint64_t>(person.games), "match", "matches") + " with them";
    }

    std::string KnownPlayerText(const Archive::MetPlayer& person) {
        std::string text;
        const int against = person.winsAgainst + person.lossesAgainst, with = person.winsWith + person.lossesWith;
        if (against) text = "Against them you won " + std::to_string(person.winsAgainst) + " of " + std::to_string(against) + ", kills " + std::to_string(person.killsOn) + " : " + std::to_string(person.deathsTo);
        if (with) text += (text.empty() ? "With them you won " : ". With them you won ") + std::to_string(person.winsWith) + " of " + std::to_string(with);
        return text;
    }

    std::string VersusAverage(const Snapshot& s, const Player& p) {
        constexpr int EnoughGames = 3;
        if (!p.local || s.seconds < 60) return {};
        const auto record = std::find_if(archive->champions.begin(), archive->champions.end(), [&p](const Archive::ChampionRecord& r) { return r.champion == p.champion; });
        if (record == archive->champions.end() || record->games < EnoughGames || record->seconds <= 0) return {};
        const auto role = ChampionRole(p.champion);
        const bool healing = role == Role::Support, shielding = role == Role::Frontline;
        const double now = (healing ? p.scores.healing : shielding ? p.scores.shielding : p.scores.damage) / s.seconds;
        const double usual = static_cast<double>(healing ? record->healing : shielding ? record->shielding : record->damage) / record->seconds;
        if (usual <= 0) return {};
        const auto percent = static_cast<int>(std::round(100 * (now / usual - 1)));
        return (percent >= 0 ? "+" : "") + std::to_string(percent) + "% " + (healing ? "healing" : shielding ? "shielding" : "damage") + " vs your usual " + p.champion;
    }

    std::vector<Matchup> Matchups(const Snapshot& s, const Player& focus) {
        std::vector<Matchup> result;
        for (const auto& [id, other] : s.players)
            if (Opponents(focus, other)) result.push_back({&other, Relationship(s, focus.id, id), Relationship(s, id, focus.id)});
        std::stable_sort(result.begin(), result.end(), [](const Matchup& a, const Matchup& b) {
            if (a.KillBalance() != b.KillBalance()) return a.KillBalance() < b.KillBalance();
            return a.dealt.damage - a.taken.damage < b.dealt.damage - b.taken.damage;
        });
        return result;
    }

    std::vector<Recipient> Recipients(const Snapshot& s, const Player& support) {
        std::vector<Recipient> result;
        for (const auto& [id, other] : s.players) {
            if (!Allies(support, other)) continue;
            if (const double healing = Relationship(s, support.id, id).healing; healing > 0) result.push_back({&other, healing});
        }

        std::stable_sort(result.begin(), result.end(), [](const Recipient& a, const Recipient& b) { return a.healing > b.healing; });
        return result;
    }

    std::vector<const Player*> Supports(const Snapshot& s, int firstTeam) {
        std::vector<const Player*> supports;
        for (const auto& [id, p] : s.players)
            if (p.team >= 0 && HealsAllies(s, p)) supports.push_back(&p);
        std::stable_sort(supports.begin(), supports.end(), [firstTeam](const Player* a, const Player* b) {
            if ((a->team == firstTeam) != (b->team == firstTeam)) return a->team == firstTeam;
            if (a->team != b->team) return a->team < b->team;
            return Healer(*a) && !Healer(*b);
        });
        return supports;
    }

    namespace {
        bool AnyPlayerHas(const Snapshot& s, const std::function<bool(const PlayerStreams&)>& has) {
            if (!s.streams) return false;
            for (std::size_t slot = 0; slot < s.streams->PlayerIds().size(); ++slot)
                if (has(s.streams->Of(static_cast<int>(slot)))) return true;
            return false;
        }

    } // namespace

    bool ShowsWholeMatch(const Snapshot& s) {
        return !s.replay && s.wholeMatch && AnyPlayerHas(s, [](const PlayerStreams& player) { return !player.tracks.View().empty(); });
    }

    double GameNow(const Snapshot& s) {
        static double seenSeconds = -1, told = 0;
        static std::chrono::steady_clock::time_point seenAt;
        const auto now = std::chrono::steady_clock::now();
        if (s.seconds != seenSeconds) {
            if (s.seconds < seenSeconds) told = 0;
            seenSeconds = s.seconds;
            seenAt = now;
        }

        constexpr double MostAhead = 0.5;
        told = (std::max)(told, s.seconds + (std::min)(MostAhead, std::chrono::duration<double>(now - seenAt).count()) * s.timeRate);
        return told;
    }

    Fight WholeMatch(const Snapshot& s) {
        Fight whole;
        whole.end = s.seconds;
        whole.whole = true;
        if (s.active || s.following) {
            whole.liveDelay = s.following ? FollowedLeadSeconds : s.practice ? RangeLiveDelaySeconds : LiveDelaySeconds;
            whole.end = (std::max)(0.0, GameNow(s) - whole.liveDelay);
        }

        const int firstTeam = Sides(s).first;
        for (const auto& kill : s.killLog)
            if (const auto killer = s.players.find(kill.killer); killer != s.players.end()) ++whole.kills[killer->second.team == firstTeam ? 0 : 1];
        for (const auto& use : s.ultimates)
            if (const auto player = s.players.find(use.player); player != s.players.end()) ++whole.ultimates[player->second.team == firstTeam ? 0 : 1];
        return whole;
    }

    bool FightStillRunning(const Snapshot& s, const Fight& fight) {
        return !fight.showsEveryone && fight.liveDelay <= 0 && s.active && s.seconds - fight.end <= FightGapSeconds;
    }

    bool HiddenWhileFightRuns(const Snapshot& s, const Fight& fight, const Player& p) {
        return FightStillRunning(s, fight) && LocalTeam(s) >= 0 && p.team != LocalTeam(s);
    }

    std::vector<Fight> ReadFights(const Snapshot& s) {
        std::vector<Fight> fights;
        const int firstTeam = Sides(s).first;
        for (const auto& kill : s.killLog) {
            if (fights.empty() || kill.at - fights.back().end > FightGapSeconds) fights.push_back({kill.at, kill.at, {}, {}, kill.killer, kill.victim});
            auto& fight = fights.back();
            fight.end = kill.at;
            const auto killer = s.players.find(kill.killer);
            if (killer != s.players.end()) ++fight.kills[killer->second.team == firstTeam ? 0 : 1];
        }
        for (const auto& use : s.ultimates) {
            const auto player = s.players.find(use.player);
            if (player == s.players.end()) continue;
            for (auto& fight : fights)
                if (use.at >= fight.start - UltimatesLeadIn && use.at <= fight.end && !HiddenWhileFightRuns(s, fight, player->second)) ++fight.ultimates[player->second.team == firstTeam ? 0 : 1];
        }
        return fights;
    }

    namespace {
        std::pair<int, int> FightOpener(const Player& p) {
            static const Snapshot* readFor = nullptr;
            static std::size_t readKills = 0;
            static std::map<int, std::pair<int, int>> opened;
            if (!shownMatch) return {};
            if (readFor != shownMatch || readKills != shownMatch->killLog.size()) {
                readFor = shownMatch;
                readKills = shownMatch->killLog.size();
                opened.clear();
                for (const auto& fight : ReadFights(*shownMatch)) {
                    ++opened[fight.firstKiller].first;
                    ++opened[fight.firstVictim].second;
                }
            }
            const auto entry = opened.find(p.id);
            return entry == opened.end() ? std::pair<int, int>{} : entry->second;
        }

    } // namespace

    bool Wipe(const Fight& fight) {
        constexpr int WipeKills = 4;
        return fight.kills[0] >= WipeKills || fight.kills[1] >= WipeKills;
    }

    std::pair<double, double> FightWindow(const Fight& fight) {
        constexpr double LeadIn = 5, Tail = 3;
        if (fight.whole || fight.play) return {fight.start, fight.end};
        return {(std::max)(0.0, fight.start - LeadIn), fight.end + Tail};
    }

    std::string Score(const Snapshot& s) {
        const auto points = Archive::Points(s);
        return points ? std::to_string(points->first) + " : " + std::to_string(points->second) : std::string{};
    }

    const char* ResultLabel(Result result) {
        return result == Result::Win ? "Win" : result == Result::Loss ? "Loss" : "No result";
    }

    ImU32 ResultColor(Result result) {
        return result == Result::Win ? Palette::Success : result == Result::Loss ? Palette::Danger : Palette::TextFaint;
    }

    std::string ResultSummary(const Snapshot& s, ImU32* color) {
        const auto result = MatchResult(s);
        if (s.active && result == Result::Unknown) {
            *color = Palette::Text;
            return "Live";
        }

        *color = ResultColor(result);
        return ResultLabel(result);
    }

    const Player* PlayerById(const Snapshot& s, int id) {
        const auto it = s.players.find(id);
        return it == s.players.end() ? nullptr : &it->second;
    }

    const Player& KnownPlayer(const Snapshot& s, int id) {
        static const Player nobody = [] {
            Player player;
            player.team = -1;
            return player;
        }();
        const Player* found = PlayerById(s, id);
        return found ? *found : nobody;
    }

    void SelectDefault(const Snapshot& s) {
        // A followed match is replaced as it arrives, so it is keyed by session as the live one is.
        const bool byFile = archived && !archivedPath.empty();
        const std::pair<bool, std::uintptr_t> view{archived != nullptr, byFile ? reinterpret_cast<std::uintptr_t>(archived.get()) : static_cast<std::uintptr_t>(s.session)};
        if (view == shownView && s.players.contains(selected)) return;
        shownView = view;
        selected = s.players.empty() ? 0 : s.players.begin()->first;
        if (const auto* local = LocalPlayer(s)) selected = local->id;
    }

    std::span<const Category> Categories() {
        return categories;
    }

} // namespace MatchLedger::Ui::Detail
