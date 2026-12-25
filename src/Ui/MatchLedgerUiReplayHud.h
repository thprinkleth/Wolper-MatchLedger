#pragma once

#include <functional>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "Ui/MatchLedgerUiFightScene.h"

namespace MatchLedger::Ui::Detail {

    inline constexpr ImU32 HudWhite = IM_COL32(0xff, 0xff, 0xff, 0xff);
    inline constexpr ImU32 HudMuted = IM_COL32(0xb4, 0xbe, 0xc8, 0xff);
    inline constexpr ImU32 HealthWhite = IM_COL32(0xee, 0xee, 0xee, 0xff);
    inline constexpr ImU32 ShieldGold = IM_COL32(0xff, 0xe0, 0x52, 0xff);
    inline constexpr ImU32 BloodPurple = IM_COL32(0xd2, 0x02, 0xf0, 0xff);

    float HudPartShown(float shown, int order);

    inline constexpr int HudLastPart = 3;

    inline constexpr float CrosshairGrown = 2.2f;

    template<typename Draw>
    void HudPart(float shown, int order, ImVec2 from, Draw&& draw, ImVec2 middle = {}, float grown = 1) {
        if (shown >= 1) {
            draw();
            return;
        }

        const float part = HudPartShown(shown, order);
        if (part <= 0) return;
        auto* list = ImGui::GetWindowDrawList();
        const int first = list->VtxBuffer.Size;
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * part);
        draw();
        ImGui::PopStyleVar();
        if (ReduceMotion()) return;
        const float left = 1 - part, scale = 1 + (grown - 1) * left;
        for (int index = first; index < list->VtxBuffer.Size; ++index) {
            ImVec2& at = list->VtxBuffer[index].pos;
            at = {middle.x + (at.x - middle.x) * scale + from.x * left, middle.y + (at.y - middle.y) * scale + from.y * left};
        }
    }

    inline constexpr float MovieEm = 1.331f;

    using HudFace = HudFonts::Face;

    struct HudFont {
        ImFont* font;
        float size;
    };

    struct HudStage {
        ImVec2 at, size;
        float scale = 1;
        float Left(float x) const {
            return at.x + x * scale;
        }

        float Right(float x) const {
            return at.x + size.x - (1920 - x) * scale;
        }

        float Middle(float x) const {
            return at.x + size.x * 0.5f + (x - 960) * scale;
        }

        float Top(float y) const {
            return at.y + y * scale;
        }

        float Bottom(float y) const {
            return at.y + size.y - (1080 - y) * scale;
        }

        float Center(float y) const {
            return at.y + size.y * 0.5f + (y - 540) * scale;
        }
    };

    struct SceneStage {
        float left = 0, top = 0, k = 1;
        ImVec2 At(float x, float y) const {
            return {left + x * k, top + y * k};
        }
    };

    namespace AbilityBar {
        constexpr float Lmb = 739.2f, Q = 833.2f, F = 1009.2f, Rmb = 1103.2f, Top = 943, IconMiddle = 39;
        // The top of the frame of a ready ultimate, the row's highest part.
        constexpr float Highest = 870;
        // Below this the keys can't be read, and they go.
        constexpr float SmallestKey = 8;
    } // namespace AbilityBar

    void KillRewardsOver(const Snapshot& s, const FightPicture& picture, ImVec2 at, ImVec2 size, float foot = 0, float lowest = FLT_MAX);

    // Shared helpers eliminating Replay / Killcam / POTG duplication
    inline std::function<std::optional<ImVec2>(const Position&)> ProjectToRect(const FightView::Camera& camera, ImVec2 size, ImVec2 origin) {
        return [camera, size, origin](const Position& where) -> std::optional<ImVec2> {
            const auto spot = FightView::Project(camera, size, where);
            if (!spot) return std::nullopt;
            return ImVec2(origin.x + spot->x, origin.y + spot->y);
        };
    }

    inline FightView::Frame DrawFightView(const Snapshot& s, const FightPicture& picture, ImVec2 pixels, std::span<const FightView::Actor> actorsOverride = {}) {
        const auto actors = actorsOverride.empty() ? std::span<const FightView::Actor>(picture.actors) : actorsOverride;
        return FightView::Draw(s.map, picture.clock, picture.camera, actors, picture.shots, picture.pieces, picture.bubbles, picture.effects, pixels, Palette::WindowBg, picture.hands ? &*picture.hands : nullptr, picture.sights, {}, picture.points, picture.movers);
    }

    template<class Body>
    void DrawFullscreenPictureWindow(const char* name, Body&& body) {
        ImGui::SetNextWindowPos({0, 0});
        ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        if (ImGui::Begin(name, nullptr, (HudPanel & ~ImGuiWindowFlags_AlwaysAutoResize) | ImGuiWindowFlags_NoBackground)) {
            ImGui::BringWindowToDisplayBack(ImGui::GetCurrentWindow());
            body();
        }

        ImGui::End();
        ImGui::PopStyleVar(2);
    }

    // Where UIWorldOverlay has a place of the picture. Its movie lies in the middle of a picture taller than its own 16:9, and
    // the game squeezes the places into its height. On every screen the game's picture is 16:9 or 16:10, with black bars round it
    // (TgClientSettings.GetDesiredAspectRatio), so in narrower ones the places stay.
    ImVec2 OnWorldOverlay(ImVec2 spot, ImVec2 at, ImVec2 size);
    // The bars over everyone, and the portraits over dead teammates.
    void FightBars(const Snapshot& s, const FightPicture& picture, ImVec2 at, ImVec2 size, const std::function<std::optional<ImVec2>(const Position&)>& screen);
    void LockedHeadsOver(const FightPicture& picture, const std::function<std::optional<ImVec2>(const Position&)>& screen);
    // K is the HUD's scale, which bounds the targeters' size.
    void TargetMarksOver(const FightPicture& picture, const std::function<std::optional<ImVec2>(const Position&)>& screen, float k);
    void WorldSignsOver(const FightPicture& picture, const std::function<std::optional<ImVec2>(const Position&)>& screen, ImVec2 at, ImVec2 size);
    void ObjectiveMarksOver(const FightPicture& picture, const std::function<std::optional<ImVec2>(const Position&)>& screen, ImVec2 at, ImVec2 size);
    ImRect ImmersiveRectOn(ImVec2 display);
    ImRect ImmersiveRect();
    ImRect FloatingRect(const ImRect& menu);
    void ImmersiveRim(const ImRect& area);
    float UpdateFloating();
    // Keeps photo mode's controls up a little longer.
    void KeepPhotoControls();
    // How far they show this frame, 0 to 1: while the pointer moves without turning the camera, and shortly after.
    float UpdatePhotoControls();
    void FightCrosshair(ImVec2 middle);
    float FontPixels(float pixels);
    float MovieAscent(HudFace face);
    HudFont HudFontFor(HudFace face, float em);
    float HudTextWidth(float em, const std::string& text, HudFace face = HudFace::SemiBold);
    void HudText(ImVec2 at, float em, const std::string& text, ImU32 color, float alpha = 1, HudFace face = HudFace::SemiBold);
    void FightNumbers(std::span<const FightNumber> numbers, ImVec2 at, ImVec2 size, const std::function<std::optional<ImVec2>(const Position&)>& screen, std::span<const ImRect> keepOut);
    float HudScale(ImVec2 size);
    // A scope or an ultimate's scene, which the game lays over the whole rest of its HUD: drawn after all of it.
    void EyeOverlays(const FightPicture& picture, ImVec2 at, ImVec2 size);
    void HealthPanelOver(const Snapshot& s, const Player& player, const FightHud& hud, const HudStage& stage, double clock);
    void FightHudOver(const Snapshot& s, const FightPicture& picture, ImVec2 at, ImVec2 size, float foot = 0);
    void PictureLabel(ImVec2 at, ImVec2 size);
    // The game's frames a second, as the overlay counts them, inset from `at`: a picture's top left corner.
    void FrameRateLabel(ImVec2 at);
    void DeathScreenOver(const Snapshot& s, const FightPicture& picture, ImVec2 at, ImVec2 size, float foot = 0);
    std::vector<ImRect> NumberKeepOut(const FightPicture& picture, ImVec2 at, ImVec2 size, float foot, bool topBar);
    std::pair<ImVec2, ImVec2> PictureCrop(ImVec2 rendered, ImVec2 size);
    std::optional<ImVec2> OnPicture(const FightView::Camera& camera, ImVec2 rendered, ImVec2 at, ImVec2 size, const Position& where);
    // The picture with nothing over it.
    void PlainPicture(ImTextureID texture, ImVec2 rendered, ImVec2 at, ImVec2 size, float rounding);
    void ShowFightPicture(const Snapshot& s, std::span<const FightEvent> events, ImTextureID texture, ImVec2 rendered, ImVec2 at, ImVec2 size, float rounding, bool tooltips, float hudFoot = 0, bool marked = false);
    float EasedLoaded(float loaded);
    void LoadingWithNoPicture(ImVec2 at, ImVec2 size, const FightView::Frame& frame);
    void LoadingOverPicture(ImVec2 at, ImVec2 size, const FightView::Frame& frame);
    ImU32 SideColor(std::size_t side);
    void TeamRowOver(const Snapshot& s, const FightPicture& picture, std::size_t side, float x, float y, bool fromRight, bool keys);
    void TeamCardsArt(const Snapshot& s, const FightPicture& picture, const HudStage& stage, std::size_t side, bool keys);
    // Gives where the teams' cards end.
    float TopOver(const Snapshot& s, const FightPicture& picture, const ImRect& area, bool keys);
    float KillFeedOver(const Snapshot& s, const FightPicture& picture, const ImRect& area);
    std::string AccoladeText(Accolade what);
    void KillRewardsOver(const Snapshot& s, const FightPicture& picture, ImVec2 at, ImVec2 size, float foot, float lowest);

} // namespace MatchLedger::Ui::Detail
