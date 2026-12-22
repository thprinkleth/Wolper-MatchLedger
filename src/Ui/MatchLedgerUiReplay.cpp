#include "Ui/MatchLedgerUi.h"
#include "Ui/MatchLedgerUiClipExport.h"
#include "Ui/MatchLedgerUiReplayHud.h"

#ifdef _WIN32
#include <windows.h>
#else
#include "src/Input/VirtualKeys.h"
#endif

#include <algorithm>
#include <array>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <map>
#include <numbers>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "FightView/MatchLedgerKillcamLayer.h"
#include "Model/MatchLedgerPlayOfTheGame.h"
#include "Product/MatchLedgerRuntime.h"
#include "Storage/MatchLedgerReports.h"
#include "Support/MatchLedgerFightProbe.h"
#include "src/Overlay/ChampionPortraits.h"
#include "src/Overlay/UiFeedback.h"
#include "src/State/OverlayState.h"

namespace MatchLedger::Ui {
    namespace Detail {

        namespace {
#ifndef _WIN32
            // The browser's player page: the fullscreen view alone, with a bar of its own (PlayerPage).
            bool playerOnly = false;
            // Its picture is up with nothing left to load: no loading bar shows.
            bool playerLoaded = false;
#else
            constexpr bool playerOnly = false;
#endif

            void TogglePlaying(const Fight& fight) {
                const auto [from, to] = FightWindow(fight);
                if (!fightPlaying && fightClock >= to && fight.liveDelay <= 0) fightClock = from;
                fightPlaying = !fightPlaying;
            }

            void StepSpeed(int step) {
                fightSpeed = std::clamp(fightSpeed + step, 0, static_cast<int>(PlaybackSpeeds.size()) - 1);
            }

            void Skip(const Snapshot& s, const Fight& fight, const std::vector<Fight>& fights, bool ahead) {
                constexpr double JustStarted = 2, Past = 0.05;
                const auto [from, to] = FightWindow(fight);
                const auto targets = SkipTargets(s, fight, fights);
                if (ahead) {
                    const auto next = std::upper_bound(targets.begin(), targets.end(), fightClock + Past);
                    if (next != targets.end()) fightClock = *next;
                } else {
                    const auto next = std::lower_bound(targets.begin(), targets.end(), fightClock - JustStarted);
                    fightClock = next == targets.begin() ? from : *std::prev(next);
                }
                fightClock = std::clamp(fightClock, from, to);
            }

            void TogglePhotoMode() {
                if (photoMode)
                    photoMode = false;
                else
                    EnterPhotoMode();
            }

            void ScrubTo(const Fight& fight, float share) {
                const auto [from, to] = FightWindow(fight);
                fightClock = from + (to - from) * std::clamp(share, 0.0f, 1.0f);
            }

            float TimelineFoot() {
                const float font = ImGui::GetFontSize();
                return std::round(font * 0.5f) + std::round(font * 2.1f);
            }

            enum class TransportIcon {
                Prev,
                Play,
                Pause,
                Next,
                Photo,
                Clip
            };

            bool TransportButton(const char* id, TransportIcon icon, ImVec2 at, ImVec2 size, bool enabled, bool primary, const char* tooltip) {
                auto* draw = ImGui::GetWindowDrawList();
                const float alpha = ImGui::GetStyle().Alpha * (enabled ? 1.0f : 0.45f);
                ImGui::SetCursorScreenPos(at);
                ImGui::BeginDisabled(!enabled);
                const bool pressed = ImGui::InvisibleButton(id, size);
                ImGui::EndDisabled();
                const bool hovered = enabled && ImGui::IsItemHovered();
                const bool active = enabled && ImGui::IsItemActive();
                if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (tooltip && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) UiWidgets::Tooltip(tooltip);
                const ImU32 bg = primary ? (active ? Palette::Accent : hovered ? Palette::AccentBright : Palette::Accent) : (active ? Palette::Raised : hovered ? Palette::FillHover : Palette::Fill);
                draw->AddRectFilled(at, {at.x + size.x, at.y + size.y}, UiColor::ScaleAlpha(bg, alpha), Metrics::ControlRounding);
                if (!primary) draw->AddRect(at, {at.x + size.x, at.y + size.y}, UiColor::ScaleAlpha(hovered ? Palette::Accent : Palette::Rim, alpha), Metrics::ControlRounding);

                const ImVec2 c(std::round(at.x + size.x * 0.5f), std::round(at.y + size.y * 0.5f));
                const float r = std::round((std::min)(size.x, size.y) * 0.25f);
                const ImU32 ink = UiColor::ScaleAlpha(primary ? Palette::OnAccent : Palette::Text, alpha);
                const float barW = (std::max)(2.0f, std::round(r * 0.38f));
                switch (icon) {
                    case TransportIcon::Prev: {
                        const float left = c.x - r * 0.9f, right = c.x + r * 0.9f;
                        draw->AddRectFilled({left, c.y - r}, {left + barW, c.y + r}, ink);
                        draw->AddTriangleFilled({left + barW + 1.0f, c.y}, {right, c.y - r}, {right, c.y + r}, ink);
                        break;
                    }
                    case TransportIcon::Play: {
                        draw->AddTriangleFilled({c.x - r * 0.72f, c.y - r}, {c.x + r * 0.98f, c.y}, {c.x - r * 0.72f, c.y + r}, ink);
                        break;
                    }
                    case TransportIcon::Pause: {
                        draw->AddRectFilled({c.x - r * 0.78f, c.y - r}, {c.x - r * 0.78f + barW * 1.15f, c.y + r}, ink);
                        draw->AddRectFilled({c.x + r * 0.78f - barW * 1.15f, c.y - r}, {c.x + r * 0.78f, c.y + r}, ink);
                        break;
                    }
                    case TransportIcon::Next: {
                        const float left = c.x - r * 0.9f, right = c.x + r * 0.9f;
                        draw->AddTriangleFilled({left, c.y - r}, {right - barW - 1.0f, c.y}, {left, c.y + r}, ink);
                        draw->AddRectFilled({right - barW, c.y - r}, {right, c.y + r}, ink);
                        break;
                    }
                    case TransportIcon::Photo: {
                        // A stills camera from the front: a solid body with its viewfinder hump and shutter button, and a big lens.
                        const ImU32 cut = UiColor::ScaleAlpha(bg, alpha);
                        const float half = std::round(r * 1.5f), top = c.y - std::round(r * 0.7f), bottom = c.y + std::round(r * 1.15f);
                        const float hump = std::round(r * 0.45f), lens = (bottom - top) * 0.38f;
                        const ImVec2 middle(c.x, (top + bottom) * 0.5f);
                        draw->AddQuadFilled({c.x - r * 0.45f, top - hump}, {c.x + r * 0.45f, top - hump}, {c.x + r * 0.8f, top + 1}, {c.x - r * 0.8f, top + 1}, ink);
                        draw->AddRectFilled({c.x - half + r * 0.3f, top - (std::max)(1.0f, std::round(r * 0.2f))}, {c.x - half + r * 0.75f, top + 1}, ink);
                        draw->AddRectFilled({c.x - half, top}, {c.x + half, bottom}, ink, r * 0.3f);
                        draw->AddCircleFilled(middle, lens, cut, 24);
                        draw->AddCircleFilled(middle, lens * 0.55f, ink, 24);
                        break;
                    }
                    case TransportIcon::Clip: {
                        // A frame of film: the picture between two rows of holes.
                        const ImU32 cut = UiColor::ScaleAlpha(bg, alpha);
                        const float halfWidth = std::round(r * 1.5f), halfHeight = std::round(r * 1.15f);
                        const float edge = (std::max)(2.0f, std::round(r * 0.55f)), hole = (std::max)(1.0f, std::round(r * 0.3f));
                        draw->AddRectFilled({c.x - halfWidth, c.y - halfHeight}, {c.x + halfWidth, c.y + halfHeight}, ink, r * 0.25f);
                        draw->AddRectFilled({c.x - halfWidth + edge, c.y - halfHeight + hole}, {c.x + halfWidth - edge, c.y + halfHeight - hole}, cut);
                        for (const float side : {-1.0f, 1.0f}) {
                            const float x = std::round(c.x + side * (halfWidth - edge * 0.5f) - hole * 0.5f);
                            for (const float row : {-1.0f, 0.0f, 1.0f}) {
                                const float y = std::round(c.y + row * (halfHeight - hole * 1.5f) - hole * 0.5f);
                                draw->AddRectFilled({x, y}, {x + hole, y + hole}, cut);
                            }
                        }
                        break;
                    }
                }
                if (pressed) UiFeedback::Play(UiFeedback::Sound::Click);
                return pressed;
            }

            // What is marked for a clip, over a seek bar: a bracket at each mark, and the stretch between two shaded.
            template<typename Place>
            void ClipMarksOver(const ClipExport::Marks& marks, Place&& place, float top, float bottom) {
                if (!marks.start && !marks.end) return;
                auto* draw = ImGui::GetWindowDrawList();
                const float alpha = ImGui::GetStyle().Alpha;
                const ImU32 ink = UiColor::ScaleAlpha(Palette::Text, alpha);
                if (marks.start && marks.end) draw->AddRectFilled({place(*marks.start), top}, {place(*marks.end), bottom}, UiColor::ScaleAlpha(Palette::Text, alpha * 0.16f));
                const auto bracket = [&](double at, bool opens) {
                    const float x = std::round(place(at)), stem = opens ? x + 2 : x - 2, foot = opens ? x + 5 : x - 5;
                    draw->AddRectFilled({(std::min)(x, stem), top}, {(std::max)(x, stem), bottom}, ink);
                    draw->AddRectFilled({(std::min)(x, foot), top}, {(std::max)(x, foot), top + 2}, ink);
                    draw->AddRectFilled({(std::min)(x, foot), bottom - 2}, {(std::max)(x, foot), bottom}, ink);
                };
                if (marks.start) bracket(*marks.start, true);
                if (marks.end) bracket(*marks.end, false);
            }

            void SpeedSlider(const char* id, ImVec2 at, float width, float height, bool clickable = true) {
                constexpr int Stops = static_cast<int>(PlaybackSpeeds.size());
                auto* draw = ImGui::GetWindowDrawList();
                const float alpha = ImGui::GetStyle().Alpha;
                const float padX = std::round((std::max)(6.0f, height * 0.28f));
                const float left = at.x + padX, right = (std::max)(left + 8.0f, at.x + width - padX);
                const float trackW = right - left;
                const float cy = std::round(at.y + height * 0.5f);

                bool hovered = false, active = false;
                if (clickable) {
                    ImGui::SetCursorScreenPos(at);
                    ImGui::InvisibleButton(id, {width, height});
                    hovered = ImGui::IsItemHovered();
                    active = ImGui::IsItemActive();
                    if (hovered || active) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    const auto& io = ImGui::GetIO();
                    if (active) {
                        const float t = std::clamp((io.MousePos.x - left) / trackW, 0.0f, 1.0f);
                        const int step = std::clamp(static_cast<int>(std::lround(t * static_cast<float>(Stops - 1))), 0, Stops - 1);
                        if (step != fightSpeed) {
                            fightSpeed = step;
                            UiFeedback::Play(UiFeedback::Sound::Click);
                        }
                    }
                    if (hovered && io.MouseWheel != 0.0f) {
                        const int dir = io.MouseWheel > 0.0f ? 1 : -1;
                        const int next = std::clamp(fightSpeed + dir, 0, Stops - 1);
                        if (next != fightSpeed) {
                            fightSpeed = next;
                            UiFeedback::Play(UiFeedback::Sound::Click);
                        }
                    }
                    if (hovered || active) {
                        const std::string tip = "Playback speed";
                        UiWidgets::Tooltip(tip.c_str());
                    }
                }

                const float ratio = static_cast<float>(fightSpeed) / static_cast<float>(Stops - 1);
                const float thumbX = std::round(left + trackW * ratio);
                const float trackHalfH = 1.5f;
                draw->AddRectFilled({left, cy - trackHalfH}, {right, cy + trackHalfH}, UiColor::ScaleAlpha(Palette::Fill, alpha), 1.5f);
                draw->AddRectFilled({left, cy - trackHalfH}, {thumbX, cy + trackHalfH}, UiColor::ScaleAlpha((hovered || active) ? Palette::AccentBright : Palette::Accent, alpha), 1.5f);

                for (int i = 0; i < Stops; ++i) {
                    const float nx = std::round(left + trackW * (static_cast<float>(i) / static_cast<float>(Stops - 1)));
                    const bool reached = i <= fightSpeed;
                    const float tickHalfH = i == 2 ? 4.5f : 3.2f;
                    draw->AddLine({nx, cy - tickHalfH}, {nx, cy + tickHalfH}, UiColor::ScaleAlpha(reached ? Palette::AccentBright : Palette::TextFaint, alpha), 1.3f);
                }
                const float thumbR = (hovered || active) ? 5.6f : 4.6f;
                draw->AddCircleFilled({thumbX, cy}, thumbR + 1.0f, UiColor::ScaleAlpha(Palette::WindowBg, alpha * 0.9f), 16);
                draw->AddCircleFilled({thumbX, cy}, thumbR, UiColor::ScaleAlpha(Palette::Text, alpha), 16);
                draw->AddCircle({thumbX, cy}, thumbR, UiColor::ScaleAlpha((hovered || active) ? Palette::AccentBright : Palette::Accent, alpha), 16, 1.4f);
            }

            void ScrubSlider(const char* id, const Fight& fight, const ClipExport::Marks& marks, ImVec2 at, float width, float height) {
                const auto [from, to] = FightWindow(fight);
                const double span = (std::max)(0.01, to - from);
                auto* draw = ImGui::GetWindowDrawList();
                const float alpha = ImGui::GetStyle().Alpha;
                const float padX = 5.0f;
                const float left = at.x + padX, right = (std::max)(left + 8.0f, at.x + width - padX);
                const float trackW = right - left;
                const float cy = std::round(at.y + height * 0.5f);

                ImGui::SetCursorScreenPos(at);
                ImGui::InvisibleButton(id, {width, height});
                const bool hovered = ImGui::IsItemHovered();
                const bool active = ImGui::IsItemActive();
                if (hovered || active) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                const auto& io = ImGui::GetIO();
                const float pointerShare = std::clamp((io.MousePos.x - left) / trackW, 0.0f, 1.0f);
                if (active) ScrubTo(fight, pointerShare);

                const float share = static_cast<float>(std::clamp((fightClock - from) / span, 0.0, 1.0));
                const float thumbX = std::round(left + trackW * share);
                const float trackHalfH = (hovered || active) ? 2.6f : 1.8f;
                draw->AddRectFilled({left, cy - trackHalfH}, {right, cy + trackHalfH}, UiColor::ScaleAlpha(Palette::Fill, alpha), trackHalfH);
                draw->AddRectFilled({left, cy - trackHalfH}, {thumbX, cy + trackHalfH}, UiColor::ScaleAlpha((hovered || active) ? Palette::AccentBright : Palette::Accent, alpha), trackHalfH);
                ClipMarksOver(marks, [&](double time) { return left + trackW * static_cast<float>(std::clamp((time - from) / span, 0.0, 1.0)); }, cy - 6, cy + 6);

                if (hovered && !active) {
                    const float hoverX = std::round(left + trackW * pointerShare);
                    draw->AddLine({hoverX, cy - 5.0f}, {hoverX, cy + 5.0f}, UiColor::ScaleAlpha(Palette::TextFaint, alpha * 0.7f), 1.0f);
                }

                const float thumbR = active ? 6.0f : hovered ? 5.2f : 4.2f;
                draw->AddCircleFilled({thumbX, cy}, thumbR + 1.0f, UiColor::ScaleAlpha(Palette::WindowBg, alpha * 0.9f), 16);
                draw->AddCircleFilled({thumbX, cy}, thumbR, UiColor::ScaleAlpha(Palette::Text, alpha), 16);
                draw->AddCircle({thumbX, cy}, thumbR, UiColor::ScaleAlpha((hovered || active) ? Palette::AccentBright : Palette::Accent, alpha), 16, 1.3f);

                if (hovered || active) {
                    const double shownTime = active ? fightClock : from + span * static_cast<double>(pointerShare);
                    const std::string tip = Duration(shownTime) + " / " + Duration(to);
                    UiWidgets::Tooltip(tip.c_str());
                }
            }

            // The seek bar of the views that fill the picture, as one item: the rounds, pushes and points along the
            // line, and each kill as a cross on its team's side of it, larger for the watched player's kills and
            // ringed where they died.
            void MarkedTrack(const Snapshot& s, const Fight& fight, std::span<const FightEvent> events, std::span<const Playback::Moment> moments, const FightPicture& picture, float trackLeft, float trackWidth, float y, float height) {
                auto* draw = ImGui::GetWindowDrawList();
                const float font = ImGui::GetFontSize(), alpha = ImGui::GetStyle().Alpha;
                const float middleY = std::round(y + height * 0.5f);
                const ImU32 ink = UiColor::ScaleAlpha(Palette::Text, alpha);
                const auto [from, to] = FightWindow(fight);
                ImGui::SetCursorScreenPos({trackLeft, y});
                ImGui::InvisibleButton("##scrub", {trackWidth, height});
                if (ImGui::IsItemHovered() || ImGui::IsItemActive()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (ImGui::IsItemActive()) ScrubTo(fight, (ImGui::GetMousePos().x - trackLeft) / trackWidth);
                const auto place = [&](double time) { return std::round(trackLeft + trackWidth * static_cast<float>(std::clamp((time - from) / (std::max)(0.01, to - from), 0.0, 1.0))); };
                const float top = y + 4, bottom = y + height - 4;
                // Between a round's end and the next start nothing happens: those stretches are shaded.
                for (std::size_t index = 0; index < moments.size(); ++index) {
                    if (moments[index].kind != Playback::MomentKind::RoundEnd) continue;
                    const auto next = std::find_if(moments.begin() + static_cast<std::ptrdiff_t>(index), moments.end(), [](const Playback::Moment& moment) { return moment.kind == Playback::MomentKind::RoundStart; });
                    draw->AddRectFilled({place(moments[index].at), top}, {next == moments.end() ? place(to) : place(next->at), bottom}, UiColor::ScaleAlpha(Palette::BoxBg, alpha));
                }
                draw->AddRectFilled({trackLeft, middleY - 1}, {trackLeft + trackWidth, middleY + 1}, UiColor::ScaleAlpha(Palette::Fill, alpha));
                draw->AddRectFilled({trackLeft, middleY - 1}, {place(picture.clock), middleY + 1}, UiColor::ScaleAlpha(Palette::TextMuted, alpha));
                const auto sideOf = [&](int team) -> std::size_t { return team == picture.top.teams[1] ? 1 : 0; };
                const float mark = std::round(font * 0.17f), above = middleY - std::round(font * 0.45f), below = middleY + std::round(font * 0.45f);
                for (const auto& moment : moments) {
                    const float spot = place(moment.at);
                    switch (moment.kind) {
                        case Playback::MomentKind::RoundStart:
                            draw->AddRectFilled({spot, top}, {spot + 1, bottom}, UiColor::ScaleAlpha(Palette::Text, alpha * 0.45f));
                            break;
                        case Playback::MomentKind::PushStart:
                            draw->AddRectFilled({spot, top + 4}, {spot + 1, bottom - 4}, UiColor::ScaleAlpha(Palette::Text, alpha * 0.25f));
                            break;
                        case Playback::MomentKind::Scored: {
                            const ImU32 color = UiColor::ScaleAlpha(SideColor(sideOf(moment.team)), alpha);
                            draw->AddRectFilled({spot, top}, {spot + 2, below}, color);
                            draw->AddRectFilled({spot + 2, top}, {spot + 2 + mark * 2.4f, top + mark * 1.8f}, color);
                            break;
                        }
                        case Playback::MomentKind::Checkpoint:
                            draw->AddTriangleFilled({spot, middleY - mark * 1.4f}, {spot + mark, middleY + 1}, {spot - mark, middleY + 1}, UiColor::ScaleAlpha(moment.team >= 0 ? SideColor(sideOf(moment.team)) : Palette::Text, alpha));
                            break;
                        case Playback::MomentKind::Overtime:
                            draw->AddCircleFilled({spot, middleY}, mark, UiColor::ScaleAlpha(Palette::Warning, alpha));
                            break;
                        default:
                            break;
                    }
                }
                for (const auto& event : events) {
                    if (event.kind != FightEventKind::Kill) continue;
                    const float spot = place(event.at);
                    const Player* player = PlayerById(s, event.player);
                    if (!player) continue;
                    const std::size_t side = sideOf(player->team);
                    const float rowY = side == 0 ? above : below;
                    const ImU32 color = UiColor::ScaleAlpha(SideColor(side), alpha);
                    const bool theirs = picture.watching && event.player == picture.watching, died = picture.watching && event.victim == picture.watching;
                    const float arm = theirs ? mark * 1.4f : mark;
                    draw->AddLine({spot - arm, rowY - arm}, {spot + arm, rowY + arm}, color, theirs ? 2.5f : 1.5f);
                    draw->AddLine({spot - arm, rowY + arm}, {spot + arm, rowY - arm}, color, theirs ? 2.5f : 1.5f);
                    if (died) draw->AddCircle({spot, rowY}, mark * 1.9f, ink, 0, 1.5f);
                }
                ClipMarksOver(ClipExport::Marked(s), place, top, bottom);
                draw->AddCircleFilled({place(picture.clock), middleY}, std::round(font * 0.28f), ink);
            }

            void TimelineOver(const Snapshot& s, const Fight& fight, const std::vector<Fight>& fights, std::span<const FightEvent> events, std::span<const Playback::Moment> moments, const FightPicture& picture, const ImRect& area) {
                const float font = ImGui::GetFontSize(), inset = std::round(font * 0.5f), pad = std::round(font * 0.6f), gap = std::round(font * 0.4f);
                const float height = TimelineFoot() - inset, width = area.GetWidth() - inset * 2;
                const ImVec2 at(area.Min.x + inset, area.Max.y - inset - height);
                floatingOverTimeline = ImRect(at, {at.x + width, at.y + height}).Contains(ImGui::GetIO().MousePos);
                PictureLabel(at, {width, height});
                constexpr float TextScale = 0.82f;
                const float textY = std::round(at.y + (height - ImGui::GetTextLineHeight() * TextScale) * 0.5f);
                // The same buttons, in the same order, as under the small view.
                const float buttonHeight = (std::min)(height - 8, std::round((std::max)(font * 1.45f, 22.0f)) - 4), buttonY = std::round(at.y + (height - buttonHeight) * 0.5f);
                const float stepWidth = std::round(buttonHeight * 1.25f), playWidth = std::round(buttonHeight * 1.48f), buttonGap = 4;
                float x = at.x + pad;
                if (TransportButton("##back", TransportIcon::Prev, {x, buttonY}, {stepWidth, buttonHeight}, true, false, "Back (Left arrow)")) Skip(s, fight, fights, false);
                x += stepWidth + buttonGap;
                if (TransportButton("##play", fightPlaying ? TransportIcon::Pause : TransportIcon::Play, {x, buttonY}, {playWidth, buttonHeight}, true, true, fightPlaying ? "Pause (Space)" : "Play (Space)")) TogglePlaying(fight);
                x += playWidth + buttonGap;
                if (TransportButton("##ahead", TransportIcon::Next, {x, buttonY}, {stepWidth, buttonHeight}, true, false, "Ahead (Right arrow)")) Skip(s, fight, fights, true);
                x += stepWidth + gap * 1.5f;

                float right = at.x + width - pad;

                right -= stepWidth;
                if (TransportButton("##photo", TransportIcon::Photo, {right, buttonY}, {stepWidth, buttonHeight}, !PlayIntroRuns(), photoMode, photoMode ? "Leave photo mode (P)" : "Photo mode (P)")) TogglePhotoMode();
                if (ClipExport::Offered()) {
                    const char* blocked = ClipExport::Unavailable(s);
                    right -= buttonGap + stepWidth;
                    if (TransportButton("##clip", TransportIcon::Clip, {right, buttonY}, {stepWidth, buttonHeight}, !blocked && !PlayIntroRuns(), false, blocked ? blocked : "Export clip (I and O mark where it starts and ends)")) ClipExport::Open(s);
                }
                right -= gap;

                const std::string speed = SpeedText(fightSpeed);
                const float speedWidth = TextWidth("0.25x", true, TextScale) + 4.0f;
                right -= speedWidth;
                CenterText(right, speedWidth, textY, speed, fightSpeed == 2 ? Palette::TextMuted : Palette::Text, true, TextScale);
                const float sliderWidth = std::round(font * 5.6f);
                right -= sliderWidth + gap * 0.4f;
                SpeedSlider("##overSpeed", {right, at.y + 3}, sliderWidth, height - 6, true);
                right -= gap * 1.2f;

                const std::string length = Duration(FightWindow(fight).second);
                right -= TextWidth(length, false, TextScale) + 2;
                TextAt({right, textY}, TextWidth(length, false, TextScale) + 2, length, Palette::TextMuted, false, TextScale);
                right -= gap * 1.5f;

                const float trackLeft = std::round(x), trackWidth = right - trackLeft;
                if (trackWidth >= font * 4) MarkedTrack(s, fight, events, moments, picture, trackLeft, trackWidth, at.y, height);
            }

            // A slider over a picture, for a share from 0 to 1, as one item. True while it is dragged.
            bool ShareSlider(const char* id, ImVec2 at, float width, float height, float& share) {
                auto* draw = ImGui::GetWindowDrawList();
                const float alpha = ImGui::GetStyle().Alpha;
                const float padX = 5.0f;
                const float left = at.x + padX, right = (std::max)(left + 8.0f, at.x + width - padX);
                const float cy = std::round(at.y + height * 0.5f);
                ImGui::SetCursorScreenPos(at);
                ImGui::InvisibleButton(id, {width, height});
                const bool hovered = ImGui::IsItemHovered(), active = ImGui::IsItemActive();
                if (hovered || active) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (active) share = std::clamp((ImGui::GetMousePos().x - left) / (right - left), 0.0f, 1.0f);

                const float thumbX = std::round(left + (right - left) * share);
                const float trackHalfH = (hovered || active) ? 2.6f : 1.8f;
                draw->AddRectFilled({left, cy - trackHalfH}, {right, cy + trackHalfH}, UiColor::ScaleAlpha(Palette::Fill, alpha), trackHalfH);
                draw->AddRectFilled({left, cy - trackHalfH}, {thumbX, cy + trackHalfH}, UiColor::ScaleAlpha((hovered || active) ? Palette::AccentBright : Palette::Accent, alpha), trackHalfH);
                const float thumbR = active ? 6.0f : hovered ? 5.2f : 4.2f;
                draw->AddCircleFilled({thumbX, cy}, thumbR + 1.0f, UiColor::ScaleAlpha(Palette::WindowBg, alpha * 0.9f), 16);
                draw->AddCircleFilled({thumbX, cy}, thumbR, UiColor::ScaleAlpha(Palette::Text, alpha), 16);
                return active;
            }

#ifndef _WIN32
            void VolumeSlider(const char* id, ImVec2 at, float width, float height) {
                float volume = SoundPlayer::Volume();
                if (ShareSlider(id, at, width, height, volume)) SoundPlayer::SetVolume(volume);
                const float wheel = ImGui::GetIO().MouseWheel;
                if (ImGui::IsItemHovered() && wheel != 0.0f) SoundPlayer::SetVolume(SoundPlayer::Volume() + wheel * 0.05f);
                if (ImGui::IsItemHovered() || ImGui::IsItemActive()) UiWidgets::Tooltip(("Volume " + std::to_string(static_cast<int>(std::lround(SoundPlayer::Volume() * 100))) + "%").c_str());
            }

            void SpeakerGlyph(ImVec2 center, float size, bool muted) {
                auto* draw = ImGui::GetWindowDrawList();
                const ImU32 ink = UiColor::ScaleAlpha(Palette::TextMuted, ImGui::GetStyle().Alpha);
                const float h = size * 0.5f;
                const ImVec2 box(center.x - h * 0.9f, center.y);
                draw->AddRectFilled({box.x, center.y - h * 0.35f}, {box.x + h * 0.45f, center.y + h * 0.35f}, ink);
                draw->AddTriangleFilled({box.x + h * 0.3f, center.y}, {box.x + h * 1.05f, center.y - h * 0.8f}, {box.x + h * 1.05f, center.y + h * 0.8f}, ink);
                if (muted) return;
                draw->PathArcTo({box.x + h * 1.05f, center.y}, h * 0.55f, -0.9f, 0.9f, 8);
                draw->PathStroke(ink, 0, 1.5f);
                draw->PathArcTo({box.x + h * 1.05f, center.y}, h * 0.95f, -0.9f, 0.9f, 10);
                draw->PathStroke(ink, 0, 1.5f);
            }

            // The player page's bar over the picture's foot: play or pause, the clock, the seek bar with the match's
            // kills as in game, the speed and the volume.
            void PlayerBar(const Snapshot& s, const Fight& fight, std::span<const FightEvent> events, std::span<const Playback::Moment> moments, const FightPicture& picture, const ImRect& area) {
                const float font = ImGui::GetFontSize(), inset = std::round(font * 0.5f), pad = std::round(font * 0.6f), gap = std::round(font * 0.7f);
                const float height = TimelineFoot() - inset, width = area.GetWidth() - inset * 2;
                const ImVec2 at(area.Min.x + inset, area.Max.y - inset - height);
                floatingOverTimeline = ImRect(at, {at.x + width, at.y + height}).Contains(ImGui::GetIO().MousePos);
                PictureLabel(at, {width, height});
                constexpr float TextScale = 0.82f;
                const float textY = std::round(at.y + (height - ImGui::GetTextLineHeight() * TextScale) * 0.5f);
                const float buttonHeight = (std::min)(height - 8, std::round((std::max)(font * 1.45f, 22.0f)) - 4), buttonY = std::round(at.y + (height - buttonHeight) * 0.5f);
                const float playWidth = std::round(buttonHeight * 1.48f);

                float x = at.x + pad;
                if (TransportButton("##play", fightPlaying ? TransportIcon::Pause : TransportIcon::Play, {x, buttonY}, {playWidth, buttonHeight}, true, true, fightPlaying ? "Pause (Space)" : "Play (Space)")) TogglePlaying(fight);
                x += playWidth + gap;

                const auto [from, to] = FightWindow(fight);
                // Measured at the match's length, so the seek bar doesn't shift as the clock gains a digit.
                const float clockWidth = TextWidth(Duration(to) + " / " + Duration(to), true, TextScale) + 4.0f;
                TextAt({x, textY}, clockWidth, Duration(fightClock) + " / " + Duration(to), Palette::TextMuted, true, TextScale);
                x += clockWidth + gap;

                float right = at.x + width - pad;
                const float volumeWidth = std::round(font * 5.0f);
                right -= volumeWidth;
                VolumeSlider("##volume", {right, at.y + 3}, volumeWidth, height - 6);
                const float glyph = std::round(font * 0.9f);
                right -= glyph + 4.0f;
                SpeakerGlyph({right + glyph * 0.5f, std::round(at.y + height * 0.5f)}, glyph, SoundPlayer::Volume() <= 0.0f);
                right -= gap * 1.5f;

                const float speedWidth = TextWidth("0.25x", true, TextScale) + 4.0f;
                right -= speedWidth;
                CenterText(right, speedWidth, textY, SpeedText(fightSpeed), fightSpeed == 2 ? Palette::TextMuted : Palette::Text, true, TextScale);
                const float sliderWidth = std::round(font * 5.6f);
                right -= sliderWidth + gap * 0.4f;
                SpeedSlider("##speed", {right, at.y + 3}, sliderWidth, height - 6, true);
                right -= gap * 1.5f;

                const float trackLeft = std::round(x), trackWidth = right - trackLeft;
                if (trackWidth < font * 4) return;
                MarkedTrack(s, fight, events, moments, picture, trackLeft, trackWidth, at.y, height);
                if (ImGui::IsItemHovered() && !ImGui::IsItemActive()) {
                    const float share = std::clamp((ImGui::GetMousePos().x - trackLeft) / trackWidth, 0.0f, 1.0f);
                    UiWidgets::Tooltip(Duration(from + (to - from) * share).c_str());
                }
            }
#endif

            // Left out where it would run past `left`.
            void KeysOver(const ImRect& area, const char* keys, float left) {
                constexpr float TextScale = 0.78f;
                const float font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight() * TextScale, pad = std::round(font * 0.5f), inset = std::round(font * 0.5f);
                const float width = TextWidth(keys, false, TextScale) + 2, height = std::round(line + font * 0.4f);
                const ImVec2 at(std::round(area.Max.x - inset - width - pad * 2), std::round(area.Max.y - TimelineFoot() - font * 0.3f - height));
                if (at.x < left) return;
                PictureLabel(at, {width + pad * 2, height});
                TextAt({at.x + pad, std::round(at.y + (height - line) * 0.5f)}, width, keys, Palette::TextMuted, false, TextScale);
            }

            // Photo mode's field of view, over the timeline's left end. Returns its right edge.
            float LensOver(const ImRect& area) {
                constexpr float TextScale = 0.82f, Range = WidestFreeFieldOfView - NarrowestPhotoFieldOfView;
                const float font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight() * TextScale, pad = std::round(font * 0.6f), gap = std::round(font * 0.4f), inset = std::round(font * 0.5f);
                const float labelWidth = TextWidth("FOV", false, TextScale) + 2, sliderWidth = std::round(font * 9), valueWidth = TextWidth("120\xC2\xB0", true, TextScale) + 2;
                const ImVec2 size(pad * 2 + labelWidth + sliderWidth + valueWidth + gap * 2, std::round(font * 1.7f));
                const ImVec2 at(area.Min.x + inset, std::round(area.Max.y - TimelineFoot() - font * 0.3f - size.y));
                const float textY = std::round(at.y + (size.y - line) * 0.5f);
                PictureLabel(at, size);
                const bool free = !fightWatching;
                ImGui::BeginDisabled(!free);
                float x = at.x + pad;
                TextAt({x, textY}, labelWidth, "FOV", Palette::TextMuted, false, TextScale);
                x += labelWidth + gap;
                const float degrees = free ? photoFieldOfView : fightPicture.camera.fieldOfView;
                float share = std::clamp((degrees - NarrowestPhotoFieldOfView) / Range, 0.0f, 1.0f);
                if (ShareSlider("##photoFov", {x, at.y + 2}, sliderWidth, size.y - 4, share)) photoFieldOfView = std::round(NarrowestPhotoFieldOfView + share * Range);
                if (!free && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) UiWidgets::Tooltip("Press F to leave their eyes.");
                x += sliderWidth + gap;
                CenterText(x, valueWidth, textY, std::to_string(std::lround(degrees)) + "\xC2\xB0", Palette::Text, true, TextScale);
                ImGui::EndDisabled();
                if (ImGui::IsItemActive() || ImRect(at, {at.x + size.x, at.y + size.y}).Contains(ImGui::GetMousePos())) KeepPhotoControls();
                return at.x + size.x;
            }

            // The picture alone. The controls and the pointer go once left alone, so a screenshot has neither.
            void PhotoOver(const Snapshot& s, const Fight& fight, const std::vector<Fight>& fights, std::span<const FightEvent> events, const FightView::Frame& frame, ImVec2 rendered, const ImRect& area) {
                PlainPicture(frame.texture, rendered, area.Min, area.GetSize(), 0);
                const float controls = UpdatePhotoControls();
                if (controls <= 0) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_None);
                    return;
                }
                ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * controls);
                TimelineOver(s, fight, fights, events, FightMoments(s, fight), fightPicture, area);
                if (floatingOverTimeline) KeepPhotoControls();
                const float lensRight = LensOver(area);
                if (!fightPicture.watching) KeysOver(area, "Drag to look  /  WASD, Q/E to fly  /  Shift faster, Ctrl slower  /  Scroll to zoom  /  P or Esc to leave", lensRight);
                LoadingOverPicture(area.Min, area.GetSize(), frame);
                ImGui::PopStyleVar();
            }

            bool CanWatch(const Snapshot& s, const Fight& fight, const Player& player) {
                return !HiddenWhileFightRuns(s, fight, player) && EyesAt(FightTracks(s, fight), player, fightClock).has_value();
            }

            bool PickableInView(const Snapshot& s, const Fight& fight, const FightPicture& picture, int id) {
                const Player* player = PlayerById(s, id);
                if (!player || !CanWatch(s, fight, *player)) return false;
                const Player* viewer = PlayerById(s, picture.watching);
                const int viewersTeam = viewer ? viewer->team : LocalTeam(s);
                if (viewersTeam < 0 || player->team == viewersTeam || enemiesThroughWalls.load(std::memory_order_relaxed)) return true;
                const FightBar* bar = BarOfPlayer(picture.bars, id);
                return bar ? bar->shown > 0.5f : FightView::CanBeSeen(id);
            }

            void MarkBodies(const Snapshot& s, const Fight& fight, ImVec2 rendered, const ImRect& area) {
                constexpr double BelowMiddle = 70, OverEyes = 20, Radius = 40;
                const Position eye = FightView::EyeOf(fightPicture.camera);
                std::vector<std::pair<double, FightMark>> bodies;
                for (const auto& [id, walker] : fightPicture.walkers) {
                    if (!PickableInView(s, fight, fightPicture, id)) continue;
                    const double dx = walker.at.x - eye.x, dy = walker.at.y - eye.y, flat = std::hypot(dx, dy);
                    const double distance = std::hypot(flat, walker.at.z - eye.z);
                    // Someone standing on the eye can't be told from the view itself.
                    if (distance < Radius * 2) continue;
                    const double alongX = flat > 1 ? dx / flat : 1, alongY = flat > 1 ? dy / flat : 0;
                    // A body partly behind the eye would stretch its box across the view, so only whole ones count.
                    ImRect box(ImVec2(FLT_MAX, FLT_MAX), ImVec2(-FLT_MAX, -FLT_MAX));
                    bool inFront = true;
                    for (const double z : {walker.at.z - BelowMiddle, walker.at.z + EyeHeight(KnownPlayer(s, id)) + OverEyes})
                        for (const auto& [sideX, sideY] : {std::pair(alongX, alongY), std::pair(-alongX, -alongY), std::pair(-alongY, alongX), std::pair(alongY, -alongX)}) {
                            const auto spot = OnPicture(fightPicture.camera, rendered, area.Min, area.GetSize(), {walker.at.x + sideX * Radius, walker.at.y + sideY * Radius, z});
                            inFront = inFront && spot.has_value();
                            if (spot) box.Add(*spot);
                        }
                    if (inFront) bodies.push_back({distance, {box, id}});
                }

                std::sort(bodies.begin(), bodies.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
                for (const auto& [distance, body] : bodies)
                    fightMarks.push_back(body);
            }

            void FloatingFightView(const Snapshot& s, const Fight& fight, const std::vector<Fight>& fights, std::span<const FightEvent> events, std::span<const FightEvent> allEvents, const FightView::Frame& frame, ImVec2 rendered, float presence, const ImRect& area) {
                const auto& io = ImGui::GetIO();
                const ImVec2 display = io.DisplaySize;
                ImGui::SetNextWindowPos({0, 0});
                ImGui::SetNextWindowSize(display);
                ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * presence);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
                ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
                constexpr ImGuiWindowFlags Flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing;
                fightPointedAt = 0;
                floatingOverTimeline = false;
                fightCards.clear();
                if (ImGui::Begin("##fightFloating", nullptr, Flags)) {
                    ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
                    floatingTakesClicksId = ImGui::GetID("##takesClicks");
                    ImGui::SetNextItemAllowOverlap();
                    const bool releasedCanvas = ImGui::InvisibleButton("##takesClicks", display, ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);
                    const ImVec2 mouse = io.MousePos;
                    if ((ImGui::IsItemClicked(ImGuiMouseButton_Left) || ImGui::IsItemClicked(ImGuiMouseButton_Right)) && !area.Contains(mouse)) {
                        LeaveFullscreen();
                    }
                    // The player page and photo mode fill the whole screen, square to its edges.
                    const bool rimmed = !playerOnly && !photoMode;
                    const float rounding = rimmed ? Metrics::WindowRounding : 0.0f;
                    if (frame.status != FightView::Status::Ready) {
                        ImGui::GetWindowDrawList()->AddRectFilled(area.Min, area.Max, UiColor::ScaleAlpha(Palette::WindowBg, ImGui::GetStyle().Alpha), rounding);
                        if (rimmed) ImmersiveRim(area);
                        LoadingWithNoPicture(area.Min, area.GetSize(), frame);
                        ImGui::End();
                        ImGui::PopStyleVar(3);
                        return;
                    }
                    if (photoMode) {
                        PhotoOver(s, fight, fights, allEvents, frame, rendered, area);
                        ImGui::End();
                        ImGui::PopStyleVar(3);
                        return;
                    }
                    const bool overView = area.Contains(mouse) && mouse.y < area.Max.y - TimelineFoot();
                    MarkBodies(s, fight, rendered, area);
                    ShowFightPicture(s, events, frame.texture, rendered, area.Min, area.GetSize(), rounding, false, TimelineFoot(), true);
                    if (rimmed) ImmersiveRim(area);
                    const bool intro = PlayIntroShows();
                    if (intro) PlayIntroOver(s, area, frame.models, rendered);
                    const float topFoot = intro ? area.Min.y : TopOver(s, fightPicture, area, true).second;
                    const float teamsFoot = intro ? area.Min.y : (std::max)(topFoot, KillFeedOver(s, fightPicture, area));
#ifndef _WIN32
                    if (playerOnly) PlayerBar(s, fight, allEvents, FightMoments(s, fight), fightPicture, area);
#endif
                    if (!playerOnly) TimelineOver(s, fight, fights, allEvents, FightMoments(s, fight), fightPicture, area);
                    // Fading out, the keys no longer do anything.
                    if (!playerOnly && Flying() && !fightPicture.watching && !fightPicture.heardThrough && !intro) KeysOver(area, "Hold Left or Right click + drag to look  /  WASD, Q/E to fly  /  Shift boost  /  Click a player for POV  /  P for photo mode  /  Esc to close", area.Min.x);
                    LoadingOverPicture({area.Min.x, teamsFoot}, {area.GetWidth(), area.Max.y - teamsFoot}, frame);
                    FrameRateLabel({area.Min.x, topFoot});
                    const bool pointing = overView && !floatingOverTimeline;
                    const auto card = std::find_if(fightCards.begin(), fightCards.end(), [&](const FightMark& each) { return each.box.Contains(mouse); });
                    const bool onCard = pointing && card != fightCards.end();
                    const int pointed = onCard ? card->player : pointing ? FightMarkAt(mouse) : 0;
                    if (pointed && (onCard ? CanWatch(s, fight, KnownPlayer(s, pointed)) : PickableInView(s, fight, fightPicture, pointed))) {
                        fightPointedAt = pointed;
                        const Player& player = KnownPlayer(s, pointed);
                        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                        PlayerTooltip(s, player, true);
                        constexpr float ClickSlop = 16.0f;
                        if (releasedCanvas && ImGui::IsMouseReleased(ImGuiMouseButton_Left) && flyDrag.travel < 6.0f && io.MouseDragMaxDistanceSqr[ImGuiMouseButton_Left] < ClickSlop) {
                            WatchPlayer(s, fight, pointed);
                        }
                    }
                    if (!io.MouseDown[ImGuiMouseButton_Left] && !io.MouseDown[ImGuiMouseButton_Right]) flyDrag.travel = 0.0f;
                }
                ImGui::End();
                ImGui::PopStyleVar(3);
            }

        } // namespace

        SoundPlayer::Listener ListenerOf(const FightView::Camera& camera) {
            SoundPlayer::Listener listener;
            listener.eye = FightView::EyeOf(camera);
            Position forward;
            if (camera.firstPerson) {
                const double flat = std::cos(camera.pitch);
                forward = {flat * std::cos(camera.yaw), flat * std::sin(camera.yaw), std::sin(camera.pitch)};
            } else {
                forward = {camera.target.x - listener.eye.x, camera.target.y - listener.eye.y, camera.target.z - listener.eye.z};
            }

            const double length = std::hypot(forward.x, forward.y, forward.z);
            if (length <= 0) return listener;
            forward = {forward.x / length, forward.y / length, forward.z / length};
            Position up{-forward.z * forward.x, -forward.z * forward.y, 1 - forward.z * forward.z};
            const double upLength = std::hypot(up.x, up.y, up.z);
            if (upLength <= 1e-6) return listener;
            listener.forward = forward;
            listener.up = {up.x / upLength, up.y / upLength, up.z / upLength};
            return listener;
        }

        SoundPlayer::Listener ListenerOf(const FightPicture& picture) {
            return ListenerOf(picture.heardThrough ? picture.ears : picture.camera);
        }

        namespace {
            std::uint8_t StreamSlotOf(const Snapshot& s, int player) {
                const int slot = SlotOfPlayer(s, player);
                return slot >= 0 ? static_cast<std::uint8_t>(slot) : NoStreamPlayer;
            }

        } // namespace

        SoundPlayer::Hearing EyesHearing(const Snapshot& s, const FightPicture& picture) {
            SoundPlayer::Hearing hearing;
            hearing.eyes = StreamSlotOf(s, picture.heardThrough ? picture.heardThrough : picture.watching);
            if (const Player* local = LocalPlayer(s)) hearing.recorder = StreamSlotOf(s, local->id);
            return hearing;
        }

        namespace {
            SoundPlayer::Hearing FightHearing(const Snapshot& s, const Fight& fight, const FightPicture& picture) {
                SoundPlayer::Hearing hearing = EyesHearing(s, picture);
                if (!s.streams || !FightStillRunning(s, fight) || LocalTeam(s) < 0) return hearing;
                hearing.players = 0;
                hearing.unattributed = false;
                const auto ids = s.streams->PlayerIds();
                for (std::size_t slot = 0; slot < ids.size(); ++slot)
                    if (const Player* player = PlayerById(s, ids[slot]); player && !HiddenWhileFightRuns(s, fight, *player)) hearing.players |= 1u << slot;
                return hearing;
            }

            void FightMap3D(const Snapshot& s, const Fight& fight, const std::vector<Fight>& fights, const std::vector<FightEvent>& events, ImVec2 at, ImVec2 size) {
                auto* draw = ImGui::GetWindowDrawList();
                const float alpha = ImGui::GetStyle().Alpha;
                draw->AddRectFilled(at, {at.x + size.x, at.y + size.y}, UiColor::ScaleAlpha(Palette::WindowBg, alpha), Metrics::ControlRounding);
                fightViewDrawnAt = Platform::TickMs();
                // This view draws into the texture the killcam's picture is.
                KillcamLayer::Hide();
                const std::pair<std::int64_t, double> aimedAt{s.finishedAt, fight.whole ? -1.0 : fight.start};
                const bool newFight = fightCameraFor != aimedAt;
                if (newFight) {
                    fightCameraFor = aimedAt;
                    AimCameraAtFight(s, fight, events, size.x / (std::max)(size.y, 1.0f));
                }
                const ImVec2 cardPixels(std::floor(size.x), std::floor(size.y));
                // The mouse goes first, so the picture and its markers in this frame both show it.
                MoveFightCamera(s, fight, at, cardPixels, fightPictureShows);
                CheckWatching(s, fight);
                // One picture serves both rectangles, at the floating size from the first frame of the
                // fade in to the last of the fade out, so its targets change once each way.
                const float floating = UpdateFloating();
                const ImRect floatingArea = photoMode ? ImRect({0, 0}, ImGui::GetIO().DisplaySize) : FloatingRect(ImGui::GetCurrentWindow()->RootWindow->Rect());
                const ImVec2 pixels = floating > 0 ? floatingArea.GetSize() : cardPixels;
                FightProbe::NoteFloating(floating > 0);
                // Starting or stopping watching doesn't wait, so the view and the player's own capsule,
                // icon and name change together in the frame of the click or key.
                const bool intro = PlayIntroStep(s, fight);
                const int pictureEyes = fightPicture.heardThrough ? fightPicture.heardThrough : fightPicture.watching;
                if (!intro && (newFight || pictureEyes != fightWatching || FightView::NewPictureDue())) {
                    TakeFightPicture(s, fight, events);
                } else {
                    ++FightProbe::Current().counts.held;
                }

                // The player under the free pointer stands out in a lighter colour, outline and ring included.
                std::vector<FightView::Actor> litActors;
                std::span<const FightView::Actor> actors = fightPicture.actors;
                if (fightPointedAt && PointerFree()) {
                    constexpr float Lighter = 0.55f;
                    litActors = fightPicture.actors;
                    for (auto& actor : litActors)
                        if (actor.player == fightPointedAt) actor.color = UiColor::Lerp(actor.color, IM_COL32_WHITE, Lighter);
                    actors = litActors;
                }
                auto frame = DrawFightView(s, fightPicture, pixels, actors);
                // Once the map is asked for, which goes ahead by itself: the match's champions and what goes with them at once,
                // as the tool reads them while the map is built, and then the HUD's art, which only eyes show. With the picture
                // up, the picture asks for these itself.
                if (frame.status == FightView::Status::Ready || frame.loadedOpacity > 0) {
                    if (!fightPictureShows) PreloadMatch(s, fight, FightView::EyeOf(fightPicture.camera), fightClock, !fight.showsEveryone);
                    RequestHudArt(s, fightClock);
                }
                frame.loaded = EasedLoaded(frame.loaded);
                fightPictureShows = frame.status == FightView::Status::Ready;
#ifndef _WIN32
                playerLoaded = fightPictureShows && frame.loadedOpacity <= 0;
#endif
                if (s.streams) {
                    const auto speed = static_cast<float>(PlaybackSpeeds[static_cast<std::size_t>(fightSpeed)]);
                    const bool sounds = fightPlaying && fightPictureShows;
                    // A finished match's banks are loaded again.
                    SoundPlayer::Play(*s.streams, s.streams.get(), fightClock, sounds, ListenerOf(fightPicture), FightHearing(s, fight, fightPicture), !s.active);
                    const bool introVoice = intro && PlayIntroVoice(s);
                    // The recording's sounds play in place of the game's, as in the killcam. One recorded without sound leaves the game's on.
                    if ((sounds && SoundPlayer::Volume() > 0 && !s.streams->Sounds().View().empty()) || introVoice) {
                        SoundPlayer::SetGameLevel(0);
                        if (sounds) SoundPlayer::SetOutputRate(speed);
                    }
                }
                if (frame.status == FightView::Status::Failed) {
                    CenterText(at.x, size.x, at.y + (size.y - ImGui::GetTextLineHeight()) * 0.5f, frame.error, Palette::TextMuted);
                    return;
                }
                if (!fightPictureShows) {
                    LoadingWithNoPicture(at, size, frame);
                    if (floating > 0) FloatingFightView(s, fight, fights, {}, events, frame, pixels, floating, floatingArea);
                    return;
                }
                fightMarks.clear();
                const auto marked = MarkedEvents(fight, events, fightPicture.clock);
                ShowFightPicture(s, marked, frame.texture, pixels, at, cardPixels, Metrics::ControlRounding, floating <= 0);
                LoadingOverPicture(at, cardPixels, frame);
                FrameRateLabel(at);
                if (floating > 0) FloatingFightView(s, fight, fights, marked, events, frame, pixels, floating, floatingArea);
            }

            void FightFeed(const Snapshot& s, std::span<const FightEvent> events, double from, ImVec2 size, bool follow) {
                std::vector<const FightEvent*> shown;
                shown.reserve(events.size());
                for (const auto& event : events) {
                    if (feedFilter == 1 && event.kind != FightEventKind::Kill) continue;
                    if (feedFilter == 2 && event.kind != FightEventKind::Ultimate) continue;
                    shown.push_back(&event);
                }
                if (shown.empty()) {
                    ImGui::Spacing();
                    UiWidgets::Notice(UiWidgets::Tone::Neutral, "No matching events", feedFilter == 1 ? "No kills recorded yet." : feedFilter == 2 ? "No ultimates recorded yet." : "Events appear once the match unfolds.");
                    return;
                }
                const float font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight(), rowHeight = LineIcon() + 8;
                const bool overflow = static_cast<float>(shown.size()) * rowHeight > size.y;
                const float width = overflow ? size.x - ScrollGutter() : size.x, timeWidth = font * 2.9f, arrow = font * 1.1f, cell = (width - timeWidth - arrow - 8) * 0.5f;
                UiWidgets::PrepareSmoothScroll("feed");
                ImGui::BeginChild("feed", size, 0, ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
                UiWidgets::FinishSmoothScroll();
                if (follow) {
                    static std::ptrdiff_t followed = -1;
                    static int followedFilter = -1;
                    const auto latest = std::upper_bound(shown.begin(), shown.end(), fightClock, [](double at, const FightEvent* event) { return at < event->at; }) - shown.begin() - 1;
                    const float rowTop = static_cast<float>(latest) * rowHeight, scrolled = ImGui::GetScrollY();
                    if ((latest != followed || followedFilter != feedFilter) && (rowTop < scrolled || rowTop + rowHeight > scrolled + size.y)) ImGui::SetScrollY((std::max)(0.0f, rowTop - size.y * 0.5f));
                    followed = latest;
                    followedFilter = feedFilter;
                }
                auto* draw = ImGui::GetWindowDrawList();
                const float alpha = ImGui::GetStyle().Alpha;
                const auto& io = ImGui::GetIO();
                const bool childHovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
                ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {ImGui::GetStyle().ItemSpacing.x, 0});
                ImGuiListClipper rows;
                rows.Begin(static_cast<int>(shown.size()), rowHeight);
                while (rows.Step()) {
                    for (int i = rows.DisplayStart; i < rows.DisplayEnd; ++i) {
                        const auto& event = *shown[i];
                        const auto at = ImGui::GetCursorScreenPos();
                        const bool passed = event.at <= fightClock;
                        constexpr double LitSeconds = 1.5;
                        const bool recent = passed && fightClock - event.at < LitSeconds;
                        const bool hovered = childHovered && io.MousePos.x >= at.x && io.MousePos.x < at.x + width && io.MousePos.y >= at.y && io.MousePos.y < at.y + rowHeight;
                        const auto* player = PlayerById(s, event.player);
                        const auto* victim = event.kind == FightEventKind::Kill ? PlayerById(s, event.victim) : nullptr;
                        if (recent) {
                            const ImU32 tint = event.kind == FightEventKind::Ultimate ? PotgGold : (event.kind == FightEventKind::Kill && player) ? TeamColor(s, *player) : Palette::Raised;
                            draw->AddRectFilled(at, {at.x + width, at.y + rowHeight}, UiColor::ScaleAlpha(UiColor::Lerp(Palette::BoxBg, tint, 0.16f), alpha), Metrics::ControlRounding);
                        } else if (hovered) {
                            draw->AddRectFilled(at, {at.x + width, at.y + rowHeight}, UiColor::ScaleAlpha(Palette::BoxHover, alpha), Metrics::ControlRounding);
                        }
                        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha * (passed ? 1.0f : 0.42f));
                        const float textY = at.y + (rowHeight - line * 0.85f) * 0.5f;
                        TextAt({at.x + 6, textY}, timeWidth - 6, Duration(event.at), recent ? Palette::Text : Palette::TextMuted, recent, 0.85f);
                        const float firstX = at.x + timeWidth;
                        if (event.kind == FightEventKind::Kill) {
                            if (player) PlayerCell(s, *player, {firstX, at.y}, cell - 4, rowHeight);
                            const float cx = firstX + cell + arrow * 0.5f, cy = at.y + rowHeight * 0.5f, tri = font * 0.22f;
                            const ImU32 arrowColor = player ? TeamColor(s, *player) : Palette::TextMuted;
                            draw->AddTriangleFilled({cx - tri, cy - tri * 1.15f}, {cx + tri * 1.1f, cy}, {cx - tri, cy + tri * 1.15f}, UiColor::ScaleAlpha(arrowColor, ImGui::GetStyle().Alpha));
                            if (victim) PlayerCell(s, *victim, {firstX + cell + arrow, at.y}, cell - 4, rowHeight);
                        } else {
                            const char* tag = event.kind == FightEventKind::Ultimate ? "Ultimate" : "Respawn";
                            const float pillW = PillWidth(tag, event.kind == FightEventKind::Ultimate, 0.78f);
                            const float pillH = PillHeight(0.78f);
                            const float nameW = (std::max)(0.0f, width - timeWidth - pillW - 14);
                            if (player) PlayerCell(s, *player, {firstX, at.y}, nameW, rowHeight);
                            const ImVec2 pillAt(at.x + width - pillW - 6, at.y + (rowHeight - pillH) * 0.5f);
                            if (event.kind == FightEventKind::Ultimate)
                                DrawPill(pillAt, tag, PotgGold, PotgGold, 0.16f, true, 0.78f);
                            else
                                DrawPill(pillAt, tag, Palette::TextMuted, Palette::Raised, 0.35f, false, 0.78f);
                        }
                        ImGui::PopStyleVar();
                        ImGui::SetCursorScreenPos(at);
                        ImGui::PushID(i);
                        if (ImGui::InvisibleButton("##jump", {width, rowHeight})) {
                            constexpr double JumpLeadIn = 1.5;
                            fightClock = (std::max)(from, event.at - JumpLeadIn);
                            UiFeedback::Play(UiFeedback::Sound::Click);
                        }
                        if (ImGui::IsItemHovered()) {
                            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                            UiWidgets::Tooltip(("Click to jump to " + Duration(event.at)).c_str());
                        }
                        ImGui::PopID();
                    }
                }
                ImGui::PopStyleVar();
                UiWidgets::ScrollAffordance(0.0f, Palette::BoxBg);
                ImGui::EndChild();
            }

            void LeaveEyes() {
                if (fightWatching && fightPicture.watching == fightWatching && fightPicture.camera.firstPerson) {
                    // Near enough that dragging in the card afterwards turns about what the eyes were looking at.
                    constexpr float HalfTurn = 3.14159265f, SteepestPitch = 1.5f, Ahead = 800;
                    const FightView::Camera eyes = fightPicture.camera;
                    const float distance = Ahead;
                    fightCamera = {};
                    fightCamera.distance = distance;
                    fightCamera.yaw = eyes.yaw + HalfTurn;
                    fightCamera.pitch = std::clamp(-eyes.pitch, -SteepestPitch, SteepestPitch);
                    const double flat = std::cos(fightCamera.pitch);
                    fightCamera.target = {eyes.target.x - distance * flat * std::cos(fightCamera.yaw), eyes.target.y - distance * flat * std::sin(fightCamera.yaw), eyes.target.z - distance * std::sin(fightCamera.pitch)};
                }
                fightWatching = 0;
            }

            void SpectatorKeys(const Snapshot& s, const Fight& fight, const std::vector<Fight>& fights) {
                if (ImGui::GetIO().WantTextInput || ImGui::GetTopMostPopupModal()) return;
                const auto pressed = [](ImGuiKey key) { return ImGui::IsKeyPressed(key, false); };
                if (pressed(ImGuiKey_Minus) || pressed(ImGuiKey_KeypadSubtract)) StepSpeed(-1);
                if (pressed(ImGuiKey_Equal) || pressed(ImGuiKey_KeypadAdd)) StepSpeed(1);
                if (pressed(ImGuiKey_LeftArrow) || pressed(ImGuiKey_RightArrow)) Skip(s, fight, fights, pressed(ImGuiKey_RightArrow));
                if ((pressed(ImGuiKey_I) || pressed(ImGuiKey_O)) && ClipExport::Offered() && !ClipExport::Unavailable(s)) {
                    if (pressed(ImGuiKey_I))
                        ClipExport::MarkStart(s, fightClock);
                    else
                        ClipExport::MarkEnd(s, fightClock);
                }
                // Any flying key leaves the eyes, alive or dead, and flies on in the same frame, in the small view too while
                // it takes the keys.
                constexpr std::array<ImGuiKey, 7> LeaveKeys{ImGuiKey_F, ImGuiKey_W, ImGuiKey_A, ImGuiKey_S, ImGuiKey_D, ImGuiKey_Q, ImGuiKey_E};
                const auto leaving = [&] { return fightWatching && std::any_of(LeaveKeys.begin(), LeaveKeys.end(), pressed); };
                if (!Flying()) {
                    if (PreviewCaptureActive() && leaving()) LeaveEyes();
                    return;
                }
                const auto rows = TeamRows(s);
                const auto watch = [&](const Player& player) {
                    if (player.id != fightWatching && CanWatch(s, fight, player)) WatchPlayer(s, fight, player.id);
                };

                constexpr std::array<ImGuiKey, 10> Digits{ImGuiKey_1, ImGuiKey_2, ImGuiKey_3, ImGuiKey_4, ImGuiKey_5, ImGuiKey_6, ImGuiKey_7, ImGuiKey_8, ImGuiKey_9, ImGuiKey_0};
                constexpr std::size_t KeysPerSide = 5;
                for (std::size_t index = 0; index < Digits.size(); ++index) {
                    const auto& row = rows[index / KeysPerSide];
                    if (pressed(Digits[index]) && index % KeysPerSide < row.size()) watch(*row[index % KeysPerSide]);
                }
                if (leaving()) LeaveEyes();
                if (!playerOnly && !PlayIntroRuns() && pressed(ImGuiKey_P)) TogglePhotoMode();
            }

            std::optional<Fight> ResolveFight(const Snapshot& s) {
                if (ShowsWholeMatch(s)) return WholeMatch(s);
                return std::nullopt;
            }

            std::vector<double> ReplayJumps(const Snapshot& s, const std::vector<Fight>& fights) {
                std::vector<double> jumps;
                for (const auto& fight : fights)
                    jumps.push_back(fight.start);
                const auto& plays = PlayRows(s);
                for (const auto& row : plays)
                    if (PlayListed(s, row)) jumps.push_back(row.play.start);
                std::sort(jumps.begin(), jumps.end());
                return jumps;
            }

            void StepReplay(const Snapshot& s, const std::vector<Fight>& fights, bool ahead) {
                const auto jumps = ReplayJumps(s, fights);
                if (jumps.empty()) return;
                UiFeedback::Play(UiFeedback::Sound::Click);
                if (ahead) {
                    for (const double at : jumps)
                        if (at > fightClock + 0.5) {
                            fightClock = at;
                            return;
                        }
                    fightClock = jumps.front();
                } else {
                    for (auto it = jumps.rbegin(); it != jumps.rend(); ++it)
                        if (*it < fightClock - 0.5) {
                            fightClock = *it;
                            return;
                        }
                    fightClock = jumps.back();
                }
            }

            void ScrubTimeline(double time) {
                fightClock = time;
            }

            void TimelineCard(const Snapshot& s, const std::vector<Fight>& fights, const std::optional<Fight>& fight, ImVec2 size) {
                if (!UiWidgets::BeginCard("timeline", size, 0, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
                    UiWidgets::EndCard();
                    return;
                }
                const auto cardAvail = ImGui::GetContentRegionAvail();
                const float inner = cardAvail.x, font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight(), frame = ImGui::GetFrameHeight(), gap = ImGui::GetStyle().ItemSpacing.x;
                const bool hasFlow = s.timeline.size() >= 2 && s.timelineTeams[1] >= 0;
                auto* draw = ImGui::GetWindowDrawList();
                const float alpha = ImGui::GetStyle().Alpha;
                const double end = (std::max)(s.seconds, s.timeline.empty() ? 0.0 : s.timeline.back().at);

                // Header: title + flow toggle on left; score + clock on right.
                const auto top = ImGui::GetCursorScreenPos();
                float cursorX = top.x;
                const float titleWidth = TextWidth("Match flow", true) + 2;
                TextAt({cursorX, top.y + (frame - line) * 0.5f}, titleWidth, "Match flow", Palette::Text, true);
                cursorX += titleWidth + gap;

                const char* metrics[] = {"Damage lead", "Kill lead"};
                const float metricWidth = (std::min)(font * 12.2f, (std::max)(font * 8.5f, inner * 0.19f));
                ImGui::SetCursorScreenPos({cursorX, top.y});
                ImGui::BeginDisabled(!hasFlow);
                UiWidgets::Segmented("flowMetric", metrics, 2, &flowMetric, metricWidth, frame);
                ImGui::EndDisabled();
                cursorX += metricWidth + gap * 1.25f;

                // The clock lives in the player's bar above; this header only keeps the score.
                float rightX = top.x + inner;
                if (fight) {
                    const std::string scoreStr = std::to_string(fight->kills[0]) + " : " + std::to_string(fight->kills[1]);
                    const float scoreW = TextWidth(scoreStr, true, 1.0f) + 2;
                    const float scoreBlockW = 10 + scoreW + 10 + 16;
                    if (rightX - scoreBlockW > cursorX) {
                        float sx = rightX - scoreBlockW + 8;
                        const float cy = top.y + frame * 0.5f;
                        draw->AddCircleFilled({sx + 4, cy}, 4, UiColor::ScaleAlpha(AllyColor, alpha));
                        sx += 12;
                        CenterText(sx, scoreW + 4, top.y + (frame - line) * 0.5f, scoreStr, Palette::Text, true, 1.0f);
                        sx += scoreW + 8;
                        draw->AddCircleFilled({sx + 4, cy}, 4, UiColor::ScaleAlpha(EnemyColor, alpha));
                        rightX -= scoreBlockW + gap * 1.4f;
                    }
                }

                // Plot and time axis strictly fit inside remaining card height with zero overflow.
                const ImVec2 body(top.x, top.y + frame + gap * 0.7f);
                const float axisGap = gap * 0.45f, axisHeight = line * 0.82f;
                const float belowPlot = axisGap + axisHeight + 2.0f;
                const float remaining = cardAvail.y - (body.y - top.y);
                const float plotHeight = (std::max)(font * 2.0f, remaining - belowPlot);
                const float axisY = body.y + plotHeight + axisGap;

                const int firstTeam = Sides(s).first;
                const int firstSide = s.timelineTeams[1] == firstTeam ? 1 : 0;
                const auto lead = [&](const TimelinePoint& point) {
                    const auto& values = flowMetric == 0 ? point.damage : point.kills;
                    return static_cast<double>(values[firstSide] - values[1 - firstSide]);
                };

                double range = 1;
                for (const auto& point : s.timeline)
                    range = (std::max)(range, std::abs(lead(point)));
                const float axisWidth = font * 3.1f, x0 = body.x + axisWidth, plotWidth = (std::max)(1.0f, inner - axisWidth), centerY = body.y + plotHeight * 0.5f;
                const auto timeX = [&](double seconds) { return x0 + plotWidth * static_cast<float>(end > 0 ? std::clamp(seconds / end, 0.0, 1.0) : 0.0); };
                const auto valueY = [&](double value) { return std::clamp(centerY - (plotHeight * 0.5f - 4) * static_cast<float>(value / range), body.y + 3.0f, body.y + plotHeight - 3.0f); };
                const ImVec2 plotMin(x0, body.y), plotMax(x0 + plotWidth, body.y + plotHeight);

                draw->AddRectFilled(plotMin, plotMax, UiColor::ScaleAlpha(Palette::WindowBg, alpha), Metrics::ControlRounding);
                draw->PushClipRect(plotMin, plotMax, true);

                // Scored push/round bands behind the curve.
                double bandStart = 0;
                for (const auto& point : s.points) {
                    const bool mine = point.team == firstTeam;
                    draw->AddRectFilled({timeX(bandStart), body.y}, {timeX(point.at) - 2, body.y + plotHeight}, UiColor::ScaleAlpha(mine ? AllyColor : EnemyColor, alpha * 0.09f));
                    bandStart = point.at;
                }
                if (fight) {
                    int round = 1;
                    for (const auto& moment : FightMoments(s, *fight)) {
                        if (moment.kind != Playback::MomentKind::RoundStart && moment.kind != Playback::MomentKind::PushStart) continue;
                        const float mx = timeX(moment.at);
                        draw->AddLine({mx, body.y}, {mx, body.y + plotHeight}, UiColor::ScaleAlpha(Palette::Divider, alpha));
                        if (moment.kind == Playback::MomentKind::RoundStart) {
                            const std::string tag = "R" + std::to_string(++round);
                            TextAt({mx + 4, body.y + 2}, font * 2, tag, Palette::TextFaint, true, 0.72f);
                        }
                    }
                }
                draw->AddLine({x0, centerY}, {x0 + plotWidth, centerY}, UiColor::ScaleAlpha(Palette::Raised, alpha));

                const float clockX = fight ? timeX(fightClock) : x0;
                if (hasFlow) {
                    std::vector<ImVec2> curve;
                    curve.reserve(s.timeline.size());
                    for (const auto& point : s.timeline)
                        curve.push_back({timeX(point.at), valueY(lead(point))});
                    for (std::size_t i = 1; i < curve.size(); ++i) {
                        const ImVec2 p0 = curve[i - 1], p1 = curve[i];
                        const bool played = !fight || (p0.x + p1.x) * 0.5f <= clockX;
                        const float fillA = alpha * (played ? 0.24f : 0.08f);
                        const ImU32 allyFill = UiColor::ScaleAlpha(AllyColor, fillA);
                        const ImU32 enemyFill = UiColor::ScaleAlpha(EnemyColor, fillA);
                        const bool p0Ally = p0.y <= centerY, p1Ally = p1.y <= centerY;
                        if (p0Ally && p1Ally) {
                            draw->AddQuadFilled({p0.x, centerY}, p0, p1, {p1.x, centerY}, allyFill);
                        } else if (!p0Ally && !p1Ally) {
                            draw->AddQuadFilled({p0.x, centerY}, p0, p1, {p1.x, centerY}, enemyFill);
                        } else {
                            const float t = (centerY - p0.y) / (p1.y - p0.y);
                            const ImVec2 mid(p0.x + (p1.x - p0.x) * t, centerY);
                            draw->AddTriangleFilled({p0.x, centerY}, p0, mid, p0Ally ? allyFill : enemyFill);
                            draw->AddTriangleFilled(mid, p1, {p1.x, centerY}, p1Ally ? allyFill : enemyFill);
                        }
                    }
                    draw->AddPolyline(curve.data(), static_cast<int>(curve.size()), UiColor::ScaleAlpha(Palette::Text, alpha * 0.92f), ImDrawFlags_None, 2.0f);
                }

                // Wipes as subtle vertical lines, ultimates as foot ticks.
                for (const auto& each : fights) {
                    if (!Wipe(each)) continue;
                    const float x = timeX(each.start);
                    draw->AddLine({x, body.y}, {x, body.y + plotHeight}, UiColor::ScaleAlpha(each.Winner() == 0 ? AllyColor : EnemyColor, alpha * 0.6f));
                }
                for (const auto& use : s.ultimates) {
                    const auto player = s.players.find(use.player);
                    if (player == s.players.end()) continue;
                    if (!fights.empty() && use.at >= fights.back().start - UltimatesLeadIn && HiddenWhileFightRuns(s, fights.back(), player->second)) continue;
                    const float x = timeX(use.at);
                    draw->AddRectFilled({x - 1.5f, body.y + plotHeight - 7}, {x + 1.5f, body.y + plotHeight}, UiColor::ScaleAlpha(TeamColor(s, player->second), alpha * 0.85f), 1);
                }

                // A live replay runs behind the match: the stretch it can't reach yet is greyed out.
                const float liveEdgeX = fight && fight->liveDelay > 0 ? timeX(fight->end) : plotMax.x;
                if (liveEdgeX < plotMax.x) {
                    draw->AddRectFilled({liveEdgeX, body.y}, plotMax, UiColor::ScaleAlpha(Palette::Raised, alpha * 0.85f));
                    draw->AddLine({liveEdgeX, body.y}, {liveEdgeX, body.y + plotHeight}, UiColor::ScaleAlpha(Palette::Rim, alpha));
                }
                if (fight) {
                    draw->AddRectFilled({x0, body.y}, {clockX, body.y + plotHeight}, UiColor::ScaleAlpha(Palette::Text, alpha * 0.04f));
                    ClipMarksOver(ClipExport::Marked(s), timeX, body.y, body.y + plotHeight);
                    draw->AddLine({clockX, body.y}, {clockX, body.y + plotHeight}, UiColor::ScaleAlpha(Palette::AccentBright, alpha), 2.0f);
                }
                draw->PopClipRect();
                draw->AddRect(plotMin, plotMax, UiColor::ScaleAlpha(Palette::Rim, alpha), Metrics::ControlRounding);
                if (fight) draw->AddRectFilled({clockX - 5, body.y - 3}, {clockX + 5, body.y + 5}, UiColor::ScaleAlpha(Palette::AccentBright, alpha), 3);

                const auto rangeText = flowMetric == 0 ? Compact(range) : Number(range);
                TextAt(body, axisWidth - 4, "+" + rangeText, Palette::TextMuted, false, 0.80f);
                TextAt({body.x, centerY - line * 0.42f}, axisWidth - 4, "Even", Palette::TextFaint, false, 0.80f);
                TextAt({body.x, body.y + plotHeight - line * 0.85f}, axisWidth - 4, "-" + rangeText, Palette::TextMuted, false, 0.80f);

                // Dragging anywhere on the graph moves the playback there.
                ImGui::SetCursorScreenPos(plotMin);
                ImGui::InvisibleButton("##scrub", {plotWidth, plotHeight});
                const bool overPlot = ImGui::IsItemHovered();
                const bool dragging = ImGui::IsItemActive();
                if (dragging && plotWidth > 1) ScrubTimeline(end * static_cast<double>(std::clamp((ImGui::GetMousePos().x - x0) / plotWidth, 0.0f, 1.0f)));
                if (overPlot || dragging) ImGui::SetMouseCursor(ImGui::GetMousePos().x > liveEdgeX ? ImGuiMouseCursor_NotAllowed : ImGuiMouseCursor_Hand);
                if (fight && overPlot && !dragging && ImGui::GetMousePos().x > liveEdgeX) UiWidgets::Tooltip(s.following ? "The stream hasn't reached this yet." : ("The replay runs " + std::to_string(static_cast<int>(fight->liveDelay)) + (fight->liveDelay == 1 ? " second" : " seconds") + " behind the match.").c_str());
                if (overPlot && !dragging && hasFlow && ImGui::GetMousePos().x <= liveEdgeX) {
                    const float pointerX = ImGui::GetMousePos().x;
                    const auto nearest = std::min_element(s.timeline.begin(), s.timeline.end(), [&](const TimelinePoint& a, const TimelinePoint& b) { return std::abs(timeX(a.at) - pointerX) < std::abs(timeX(b.at) - pointerX); });
                    if (nearest != s.timeline.end()) {
                        const double value = lead(*nearest);
                        const ImVec2 pt(timeX(nearest->at), valueY(value));
                        draw->AddLine({pt.x, body.y + 2}, {pt.x, body.y + plotHeight - 2}, UiColor::ScaleAlpha(Palette::TextFaint, alpha * 0.6f));
                        draw->AddCircleFilled(pt, 5, UiColor::ScaleAlpha(Palette::WindowBg, alpha));
                        draw->AddCircleFilled(pt, 3.5f, UiColor::ScaleAlpha(Palette::AccentBright, alpha));
                        const std::string tip = Duration(nearest->at) + ": " + (value == 0 ? std::string("Even") : std::string(SideName(s, value > 0)) + " +" + Number(std::abs(value)));
                        UiWidgets::Tooltip(tip.c_str());
                    }
                }

                // Time axis labels.
                TextAt({x0, axisY}, plotWidth * 0.3f, "0:00", Palette::TextFaint, false, 0.80f);
                CenterText(x0 + plotWidth * 0.35f, plotWidth * 0.3f, axisY, Duration(end * 0.5), Palette::TextFaint, false, 0.80f);
                RightText(x0 + plotWidth, axisY, Duration(end), Palette::TextFaint, false, 0.80f);
                ImGui::SetCursorScreenPos({body.x, axisY});
                ImGui::Dummy({inner, axisHeight});
                UiWidgets::EndCard();
            }

            void ReplayViewCard(const Snapshot& s, const std::vector<Fight>& fights, const std::optional<Fight>& fight, ImVec2 size) {
                if (!UiWidgets::BeginCard("replayView", size, 0, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
                    UiWidgets::EndCard();
                    return;
                }
                if (!FightView::Supported() || !fight) {
                    if (FightView::Supported())
                        UiWidgets::Notice(UiWidgets::Tone::Neutral, "Replay unavailable", "The replay shows once the match starts.");
                    else
                        UiWidgets::Notice(UiWidgets::Tone::Neutral, "Requires DX11", nullptr);
                    UiWidgets::EndCard();
                    return;
                }
                const float inner = ImGui::GetContentRegionAvail().x, font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight(), frame = ImGui::GetFrameHeight(), gap = ImGui::GetStyle().ItemSpacing.x;
                const auto& events = FightEvents(s, *fight);
                const bool show3D = FightHasHeight(s, *fight);
                const auto tracks = FightTracks(s, *fight);
                const bool moved = !tracks.empty();
                float lastPointAt = 0;
                for (const auto& [id, track] : tracks)
                    lastPointAt = (std::max)(lastPointAt, track.points.back().at);
                constexpr double LateEnough = 5;
                const bool recordingEnded = fight->whole && moved && fightClock > lastPointAt && FightWindow(*fight).second - lastPointAt > LateEnough;
                const char* note = !moved && !s.streams && !s.streamsFile.empty()      ? "This match's movement file couldn't be read, so players' movement doesn't show."
                                   : !moved                                            ? "Players' movement shows for matches recorded by this version."
                                   : !show3D                                           ? "This match was recorded before the 3D view, so it can't be shown."
                                   : FightStillRunning(s, *fight) && LocalTeam(s) >= 0 ? "Opponents' movement shows once this fight is over."
                                   : recordingEnded                                    ? "This match ran too long to record to its end."
                                                                                       : nullptr;

                // Top viewport bar: clickable roster portraits on the left, Play of the game and Fullscreen on the right.
                auto* draw = ImGui::GetWindowDrawList();
                const float alpha = ImGui::GetStyle().Alpha;
                const auto barAt = ImGui::GetCursorScreenPos();
                const float availBottom = barAt.y + ImGui::GetContentRegionAvail().y;
                const float barHeight = (std::max)(frame, LineIcon() + 6);
                float rightX = barAt.x + inner;
                // As wide as `widest`, for a label that changes.
                const auto barButton = [&](const char* label, const char* tip, const char* widest = nullptr) {
                    const float width = TextWidth(widest ? widest : label, true) + font * 1.4f;
                    rightX -= width;
                    ImGui::SetCursorScreenPos({rightX, barAt.y + (barHeight - frame) * 0.5f});
                    const bool pressed = UiWidgets::Button(label, {width, frame});
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) UiWidgets::Tooltip(tip);
                    rightX -= gap;
                    return pressed;
                };

                if (show3D && barButton("Fullscreen", "Open fullscreen replay view (cursor stays visible, Esc or click outside to close).")) TakeMouse();
                if (show3D && barButton("Photo mode", "The picture alone over the whole screen, to take screenshots of.")) EnterPhotoMode();
                if (show3D && ClipExport::Offered()) {
                    const bool working = ClipExport::Working();
                    const char* blocked = working ? nullptr : ClipExport::Unavailable(s);
                    ImGui::BeginDisabled(blocked != nullptr);
                    const char* tip = blocked ? blocked : working ? "Show the clip being exported." : "Save a stretch of this replay as a video. While watching, I and O mark where it starts and ends.";
                    if (barButton(working ? ClipExport::WorkingLabel() : "Export clip", tip, working ? "Exporting 100%" : nullptr)) ClipExport::Open(s);
                    ImGui::EndDisabled();
                }
                const auto& plays = PlayRows(s);
                const auto matchPlay = std::find_if(plays.begin(), plays.end(), [](const PlayRow& row) { return row.ofMatch; });
                if (show3D && matchPlay != plays.end() && PlayListed(s, *matchPlay) && barButton("Play of the game", "Watch the match's best play again.")) {
                    const Fight play = PlayFight(s, *matchPlay);
                    fightClock = play.start;
                    StartPlayIntro(s, *matchPlay, play);
                }
                {
                    const auto rows = TeamRows(s);
                    const float iconSize = (std::min)(LineIcon() + 2, barHeight - 4);
                    const float iconY = barAt.y + (barHeight - iconSize) * 0.5f;
                    float rx = barAt.x;
                    for (int side = 0; side < 2; ++side) {
                        if (side == 1 && !rows[0].empty() && !rows[1].empty()) {
                            rx += 4;
                            if (rx + 12 < rightX) {
                                draw->AddLine({rx, barAt.y + 4}, {rx, barAt.y + barHeight - 4}, UiColor::ScaleAlpha(Palette::Divider, alpha));
                                rx += 8;
                            }
                        }
                        for (const auto* player : rows[side]) {
                            if (rx + iconSize > rightX) break;
                            const bool watchable = show3D && CanWatch(s, *fight, *player);
                            const bool focused = fightWatching ? fightWatching == player->id : selected == player->id;
                            ImGui::SetCursorScreenPos({rx, iconY});
                            ImGui::PushID(player->id + 9000);
                            const bool clicked = ImGui::InvisibleButton("##pov", {iconSize, iconSize});
                            const bool hovered = ImGui::IsItemHovered();
                            ImGui::PopID();
                            TeamPortrait(s, *player, {rx, iconY}, iconSize);
                            if (focused || hovered) {
                                const ImU32 ring = focused ? Palette::AccentBright : TeamColor(s, *player);
                                draw->AddRect({rx - 1, iconY - 1}, {rx + iconSize + 1, iconY + iconSize + 1}, UiColor::ScaleAlpha(ring, alpha), PortraitRounding(iconSize) + 1, 0, focused ? 1.8f : 1.2f);
                            }
                            if (hovered) {
                                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                                std::string tip = PlayerName(*player) + "  (" + ChampionName(*player) + ")";
                                if (watchable) tip += "\nClick for first-person view";
                                UiWidgets::Tooltip(tip.c_str());
                            }
                            if (clicked) {
                                SelectPlayer(*player);
                                if (watchable) WatchPlayer(s, *fight, player->id);
                            }
                            rx += iconSize + 4;
                        }
                    }
                }

                // Viewport canvas, the transport bar with the scrubber between the time and the speed, and the bottom status note.
                const float bodyY = std::round(barAt.y + barHeight + gap * 0.55f);
                const float transportH = std::round((std::max)(font * 1.45f, 22.0f));
                const float transportGap = 4.0f;
                const float noteH = note ? std::round(line * 0.84f + 4.0f) : 0.0f;
                const float bodyHeight = (std::max)(font * 6.0f, availBottom - bodyY - (transportGap + transportH + noteH + 2.0f));
                const ImVec2 body(barAt.x, bodyY);
                if (show3D && ClipExport::HasView()) {
                    // One 3D view serves the page and the clip, which has it until its last picture is drawn.
                    if (Flying()) LeaveFullscreen();
                    ClipExport::Panel(body, {inner, bodyHeight});
                } else if (show3D) {
                    FightMap3D(s, *fight, fights, events, body, {inner, bodyHeight});
                } else {
                    draw->AddRectFilled(body, {body.x + inner, body.y + bodyHeight}, UiColor::ScaleAlpha(Palette::WindowBg, alpha), Metrics::ControlRounding);
                    ImGui::SetCursorScreenPos(body);
                    ImGui::Dummy({inner, bodyHeight});
                }
                draw->AddRect(body, {body.x + inner, body.y + bodyHeight}, UiColor::ScaleAlpha(Palette::Rim, alpha), Metrics::ControlRounding);

                const float transportY = bodyY + bodyHeight + transportGap;
                const ImVec2 tAt(barAt.x, transportY);
                draw->AddRectFilled(tAt, {tAt.x + inner, tAt.y + transportH}, UiColor::ScaleAlpha(Palette::BoxBg, alpha), Metrics::ControlRounding);
                draw->AddRect(tAt, {tAt.x + inner, tAt.y + transportH}, UiColor::ScaleAlpha(Palette::Rim, alpha), Metrics::ControlRounding);

                const float padY = 2.0f, padX = 4.0f;
                const float btnH = (std::max)(14.0f, transportH - padY * 2.0f);
                const float stepBtnW = std::round(btnH * 1.25f);
                const float playBtnW = std::round(btnH * 1.48f);
                const float btnGap = 4.0f;
                bool anyPlay = false;
                for (const auto& row : PlayRows(s)) {
                    if (PlayListed(s, row)) {
                        anyPlay = true;
                        break;
                    }
                }
                const bool hasJumps = !fights.empty() || anyPlay;

                float tx = tAt.x + padX;
                const float ty = tAt.y + padY;
                if (TransportButton("##prevReplay", TransportIcon::Prev, {tx, ty}, {stepBtnW, btnH}, hasJumps, false, "Previous fight or play")) StepReplay(s, fights, false);
                tx += stepBtnW + btnGap;
                const bool playPressed = TransportButton("##playReplay", fightPlaying ? TransportIcon::Pause : TransportIcon::Play, {tx, ty}, {playBtnW, btnH}, true, true, fightPlaying ? "Pause playback (Space)" : "Play playback (Space)");
                tx += playBtnW + btnGap;
                if (TransportButton("##nextReplay", TransportIcon::Next, {tx, ty}, {stepBtnW, btnH}, hasJumps, false, "Next fight or play")) StepReplay(s, fights, true);
                tx += stepBtnW + gap;
                if (playPressed || (!ImGui::GetIO().WantTextInput && !ImGui::GetTopMostPopupModal() && ImGui::IsKeyPressed(ImGuiKey_Space, false))) TogglePlaying(*fight);

                const std::string speedStr = SpeedText(fightSpeed);
                const float speedLabelW = TextWidth("0.25x", true, 0.86f) + 4.0f;
                const float sliderW = std::clamp(inner * 0.24f, font * 5.2f, font * 8.2f);
                float tRight = tAt.x + inner - padX;
                tRight -= speedLabelW;
                CenterText(tRight, speedLabelW, tAt.y + (transportH - line * 0.86f) * 0.5f, speedStr, fightSpeed == 2 ? Palette::TextMuted : Palette::Text, true, 0.86f);
                tRight -= sliderW + 4.0f;
                SpeedSlider("##replaySpeed", {tRight, ty}, sliderW, btnH, true);
                tRight -= gap;

                const double totalEnd = (std::max)(s.seconds, s.timeline.empty() ? 0.0 : s.timeline.back().at);
                const std::string clockStr = Duration(fightClock) + " / " + Duration(totalEnd);
                // Measured at the match's length, so the scrubber doesn't shift as the clock gains a digit.
                const float clockW = TextWidth(Duration(totalEnd) + " / " + Duration(totalEnd), true, 0.84f) + 4.0f;
                if (tRight - tx > clockW + 4.0f) {
                    TextAt({tx, tAt.y + (transportH - line * 0.84f) * 0.5f}, clockW, clockStr, Palette::TextMuted, true, 0.84f);
                    tx += clockW + gap;
                }
                if (tRight - tx > font * 3) ScrubSlider("##replayScrub", *fight, ClipExport::Marked(s), {tx, ty}, tRight - tx, btnH);

                if (note) {
                    const float noteY = transportY + transportH + 3.0f;
                    TextAt({barAt.x, noteY}, inner, note, Palette::TextFaint, false, 0.82f);
                    ImGui::SetCursorScreenPos({barAt.x, noteY});
                    ImGui::Dummy({inner, noteH});
                } else {
                    ImGui::SetCursorScreenPos({barAt.x, transportY + transportH});
                    ImGui::Dummy({inner, 1.0f});
                }
                UiWidgets::EndCard();
            }

            void ReplayFeedCard(const Snapshot& s, const std::optional<Fight>& fight, ImVec2 size) {
                if (!UiWidgets::BeginCard("replayFeed", size, 0, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
                    UiWidgets::EndCard();
                    return;
                }
                const float inner = ImGui::GetContentRegionAvail().x, font = ImGui::GetFontSize(), frame = ImGui::GetFrameHeight();
                const char* const filters[] = {"All", "Kills", "Ults"};
                const float filterWidth = (std::min)(inner * 0.56f, font * 11.5f);
                UiWidgets::Segmented("feedFilter", filters, 3, &feedFilter, TitleWithControl("Match feed", filterWidth), frame);
                ImGui::Dummy({inner, 2});
                if (!fight) {
                    UiWidgets::Notice(UiWidgets::Tone::Neutral, "Feed unavailable", "The feed shows once the match starts.");
                } else {
                    const auto& events = FightEvents(s, *fight);
                    const auto [from, to] = FightWindow(*fight);
                    FightFeed(s, fight->liveDelay > 0 ? EventsSoFar(events, fightClock) : std::span<const FightEvent>(events), from, {inner, (std::max)(0.0f, ImGui::GetContentRegionAvail().y)}, fight->whole);
                }
                UiWidgets::EndCard();
            }

        } // namespace

        namespace {
            // A match opens once: a finished one at its start, a live one at the live edge and playing.
            void OpenWholeMatch(const Snapshot& s) {
                if (!ShowsWholeMatch(s) || wholeMatchOpenedFor == shownView) return;
                wholeMatchOpenedFor = shownView;
                const Fight whole = WholeMatch(s);
                fightClock = whole.liveDelay > 0 ? whole.end : whole.start;
                fightPlaying = whole.liveDelay > 0;
            }

            double ReplayFrameSeconds() {
#ifdef _WIN32
                return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
#else
                // The browser's frame time (WebHost), which steps by whole refreshes as the picture does.
                return ImGui::GetTime();
#endif
            }

            // `last` is where the recording stops the clock, which can come before the play's end.
            void ReturnFromWatch(double last) {
                if (watchReturnTo < 0 || PlayIntroRuns()) return;
                // A frame at the fastest speed moves the clock well under a second.
                constexpr double Slack = 1;
                const double end = (std::min)(watchReturnTo, last);
                const bool ran = fightClock >= end && fightClock <= end + Slack;
                if (!Flying() || fightClock < watchReturnFrom - Slack || fightClock > end + Slack || (!fightPlaying && !ran)) {
                    watchReturnTo = -1;
                    return;
                }
                // It waits at its start while the map is read, so none of it runs unseen.
                if (!fightPictureShows) {
                    fightClock = watchReturnFrom;
                    return;
                }
                if (!ran) return;
                watchReturnTo = -1;
                fightPlaying = false;
                StopWatching();
                page = watchReturnPage;
            }

            // The clock runs here, so everything drawn reads the same moment.
            std::optional<Fight> RunClock(const Snapshot& s, const std::vector<Fight>& fights) {
                auto fight = ResolveFight(s);
                replayTransportKeys.store(fight.has_value(), std::memory_order_relaxed);
                if (!fight) return fight;
                replayTransportSeen.store(Platform::TickMs(), std::memory_order_relaxed);
                const auto [from, to] = FightWindow(*fight);
                SpectatorKeys(s, *fight, fights);
                const double now = ReplayFrameSeconds();
                const double sinceDrawn = now - fightClockDrawnAt;
                fightClockDrawnAt = now;
                if (fightPlaying) {
                    // A live replay plays on while the menu is closed and the page isn't drawn.
                    const double passed = fight->liveDelay > 0 ? sinceDrawn : ImGui::GetIO().DeltaTime;
                    fightClock += passed * PlaybackSpeeds[static_cast<std::size_t>(fightSpeed)];
                    Reports::NoteReplayWatched(s.matchId, ImGui::GetIO().DeltaTime);
                    // A view that runs behind the match keeps playing at its end, which moves on with the match.
                    if (fightClock >= to && fight->liveDelay <= 0) fightPlaying = false;
                }
                fightClock = std::clamp(fightClock, from, to);
                // Before the play's own stop, which pauses the clock.
                ReturnFromWatch(to);
                StopAtPlayEnd();
                if (fight->whole) fight->kills = KillsUntil(s, FightEvents(s, *fight), fightClock);
                return fight;
            }
        } // namespace

        void ReplayPage(const Snapshot& s) {
            const float width = ImGui::GetContentRegionAvail().x, height = PageHeight(), top = ImGui::GetCursorScreenPos().y;
            const auto fights = ReadFights(s);
            OpenWholeMatch(s);
            auto fight = RunClock(s, fights);

            // Theater-first layout: viewport + kill feed occupy top ~78-84%, momentum timeline below with no page scroll.
            const bool hasFlow = s.timeline.size() >= 2 && s.timelineTeams[1] >= 0;
            const float font = ImGui::GetFontSize(), rowGap = ImGui::GetStyle().ItemSpacing.y;
            const float timelineMin = (std::min)(height * 0.30f, font * (hasFlow ? 7.4f : 5.6f));
            const float timelineHeight = std::clamp(std::floor(height * (hasFlow ? 0.22f : 0.16f)), timelineMin, (std::max)(timelineMin, height * 0.28f));
            const float theaterHeight = (std::max)(0.0f, height - timelineHeight - rowGap);
            const auto columns = Columns(ImGui::GetCursorScreenPos().x, width, {0.68f, 0.32f});
            ReplayViewCard(s, fights, fight, {columns[0].width, theaterHeight});
            ImGui::SameLine(0, ColumnGap());
            ReplayFeedCard(s, fight, {columns[1].width, theaterHeight});
            TimelineCard(s, fights, fight, {width, HeightLeft(top, height)});
        }

        namespace {
            constexpr double WatchLeadIn = 1.5;
            // A death is watched from this long before it to this long after.
            constexpr double DeathBefore = 3, DeathAfter = 2;
        } // namespace

        void WatchFrom(const Snapshot& s, double at) {
            page = Replay;
            watchReturnTo = -1;
            OpenWholeMatch(s);
            const Fight whole = WholeMatch(s);
            fightClock = std::clamp(at - WatchLeadIn, whole.start, (std::max)(whole.start, whole.end));
            fightPlaying = true;
            UiFeedback::Play(UiFeedback::Sound::Click);
        }

        void WatchAs(const Snapshot& s, int id) {
            page = Replay;
            watchReturnTo = -1;
            OpenWholeMatch(s);
            WatchPlayer(s, WholeMatch(s), id);
            UiFeedback::Play(UiFeedback::Sound::Click);
        }

        void WatchDeath(const Snapshot& s, double at, int killer) {
            const int from = page;
            WatchFrom(s, at - DeathBefore);
            if (PlayerById(s, killer)) WatchAs(s, killer);
            watchReturnFrom = fightClock;
            watchReturnTo = at + DeathAfter;
            watchReturnPage = from;
            ClipExport::Suggest(s, watchReturnFrom, watchReturnTo, killer);
        }

        void ExportDeath(const Snapshot& s, double at, int killer) {
            ClipExport::Open(s, at - DeathBefore - WatchLeadIn, at + DeathAfter, killer);
        }

        void WatchPlay(const Snapshot& s, const PlayOfTheGame::Play& play, const std::string& title, bool ofMatch) {
            page = Replay;
            watchReturnTo = -1;
            OpenWholeMatch(s);
            const PlayRow row{title, play, ofMatch};
            const Fight fight = PlayFight(s, row);
            fightClock = fight.start;
            StartPlayIntro(s, row, fight);
            ClipExport::Suggest(s, fight.start, fight.end, play.player);
            UiFeedback::Play(UiFeedback::Sound::Click);
        }

#ifndef _WIN32
        // The browser's player: the fullscreen view over the whole page with its own bar, through `watch`'s eyes once
        // the picture is up. The keys are the replay's: 1 to 0 pick a player, F or WASD fly, Space plays or pauses.
        void PlayerPage(const Snapshot& s, int watch) {
            playerOnly = true;
            const auto fights = ReadFights(s);
            static std::pair<bool, std::uintptr_t> watchedFor{false, 0};
            static int watchPending = 0;
            if (watchedFor != shownView) {
                watchedFor = shownView;
                watchPending = watch;
            }
            OpenWholeMatch(s);
            const auto fight = RunClock(s, fights);
            if (!fight || !FightHasHeight(s, *fight)) {
                CenterText(0, ImGui::GetIO().DisplaySize.x, ImGui::GetIO().DisplaySize.y * 0.5f, "This match can't be shown in 3D.", Palette::TextMuted);
                return;
            }
            if (!Flying()) TakeMouse();
            if (!ImGui::GetIO().WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Space, false)) TogglePlaying(*fight);

            FightMap3D(s, *fight, fights, FightEvents(s, *fight), {0, 0}, ImGui::GetIO().DisplaySize);
            if (!watchPending || !fightPictureShows) return;
            if (const Player* player = PlayerById(s, watchPending); player && CanWatch(s, *fight, *player)) WatchPlayer(s, *fight, watchPending);
            watchPending = 0;
        }

        bool PlayerLoaded() {
            return playerLoaded;
        }
#endif

    } // namespace Detail

    using namespace Detail;

    bool FlyingCaptureInput() {
        return overlayState.menuOpen.load(std::memory_order_acquire) && (Flying() || PreviewCaptureActive() || ReplayTransportCaptureActive());
    }

    // The game's window messages; in the browser viewer no game shares the keys.
#ifndef _WIN32
    bool ConsumeFlyingInput(unsigned, unsigned long long, long long, void*) {
        return false;
    }

    void RefreshCursorWhenHidingChanges(void*) {}
#else
    bool ConsumeFlyingInput(unsigned message, unsigned long long wParam, long long lParam, void* window) {
        if (!overlayState.menuOpen.load(std::memory_order_acquire)) return false;
        const bool flying = Flying();
        const bool preview = !flying && PreviewCaptureActive();
        const bool transport = !flying && ReplayTransportCaptureActive();
        if (!flying && !preview && !transport) return false;
        // Never hide the cursor in big picture or preview: let the menu cursor stay visible.
        if (message == WM_SETCURSOR) return false;

        const auto isPreviewFlightKey = [](unsigned long long vkey) {
            switch (vkey) {
                case 'W':
                case 'A':
                case 'S':
                case 'D':
                case 'Q':
                case 'E':
                case VK_SHIFT:
                case VK_LSHIFT:
                case VK_RSHIFT:
                case VK_CONTROL:
                case VK_LCONTROL:
                case VK_RCONTROL:
                    return true;
                default:
                    return false;
            }
        };

        const auto isTransportKey = [](unsigned long long vkey) {
            switch (vkey) {
                case VK_SPACE:
                case VK_LEFT:
                case VK_RIGHT:
                case VK_OEM_MINUS:
                case VK_OEM_PLUS:
                case VK_SUBTRACT:
                case VK_ADD:
                    return true;
                case 'I':
                case 'O':
                    return clipExport.load(std::memory_order_relaxed);
                default:
                    return false;
            }
        };

        const auto isTransportChar = [](unsigned long long ch) { return ch == ' ' || ch == '-' || ch == '+' || ch == '=' || ((ch == 'i' || ch == 'o' || ch == 'I' || ch == 'O') && clipExport.load(std::memory_order_relaxed)); };
        const auto shouldCaptureVKey = [&](unsigned long long vkey) { return (preview && isPreviewFlightKey(vkey)) || (transport && isTransportKey(vkey)); };

        if (message == WM_KEYDOWN) return flying || shouldCaptureVKey(wParam);
        if (message == WM_CHAR) {
            if (flying) return true;
            const unsigned upper = static_cast<unsigned>(wParam >= 'a' && wParam <= 'z' ? wParam - ('a' - 'A') : wParam);
            return (preview && isPreviewFlightKey(upper)) || (transport && isTransportChar(wParam));
        }
        if (message == WM_SYSKEYDOWN) return flying && wParam != VK_F4 && wParam != VK_RETURN;
        if (message == WM_SYSCHAR) return flying && wParam != '\r';
        if (message != WM_INPUT) return false;
        RAWINPUT input{};
        UINT size = sizeof(input);
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, &input, &size, sizeof(RAWINPUTHEADER)) == UINT(-1)) return false;
        FightProbe::NoteRawPacket(input);
        if (input.header.dwType != RIM_TYPEKEYBOARD || (input.data.keyboard.Flags & RI_KEY_BREAK)) return false;
        if (!flying && !shouldCaptureVKey(input.data.keyboard.VKey)) return false;
        // A consumed foreground WM_INPUT still needs its default cleanup.
        if (window) DefWindowProcW(static_cast<HWND>(window), message, static_cast<WPARAM>(wParam), static_cast<LPARAM>(lParam));
        return true;
    }

    void RefreshCursorWhenHidingChanges(void* window) {
        static bool wasFlying = false;
        const bool flying = Flying();
        if (flying == wasFlying) return;
        wasFlying = flying;
        if (window) PostMessageW(static_cast<HWND>(window), WM_SETCURSOR, reinterpret_cast<WPARAM>(window), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
    }
#endif

} // namespace MatchLedger::Ui
