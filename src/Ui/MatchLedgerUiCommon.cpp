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
#include <vector>

#include "Model/MatchLedgerCombat.h"
#include "Storage/MatchLedgerReports.h"
#include "src/Game/ChampionNames.h"
#include "src/Game/MapNames.h"
#include "src/Overlay/ChampionPortraits.h"
#include "src/Overlay/UiFeedback.h"
#include "src/State/OverlayState.h"
#include "src/State/StreamerMode.h"
#ifdef _WIN32
#include "src/Overlay/SetupSheet.h"
#endif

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

    std::string Date(std::int64_t unix) {
        const auto time = static_cast<std::time_t>(unix);
        std::tm local{};
        char buffer[48];
        if (unix <= 0) return "Date unknown";
#ifdef _WIN32
        const bool known = localtime_s(&local, &time) == 0;
#else
        const bool known = localtime_r(&time, &local) != nullptr;
#endif
        if (!known || !std::strftime(buffer, sizeof(buffer), "%d %b %Y, %H:%M", &local)) return "Date unknown";
        return buffer;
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

        std::string Distance(double units) {
            const auto [value, unit] = DistanceParts(units);
            return value + " " + unit;
        }

        std::string Distance(const Player& p) {
            const auto [total, totalUnit] = DistanceParts(p.distance);
            const auto [flat, flatUnit] = DistanceParts(p.horizontalDistance);
            if (std::string_view(totalUnit) == flatUnit) return total + " (" + flat + ") " + totalUnit;
            return total + " " + totalUnit + " (" + flat + " " + flatUnit + ")";
        }

    } // namespace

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

    std::string PlayerName(const Player& p) {
        return StreamerMode::PlayerName(p.name.empty() ? "Player " + std::to_string(p.id) : p.name, p.local);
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
            bool open = false;
            std::shared_ptr<const Snapshot> match;
            int player = 0;
            std::string name;
            std::array<bool, std::size(Reports::SeenReasons)> seen{};
            std::array<char, Reports::MaximumNoteBytes + 1> note{};
            bool loadoutChecked = false;
            bool sure = false;
        };

        ReportDraft reportDraft;

        // In the order of Reports::SeenReasons, whose last is told in the reporter's own words.
        constexpr const char* SeenLabels[] = {"Aimbot", "Wallhack", "Speedhack", "Respawn hack", "Shieldhack", "Healhack", "Cooldownhack"};
        constexpr std::size_t OtherReason = std::size(SeenLabels);
        static_assert(OtherReason + 1 == std::size(Reports::SeenReasons));

        const char* ReportTooltip(Reports::State state, bool flagged, bool watched) {
            if (state == Reports::State::Limited) return "25 reports can be sent in 24 hours.";
            if (state == Reports::State::Failed) return "The report did not arrive.";
            if (state == Reports::State::Sending || state == Reports::State::Sent) return "Sends this match's stats and recording to the report server.";
            if (flagged) return "Sends this match's stats and recording to the report server. Sent during a match, it is completed when the match ends.";
            if (!watched) return "Watch this match's replay for a minute first, so you have seen it for yourself.";
            return "Say what you saw in the replay, then send this match's stats and recording to the report server.";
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

    namespace {
        struct ReportStep {
            Reports::State state = Reports::State::None;
            bool flagged = false;
            bool watched = false;

            bool Ready() const {
                return watched && (state == Reports::State::None || state == Reports::State::Failed);
            }

            const char* Label() const {
                switch (state) {
                    case Reports::State::Sending:
                        return "Sending";
                    case Reports::State::Sent:
                        return "Reported";
                    case Reports::State::Limited:
                        return "Limit reached";
                    case Reports::State::Failed:
                        return "Try again";
                    default:
                        return "Report";
                }
            }
        };

        // Only for a player ReportOffered() is true for.
        ReportStep StepOfReport(const Player& p) {
            const auto& match = archived ? archived : liveMatch;
            const bool flagged = Flagged(p);
            return {Reports::StateOf(*match, p.id), flagged, flagged || Reports::ReplayWatched(match->matchId)};
        }

        void StartReport(const Player& p) {
            const auto& match = archived ? archived : liveMatch;
            if (Flagged(p)) {
                Reports::ReportPlayer(match, p.id);
                return;
            }
            reportDraft = {.open = true, .match = match, .player = p.id, .name = PlayerName(p)};
        }
    } // namespace

    float ReportButton(const Player& p, float right, float y, float height, float width) {
        if (!ReportOffered(p)) return 0;
        const ReportStep report = StepOfReport(p);
        if (width <= 0) width = TextWidth(report.Label(), true) + ImGui::GetFontSize() * 1.8f;
        ImGui::SetCursorScreenPos({right - width, y});
        ImGui::PushID(p.id);
        ImGui::BeginDisabled(!report.Ready());
        if (UiWidgets::Button(report.Label(), {width, height})) StartReport(p);
        ImGui::EndDisabled();
        ImGui::PopID();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) UiWidgets::Tooltip(ReportTooltip(report.state, report.flagged, report.watched));
        return width;
    }

    void ReportFlag(const Player& p, ImVec2 at, float size, bool rowHovered) {
        if (!ReportOffered(p)) return;
        const ReportStep report = StepOfReport(p);
        const bool sent = report.state == Reports::State::Sending || report.state == Reports::State::Sent;
        if (!rowHovered && !report.flagged && !sent) return;

        ImGui::SetCursorScreenPos(at);
        ImGui::PushID(p.id);
        ImGui::BeginDisabled(!report.Ready());
        const bool pressed = ImGui::InvisibleButton("##reportFlag", {size, size});
        const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
        ImGui::EndDisabled();
        ImGui::PopID();

        auto* draw = ImGui::GetWindowDrawList();
        const float alpha = ImGui::GetStyle().Alpha * (report.Ready() || sent ? 1.0f : 0.45f);
        const ImU32 color = UiColor::ScaleAlpha(report.flagged ? DetectionColor(p.combat.detection) : hovered || sent ? Palette::Text : Palette::TextMuted, alpha);
        if (hovered && report.Ready()) draw->AddRectFilled(at, {at.x + size, at.y + size}, UiColor::ScaleAlpha(Palette::Fill, alpha), Metrics::ControlRounding);
        const ImVec2 pole(at.x + std::round(size * 0.32f), at.y + std::round(size * 0.24f));
        const float foot = at.y + std::round(size * 0.78f);
        const ImVec2 cloth[] = {pole, {at.x + size * 0.76f, pole.y + size * 0.17f}, {pole.x, pole.y + size * 0.34f}};
        if (sent) draw->AddConvexPolyFilled(cloth, 3, color);
        draw->AddPolyline(cloth, 3, color, ImDrawFlags_Closed, 1.4f);
        draw->AddLine(pole, {pole.x, foot}, color, 1.6f);

        if (hovered) UiWidgets::Tooltip((std::string(report.Label()) + "\n" + ReportTooltip(report.state, report.flagged, report.watched)).c_str());
        if (!pressed) return;
        UiFeedback::Play(UiFeedback::Sound::Click);
        StartReport(p);
    }

#ifdef _WIN32
    SheetAnswer SheetButtons(const char* confirm, const char* missing) {
        const float font = ImGui::GetFontSize();
        const float spacing = std::round(font * 0.6f);
        const float cancelWidth = (std::max)(std::round(font * 7.0f), UiWidgets::ButtonWidth("Cancel"));
        const float confirmWidth = UiWidgets::ButtonWidth(confirm, UiWidgets::ButtonKind::Primary);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - cancelWidth - spacing - confirmWidth);
        // Esc in a text field only leaves the field.
        const bool escaped = !ImGui::GetIO().WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Escape, false);
        const bool cancelled = UiWidgets::Button("Cancel", {cancelWidth, ImGui::GetFrameHeight()});
        ImGui::SameLine(0, spacing);
        ImGui::BeginDisabled(missing != nullptr);
        const bool confirmed = UiWidgets::Button(confirm, {confirmWidth, ImGui::GetFrameHeight()}, UiWidgets::ButtonKind::Primary);
        ImGui::EndDisabled();
        if (missing && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) UiWidgets::Tooltip(missing);
        return confirmed ? SheetAnswer::Confirm : cancelled || escaped ? SheetAnswer::Cancel : SheetAnswer::None;
    }

    namespace {
        // In two columns; the last place is for anything else, in the reporter's own words.
        void SeenChoices(ReportDraft& draft) {
            constexpr std::size_t Rows = (std::size(SeenLabels) + 1) / 2;
            UiWidgets::BeginRings("What you saw");
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const float width = ImGui::GetContentRegionAvail().x;
            const float gap = Px(18);
            const float column = std::floor((width - gap) * 0.5f);
            float foot = at.y;
            for (int side = 0; side < 2; ++side) {
                UiWidgets::BeginRegion({at.x + static_cast<float>(side) * (column + gap), at.y}, column);
                for (std::size_t reason = side * Rows; reason < (std::min)(std::size(SeenLabels), (side + 1) * Rows); ++reason)
                    UiWidgets::RingSwitch(SeenLabels[reason], &draft.seen[reason]);
                if (side == 1) UiWidgets::TextField("##note", "Something else", draft.note.data(), draft.note.size(), 0, column);
                foot = (std::max)(foot, UiWidgets::EndRegion());
            }
            draft.seen[OtherReason] = draft.note[0] != '\0';
            ImGui::SetCursorScreenPos(at);
            ImGui::Dummy({width, foot - at.y});
            UiWidgets::EndRings();
        }

        void SendReport(const ReportDraft& draft) {
            std::vector<int> seen;
            for (std::size_t i = 0; i < draft.seen.size(); ++i)
                if (draft.seen[i]) seen.push_back(static_cast<int>(i));
            Reports::ReportPlayer(draft.match, draft.player, seen, draft.note.data());
        }
    } // namespace

    // A report by hand asks the reporter what they saw and whether they are sure, in a sheet over the page.
    void ReportSheet() {
        // A sheet left open as the menu closed fades out with it, and is gone when the menu opens again.
        static bool closedWithMenu = false;
        const bool menuOpen = overlayState.menuOpen.load(std::memory_order_acquire);
        if (menuOpen && std::exchange(closedWithMenu, false)) reportDraft.open = false;
        if (!menuOpen && reportDraft.open) closedWithMenu = true;
        ReportDraft& draft = reportDraft;
        if (!SetupSheet::Begin("report", draft.open, ("Report " + draft.name).c_str(), std::round(ImGui::GetFontSize() * 32.0f))) {
            if (draft.match) draft = {};
            return;
        }

        SeenChoices(draft);
        UiWidgets::BeginRings("Before you send it");
        UiWidgets::RingSwitch("Their cards and talent don't explain it", &draft.loadoutChecked);
        UiWidgets::RingSwitch("I'm sure this is cheating", &draft.sure);
        UiWidgets::EndRings();
        UiWidgets::StatusLine(UiWidgets::Tone::Warning, "Misusing reports can get you blocked from reporting");
        ImGui::Dummy({0, std::round(ImGui::GetFontSize() * 0.6f)});

        const bool anySeen = std::ranges::any_of(draft.seen, [](bool seen) { return seen; });
        const char* const missing = !anySeen ? "Pick what you saw." : !draft.loadoutChecked || !draft.sure ? "Confirm both lines above." : nullptr;
        const SheetAnswer answer = SheetButtons("Send report", missing);
        SetupSheet::End();
        if (!draft.open || answer == SheetAnswer::None) return;
        if (answer == SheetAnswer::Confirm) SendReport(draft);
        draft.open = false;
    }
#else
    // The browser viewer sends no reports.
    void ReportSheet() {}
#endif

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

    bool TableRow(ImVec2 at, ImVec2 size, ImU32 ground) {
        const bool hovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) && ImGui::IsMouseHoveringRect(at, {at.x + size.x, at.y + size.y});
        if (const ImU32 color = hovered ? Palette::BoxHover : ground) ImGui::GetWindowDrawList()->AddRectFilled({at.x, at.y + 1}, {at.x + size.x, at.y + size.y - 1}, UiColor::ScaleAlpha(color, ImGui::GetStyle().Alpha), Metrics::ControlRounding);
        Hairline(at, size.x);
        return hovered;
    }

    void HoverTooltip(ImVec2 at, ImVec2 size, const std::string& text) {
        if (ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(at, {at.x + size.x, at.y + size.y})) UiWidgets::Tooltip(text.c_str());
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

    void Portrait(const std::string& champion, ImVec2 position, float size) {
        auto* draw = ImGui::GetWindowDrawList();
        const ImVec2 end(position.x + size, position.y + size);
        const float rounding = PortraitRounding(size);
        if (const ImTextureID texture = ChampionPortraits::Get(champion)) {
            draw->AddImageRounded(texture, position, end, {0, 0}, {1, 1}, ImGui::GetColorU32(ImVec4(1, 1, 1, 1)), rounding);
        } else {
            draw->AddRectFilled(position, end, UiColor::ScaleAlpha(Palette::Raised, ImGui::GetStyle().Alpha), rounding);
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

    void TeamPortrait(const Snapshot& s, const Player& p, ImVec2 at, float size, bool inView) {
        Portrait(p.champion, at, size);
        const float inset = PortraitRounding(size) * 0.6f;
        ImGui::GetWindowDrawList()->AddRectFilled({at.x + inset, at.y + size - 2}, {at.x + size - inset, at.y + size}, UiColor::ScaleAlpha(inView ? ViewTeamColor(s, p) : TeamColor(s, p), ImGui::GetStyle().Alpha), 1);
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
        const std::string name = PlayerName(p);
        const float dotRoom = Flagged(p) ? 12.0f : 0.0f;
        const float nameWidth = (std::min)(textWidth - dotRoom, TextWidth(name, true) + 2);
        TextAt({textX, nameY}, nameWidth, name, NameColor(p), true);
        if (Flagged(p)) ImGui::GetWindowDrawList()->AddCircleFilled({textX + nameWidth + 6, nameY + line * 0.5f}, 3.5f, UiColor::ScaleAlpha(DetectionColor(p.combat.detection), ImGui::GetStyle().Alpha));
        if (block) TextAt({textX, center + 1}, textWidth, ChampionName(p), Palette::TextMuted, false, 0.85f);
    }

    float Px(float pixels) {
        return std::round(pixels * ImGui::GetFontSize() / 13.5f);
    }

    void WhoCell(const Player& p, ImVec2 at, float width, float height, float scale) {
        const float line = ImGui::GetTextLineHeight();
        const float top = at.y + (height - line * scale) * 0.5f;
        // Streamer mode already names the local player "You".
        if (!p.local || StreamerMode::Hides(p.name, true)) {
            TextAt({at.x, top}, width, PlayerName(p), NameColor(p), true, scale);
            return;
        }
        const std::string name = PlayerName(p);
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

    void PanelLabel(ImVec2 at, const std::string& text, ImU32 color) {
        TextAt(at, TextWidth(text, true, 0.89f) + 2, text, color, true, 0.89f);
    }

    void ChampionCell(const std::string& champion, const std::string& name, ImVec2 at, float width, float rowHeight, ImU32 color) {
        const float icon = (std::min)(LineIcon(), rowHeight - 2);
        Portrait(champion, {at.x, at.y + (rowHeight - icon) * 0.5f}, icon);
        const float room = width - icon - IconGap;
        TextAt({at.x + icon + IconGap, at.y + (rowHeight - ImGui::GetTextLineHeight()) * 0.5f}, room, name, color, true);
        if (TextWidth(name, true) > room) HoverTooltip(at, {width, rowHeight}, name);
    }

    void PlayerTooltip(const Snapshot& s, const Player& p, bool inView) {
        UiWidgets::BeginTooltip();
        const std::string name = PlayerName(p);
        const float icon = LineIcon(), nameWidth = TextWidth(name, true) + 2;
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::Dummy({icon + IconGap + nameWidth, icon});
        TeamPortrait(s, p, at, icon, inView);
        TextAt({at.x + icon + IconGap, at.y + (icon - ImGui::GetTextLineHeight()) * 0.5f}, nameWidth, name, NameColor(p), true);
        UiWidgets::EndTooltip();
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

    void SelectPlayer(const Player& p) {
        if (selected == p.id) return;
        selected = p.id;
        UiFeedback::Play(UiFeedback::Sound::Click);
    }

    float ScrollGutter() {
        return std::round(ImGui::GetFontSize() * 0.9f);
    }

    bool SortHeader(const char* id, ImVec2 at, ImVec2 size, const std::string& title, bool sorted, bool ascending, bool alignRight, const char* help) {
        ImGui::SetCursorScreenPos(at);
        const bool pressed = ImGui::InvisibleButton(id, size);
        const bool hovered = ImGui::IsItemHovered();
        const float scale = 0.89f;
        const float line = ImGui::GetTextLineHeight() * scale;
        const float y = at.y + size.y - line - Px(6);
        const float arrow = sorted ? Px(10) : 0.0f;
        const float textWidth = (std::min)(TextWidth(title, true, scale) + 2, size.x - arrow);
        const float textX = alignRight ? at.x + size.x - textWidth - arrow : at.x;
        TextAt({textX, y}, textWidth, title, sorted || hovered ? Palette::Text : Palette::TextMuted, true, scale);
        if (sorted) SortMark({textX + textWidth + Px(5), y + line * 0.5f}, ascending);
        if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (hovered && help) UiWidgets::Tooltip((title + "\n" + help).c_str());
        if (pressed) UiFeedback::Play(UiFeedback::Sound::Click);
        return pressed;
    }

    void SortMark(ImVec2 center, bool ascending) {
        const float reach = Px(3);
        const float rise = ascending ? -Px(2) : Px(2);
        const ImVec2 points[] = {{center.x - reach, center.y - rise}, {center.x, center.y + rise}, {center.x + reach, center.y - rise}};
        ImGui::GetWindowDrawList()->AddPolyline(points, 3, UiColor::ScaleAlpha(Palette::Text, ImGui::GetStyle().Alpha), ImDrawFlags_None, 1.5f);
    }

    bool BeginScrollList(const char* id, float height) {
        UiWidgets::PrepareSmoothScroll(id);
        const bool open = ImGui::BeginChild(id, {ImGui::GetContentRegionAvail().x, height}, 0, ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
        UiWidgets::FinishSmoothScroll();
        return open;
    }

    void EndScrollList() {
        UiWidgets::ScrollAffordance();
        ImGui::EndChild();
    }

    float RingSwitchAt(ImVec2 at, float height, const char* label, bool* value, const char* help) {
        const float width = UiWidgets::RingIndent() + std::ceil(TextWidth(label)) + 1;
        const float ringRow = std::round(ImGui::GetFontSize() * 1.7f);
        UiWidgets::BeginRegion({at.x, at.y + std::round((height - ringRow) * 0.5f)}, width);
        UiWidgets::RingSwitch(label, value, help);
        UiWidgets::EndRegion();
        return width;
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

    std::array<std::vector<const Player*>, 2> TeamRows(const Snapshot& s) {
        const auto [first, second] = Sides(s);
        std::array<std::vector<const Player*>, 2> rows;
        for (const auto& [id, p] : s.players)
            if (p.team >= 0 && (p.team == first || p.team == second)) rows[p.team == first ? 0 : 1].push_back(&p);
        for (auto& row : rows)
            std::stable_sort(row.begin(), row.end(), [](const Player* a, const Player* b) { return a->local > b->local; });
        return rows;
    }

    float NameWidth(const std::array<std::vector<const Player*>, 2>& teams) {
        float widest = 0;
        for (const auto& team : teams) {
            for (const Player* p : team) {
                float width = TextWidth(PlayerName(*p), true) + 2;
                if (p->local) width += TextWidth("you", false, 0.92f) + Px(8);
                widest = (std::max)(widest, width);
            }
        }
        return std::clamp(widest, Px(100), Px(220));
    }

    RosterHit Roster(const Snapshot& s, ImVec2 at, float height, float right, int focused) {
        auto* draw = ImGui::GetWindowDrawList();
        const float alpha = ImGui::GetStyle().Alpha;
        const auto rows = TeamRows(s);
        const float size = std::round(height - 4);
        const float y = std::round(at.y + (height - size) * 0.5f);
        const float gap = Px(4);
        RosterHit hit;
        // The ring round the first stays inside the page's edge.
        float x = at.x + 1;
        for (int side = 0; side < 2; ++side) {
            if (side == 1 && !rows[0].empty() && !rows[1].empty()) {
                x += gap;
                if (x + gap * 3 < right) {
                    draw->AddLine({x, at.y + 4}, {x, at.y + height - 4}, UiColor::ScaleAlpha(Palette::Divider, alpha));
                    x += gap * 2;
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
                x += size + gap;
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
            {"Damage", "Fighting", [](const Player& p) { return static_cast<double>(p.scores.damage); }, nullptr, false, nullptr, false, true},
            {"Damage on shields", "Fighting", [](const Player& p) { return p.damageToShields; }, [](const Player& p) { return p.damageToShields > 0; }, false, nullptr, false, true},
            {"Kills", "Fighting", [](const Player& p) { return static_cast<double>(p.scores.kills); }, nullptr, true, nullptr, false, true},
            {"Kill share", "Fighting", KillShare, nullptr, false, [](const Player& p) { return Percent(KillShare(p)); }},
            {"Damage per death", "Fighting", [](const Player& p) { return static_cast<double>(p.scores.damage) / (std::max)(1, p.scores.deaths); }, nullptr, true},
            {"Dealt per taken", "Fighting", [](const Player& p) { return static_cast<double>(p.scores.damage) / static_cast<double>((std::max)(std::int64_t{1}, p.scores.EstimatedDamageTaken())); }, [](const Player& p) { return p.scores.EstimatedDamageTaken() > 0; }, false,
             [](const Player& p) {
                 char buffer[32];
                 std::snprintf(buffer, sizeof(buffer), "%.2f", static_cast<double>(p.scores.damage) / static_cast<double>((std::max)(std::int64_t{1}, p.scores.EstimatedDamageTaken())));
                 return std::string(buffer);
             }},
            {"Assists", "Fighting", [](const Player& p) { return static_cast<double>(p.scores.assists); }, nullptr, true, nullptr, false, true},
            {"Solo kills", "Fighting", [](const Player& p) { return static_cast<double>(p.scores.soloKills); }, nullptr, true, nullptr, false, true},
            {"Best streak", "Fighting", [](const Player& p) { return static_cast<double>(BestStreak(p)); }, [](const Player& p) { return !p.lives.empty(); }, true},
            {"First kills", "Fighting", [](const Player& p) { return static_cast<double>(FightOpener(p).first); }, HasFights, true, nullptr, false, true},
            {"Healing", "Helping", [](const Player& p) { return static_cast<double>(p.scores.healing); }, Healer, false, nullptr, false, true},
            {"Shielding", "Helping", [](const Player& p) { return static_cast<double>(p.scores.shielding); }, [](const Player& p) { return p.scores.shielding > 0; }, false, nullptr, false, true},
            {"Self healing", "Helping", [](const Player& p) { return p.selfHealing; }, nullptr, false, nullptr, false, true},
            {"Objective", "Helping", [](const Player& p) { return static_cast<double>(p.scores.objective); }, nullptr, true, nullptr, false, true},
            {"Least overheal", "Helping", [](const Player& p) { return 100.0 * p.overhealing / (p.overhealing + p.healingDone - p.selfHealing); }, [](const Player& p) { return Healer(p) && p.overhealing > 0 && p.healingDone > p.selfHealing; }, false, [](const Player& p) { return Percent(100.0 * p.overhealing / (p.overhealing + p.healingDone - p.selfHealing)); }, true},
            {"Average life", "Staying alive", [](const Player& p) { return p.aliveSeconds / (p.scores.deaths + 1); }, [](const Player& p) { return p.aliveSeconds > 0; }, false, [](const Player& p) { return Duration(p.aliveSeconds / (p.scores.deaths + 1)); }},
            {"Time alive", "Staying alive", [](const Player& p) { return p.observedSeconds > 0 ? 100.0 * p.aliveSeconds / p.observedSeconds : 0.0; }, [](const Player& p) { return p.observedSeconds > 0; }, false, [](const Player& p) { return Percent(100.0 * p.aliveSeconds / p.observedSeconds); }},
            {"Fewest deaths", "Staying alive", [](const Player& p) { return static_cast<double>(p.scores.deaths); }, nullptr, true, nullptr, true, true},
            {"First deaths", "Staying alive", [](const Player& p) { return static_cast<double>(FightOpener(p).second); }, HasFights, true, nullptr, true, true},
            {"Damage taken", "Staying alive", [](const Player& p) { return static_cast<double>(p.scores.EstimatedDamageTaken()); }, nullptr, false, nullptr, false, true},
            // Rates need enough shots that a lucky few cannot top them.
            {"Hit rate", "Aim and activity",
             [](const Player& p) {
                 const auto [hits, shots] = HitCounts(p);
                 return shots ? static_cast<double>(hits) / static_cast<double>(shots) : 0.0;
             },
             [](const Player& p) { return HitCounts(p).second >= 20; }, false,
             [](const Player& p) {
                 const auto [hits, shots] = HitCounts(p);
                 return Rate(hits, shots);
             }},
            {"Headshot rate", "Aim and activity", [](const Player& p) { return p.aim.hits ? static_cast<double>(p.aim.headshots) / static_cast<double>(p.aim.hits) : 0.0; }, ShowsHeadshotRate, false, [](const Player& p) { return Rate(p.aim.headshots, p.aim.hits); }},
            {"Abilities used", "Aim and activity", [](const Player& p) { return static_cast<double>(p.abilities); }, nullptr, true, nullptr, false, true},
            {"Distance", "Aim and activity", [](const Player& p) { return p.distance; }, nullptr, false, [](const Player& p) { return Distance(p); }},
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

    namespace {
        Role ChampionRole(std::string_view champion) {
            static constexpr std::string_view frontline[] = {"Ash", "Atlas", "Azaan", "Barik", "Fernando", "Inara", "Khan", "Makoa", "Nyx", "Raum", "Ruckus", "Terminus", "Torvald", "Yagorath"};
            static constexpr std::string_view flank[] = {"Androxus", "Buck", "Caspian", "Evie", "Koga", "Lex", "Maeve", "Skye", "Talus", "Vatu", "VII", "Vora", "Zhin"};
            if (SupportChampion(champion)) return Role::Support;
            if (std::find(std::begin(frontline), std::end(frontline), champion) != std::end(frontline)) return Role::Frontline;
            if (std::find(std::begin(flank), std::end(flank), champion) != std::end(flank)) return Role::Flank;
            return Role::Damage;
        }

    } // namespace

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
