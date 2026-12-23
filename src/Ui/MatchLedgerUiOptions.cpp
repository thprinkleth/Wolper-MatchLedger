#include "Ui/MatchLedgerUi.h"
#include "Ui/MatchLedgerUiCommon.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <optional>
#include <span>
#include <string>

#include "Audio/MatchLedgerSoundPlayer.h"
#include "FightView/MatchLedgerFightView.h"
#include "Product/MatchLedgerQuality.h"
#include "Product/MatchLedgerRuntime.h"
#ifdef _WIN32
#include "Storage/MatchLedgerLiveUpload.h"
#include "Storage/MatchLedgerLiveWatch.h"
#include "src/Overlay/SetupSheet.h"
#include "src/State/StreamerMode.h"
#endif

namespace MatchLedger::Ui {
    namespace Detail {

        namespace {
            constexpr float IconLine = 0.17f;

            void RecordIcon(ImDrawList* draw, ImVec2 center, float size, ImU32 color, int) {
                draw->AddCircle(center, size, color, 32, size * IconLine);
                draw->AddCircleFilled(center, size * 0.5f, color, 24);
            }

            void EyeIcon(ImDrawList* draw, ImVec2 center, float size, ImU32 color, int) {
                constexpr float Quarter = IM_PI * 0.5f;
                const float halfWidth = size * 1.25f;
                const float halfHeight = size * 0.78f;
                const float radius = (halfWidth * halfWidth + halfHeight * halfHeight) / (2 * halfHeight);
                const float reach = std::asin(halfWidth / radius);
                draw->PathArcTo({center.x, center.y + radius - halfHeight}, radius, -Quarter - reach, -Quarter + reach, 20);
                draw->PathArcTo({center.x, center.y - radius + halfHeight}, radius, Quarter - reach, Quarter + reach, 20);
                draw->PathStroke(color, ImDrawFlags_Closed, size * IconLine);
                draw->AddCircleFilled(center, size * 0.38f, color, 20);
            }

            void PlayIcon(ImDrawList* draw, ImVec2 center, float size, ImU32 color, int) {
                draw->AddTriangleFilled({center.x - size * 0.62f, center.y - size * 0.9f}, {center.x + size * 0.95f, center.y}, {center.x - size * 0.62f, center.y + size * 0.9f}, color);
            }

            void StarIcon(ImDrawList* draw, ImVec2 center, float size, ImU32 color, int) {
                std::array<ImVec2, 10> points{};
                for (std::size_t index = 0; index < points.size(); ++index) {
                    const float angle = IM_PI * (static_cast<float>(index) / 5 - 0.5f);
                    const float radius = size * (index % 2 == 0 ? 1.15f : 0.48f);
                    points[index] = {center.x + std::cos(angle) * radius, center.y + std::sin(angle) * radius};
                }
                draw->AddConcavePolyFilled(points.data(), static_cast<int>(points.size()), color);
            }

            void PeopleIcon(ImDrawList* draw, ImVec2 center, float size, ImU32 color, int) {
                const auto figure = [&](float x, ImU32 shade) {
                    draw->AddCircleFilled({x, center.y - size * 0.48f}, size * 0.4f, shade, 20);
                    draw->PathArcTo({x, center.y + size * 0.86f}, size * 0.72f, IM_PI, IM_PI * 2, 20);
                    draw->PathFillConvex(shade);
                };
                figure(center.x - size * 0.52f, UiColor::ScaleAlpha(color, 0.45f));
                figure(center.x + size * 0.4f, color);
            }

            // What hit you, from the most to the least.
            void HitsIcon(ImDrawList* draw, ImVec2 center, float size, ImU32 color, int) {
                constexpr std::array<float, 3> Lengths{2.1f, 1.45f, 0.8f};
                const float left = center.x - size * Lengths[0] * 0.5f;
                for (std::size_t bar = 0; bar < Lengths.size(); ++bar) {
                    const float top = center.y + (static_cast<float>(bar) - 1) * size * 0.68f - size * 0.2f;
                    draw->AddRectFilled({left, top}, {left + size * Lengths[bar], top + size * 0.4f}, color, size * 0.1f);
                }
            }

            // Two scores.
            void ScoreIcon(ImDrawList* draw, ImVec2 center, float size, ImU32 color, int) {
                for (const float side : {-1.0f, 1.0f}) {
                    const float x = center.x + side * size * 0.72f;
                    draw->AddRectFilled({x - size * 0.42f, center.y - size * 0.72f}, {x + size * 0.42f, center.y + size * 0.72f}, color, size * 0.16f);
                    draw->AddCircleFilled({center.x, center.y + side * size * 0.3f}, size * 0.13f, color, 12);
                }
            }

            void ReportIcon(ImDrawList* draw, ImVec2 center, float size, ImU32 color, int) {
                draw->AddRect({center.x - size * 0.78f, center.y - size}, {center.x + size * 0.78f, center.y + size}, color, size * 0.2f, 0, size * IconLine);
                for (const float line : {-0.45f, 0.0f, 0.45f})
                    draw->AddRectFilled({center.x - size * 0.42f, center.y + size * (line - 0.08f)}, {center.x + size * (line > 0 ? 0.08f : 0.42f), center.y + size * (line + 0.08f)}, color);
            }

            void DotsIcon(ImDrawList* draw, ImVec2 center, float size, ImU32 color) {
                for (const float side : {-1.0f, 0.0f, 1.0f})
                    draw->AddCircleFilled({center.x + side * size * 0.62f, center.y}, size * 0.2f, color, 16);
            }

            // The game's own screen, more bars for a better picture, or three dots for levels of one's own.
            void QualityIcon(ImDrawList* draw, ImVec2 center, float size, ImU32 color, int preset) {
                if (preset == static_cast<int>(Quality::Preset::Custom)) {
                    DotsIcon(draw, center, size, color);
                    return;
                }
                if (preset == static_cast<int>(Quality::Preset::MatchGame)) {
                    draw->AddRect({center.x - size * 1.15f, center.y - size * 0.95f}, {center.x + size * 1.15f, center.y + size * 0.5f}, color, size * 0.22f, 0, size * IconLine);
                    draw->AddRectFilled({center.x - size * 0.5f, center.y + size * 0.78f}, {center.x + size * 0.5f, center.y + size * 0.95f}, color, size * 0.08f);
                    return;
                }

                constexpr int Bars = 3;
                const float width = size * 0.44f;
                for (int bar = 0; bar < Bars; ++bar) {
                    const float x = center.x + (static_cast<float>(bar) - 1) * size * 0.72f;
                    const float height = size * (0.7f + 0.6f * static_cast<float>(bar));
                    const float foot = center.y + size * 0.95f;
                    draw->AddRectFilled({x - width * 0.5f, foot - height}, {x + width * 0.5f, foot}, bar < preset ? color : UiColor::ScaleAlpha(color, 0.28f), size * 0.1f);
                }
            }

            void AtomicRing(const char* label, std::atomic<bool>& setting, const char* help = nullptr) {
                bool value = setting.load(std::memory_order_relaxed);
                if (UiWidgets::RingSwitch(label, &value, help)) setting.store(value, std::memory_order_relaxed);
            }

            void AtomicDial(const char* label, UiWidgets::TileIconFn icon, std::atomic<bool>& setting, const char* help) {
                bool value = setting.load(std::memory_order_relaxed);
                if (UiWidgets::DialSwitch(label, icon, 0, &value, help)) setting.store(value, std::memory_order_relaxed);
            }

            void AtomicChoice(const char* id, const char* label, std::span<const UiWidgets::Segment> choices, std::atomic<int>& setting, const char* help = nullptr) {
                int value = setting.load(std::memory_order_relaxed);
                if (UiWidgets::RingChoice(id, label, choices.data(), static_cast<int>(choices.size()), &value, help)) setting.store(value, std::memory_order_relaxed);
            }

            // A moment of a match, with a colour of its own.
            struct Moment {
                const char* title;
                ImU32 color;
            };

            constexpr std::array<Moment, 4> Moments{{
                {"Match starts", Palette::Hue::Sky},
                {"You die", Palette::Hue::Coral},
                {"Round ends", Palette::Hue::Yellow},
                {"Match ends", Palette::Hue::Violet},
            }};

            // The moment's name behind a dot, and a line on to the next one, which starts at `next`.
            void MomentTitle(const Moment& moment, std::optional<float> next) {
                constexpr float Scale = 0.86f;
                const ImVec2 at = ImGui::GetCursorScreenPos();
                const float height = std::round(ImGui::GetFontSize() * Scale);
                const float middle = std::floor(at.y + height * 0.5f) + 1;
                const float textLeft = at.x + UiWidgets::RingIndent();
                const float textWidth = TextWidth(moment.title, true, Scale);
                ImDrawList* draw = ImGui::GetWindowDrawList();
                draw->AddCircleFilled({at.x + Px(5), middle}, Px(5), ImGui::GetColorU32(moment.color), 20);
                TextAt({textLeft, at.y}, textWidth + Px(2), moment.title, moment.color, true, Scale);
                if (next) draw->AddRectFilled({textLeft + textWidth + Px(12), middle - 1}, {*next - Px(8), middle + 1}, ImGui::GetColorU32(Palette::BorderStrong));
                ImGui::Dummy({ImGui::GetContentRegionAvail().x, height});
                ImGui::Dummy({0, Px(6)});
            }

            void MomentDials(std::size_t moment, bool replays, bool* recording) {
                UiWidgets::BeginDials(replays || moment == 0 ? 2 : 1);
                switch (moment) {
                    case 0:
                        if (UiWidgets::DialSwitch("Record matches", RecordIcon, 0, recording, "Saved matches stay while it is off.")) Runtime::SetRecording(*recording);
                        AtomicDial("Players you know", PeopleIcon, showRivals, "A card with who here you have played with or against, for up to 10 seconds.");
                        break;
                    case 1:
                        if (replays) AtomicDial("Killcam", EyeIcon, showKillcam, "Your last seconds through your killer's eyes. Click to skip.");
                        AtomicDial("Death recap", HitsIcon, showDeathRecap, "A card with who killed you and what hit you, for up to 10 seconds.");
                        break;
                    case 2:
                        if (replays) AtomicDial("Play of the round", PlayIcon, showPotr, "The best play of the round, once you are back in spawn.");
                        AtomicDial("Round summary", ScoreIcon, showRoundCard, "A card with the score and the round's totals, for up to 10 seconds.");
                        break;
                    default:
                        if (replays) AtomicDial("Play of the game", StarIcon, showPotg, "The best play of the match. Click to skip.");
                        AtomicDial("Match report", ReportIcon, showReport, "A card with the result and your highlights, for up to 10 seconds.");
                        break;
                }
                UiWidgets::EndDials();
            }

            // What shows by itself during a match, in the order it comes.
            void MatchMoments(bool replays, bool* recording) {
                const float twoDials = ImGui::GetFontSize() * 13.4f;
                const int fitting = UiWidgets::PageGrid(static_cast<int>(Moments.size()), twoDials).columns;
                // Three and one under them would look like a mistake.
                const UiWidgets::Grid grid = UiWidgets::PageGrid(fitting == 3 ? 2 : fitting, twoDials);
                const std::size_t perRow = static_cast<std::size_t>(grid.columns);
                const ImVec2 origin = ImGui::GetCursorScreenPos();
                const float width = ImGui::GetContentRegionAvail().x;
                const float rowGap = std::round(ImGui::GetFontSize() * 1.2f);
                float top = origin.y;
                float bottom = origin.y;
                for (std::size_t index = 0; index < Moments.size(); ++index) {
                    const std::size_t column = index % perRow;
                    if (index > 0 && column == 0) top = bottom + rowGap;
                    const float left = origin.x + (grid.column + grid.gap) * static_cast<float>(column);
                    const bool last = index + 1 == Moments.size();
                    const float next = column + 1 < perRow ? left + grid.column + grid.gap : origin.x + width;
                    UiWidgets::BeginRegion({left, top}, grid.column);
                    MomentTitle(Moments[index], last ? std::nullopt : std::optional<float>(next));
                    UiWidgets::PushAccent(Moments[index].color);
                    MomentDials(index, replays, recording);
                    UiWidgets::PopAccent();
                    bottom = (std::max)(bottom, UiWidgets::EndRegion());
                }
                ImGui::SetCursorScreenPos(origin);
                ImGui::Dummy({width, bottom - origin.y});
            }

            void QualityDial() {
                static constexpr UiWidgets::Segment presets[] = {
                    {"Like the game", nullptr, true, "Follows your game's own video settings."}, {"Low"}, {"Medium"}, {"High"}, {"Custom"},
                };
                int preset = static_cast<int>(Quality::CurrentPreset());
                if (!UiWidgets::DialChoice("viewQuality", "Picture quality", QualityIcon, presets, 5, &preset, "For replays, the killcam and plays. Lower it if they drop frames.")) return;
                if (static_cast<Quality::Preset>(preset) == Quality::Preset::Custom) Quality::SetCustomLevels(Quality::EffectiveLevels());
                Quality::SetPreset(static_cast<Quality::Preset>(preset));
            }

            void SoundDial() {
                const auto volumeText = [](float value, char* buffer, std::size_t size) {
                    if (value < 0.5f)
                        std::snprintf(buffer, size, "Off");
                    else
                        std::snprintf(buffer, size, "%.0f%%", value);
                };

                float volume = SoundPlayer::Volume() * 100;
                if (UiWidgets::DialAmount("soundVolume", "Replay sound", &volume, 0, 100, volumeText, "Plays in place of the game's sound. Off keeps the game's sound.")) SoundPlayer::SetVolume(std::round(volume) / 100);
            }

            void WatchingGroup() {
                UiWidgets::BeginRings("Watching it back", "Replays, the killcam and plays.");
                ImGui::Dummy({0, Px(6)});
                UiWidgets::BeginDials(2);
                QualityDial();
                SoundDial();
                UiWidgets::EndDials();
                UiWidgets::EndRings();
            }

            void PlaysGroup() {
                static constexpr UiWidgets::Segment cameras[] = {
                    {"First person", nullptr, true, "The whole play through the player's eyes."},
                    {"Mixed", nullptr, true, "Mostly through their eyes, stepping out when there is time."},
                    {"Cinematic", nullptr, true, "Follows them from behind and cuts into their eyes for each kill."},
                    {"Random", nullptr, true, "A different one for each play."},
                };
                static constexpr UiWidgets::Segment intros[] = {
                    {"Stage", nullptr, true, "The player on the map's stage, with their card."},
                    {"Rewind", nullptr, true, "The match runs back to the play, seen from the sky."},
                    {"Random", nullptr, true, "A different one for each play."},
                };

                UiWidgets::BeginRings("Plays");
                AtomicChoice("playCamera", "Camera", cameras, playCamera, "Also for plays opened on Replay.");
                AtomicChoice("playIntro", "Intro", intros, playIntro);
                UiWidgets::EndRings();
            }

            void ReplaysGroup() {
                UiWidgets::BeginRings("Replays", "Also for the killcam and plays.");
                const auto degrees = [](float value, char* buffer, std::size_t size) { std::snprintf(buffer, size, "%.0f\xC2\xB0", value); };
                float fieldOfView = FreeFieldOfView();
                if (UiWidgets::RingAmount("freeFieldOfView", "Free camera FOV", &fieldOfView, NarrowestFreeFieldOfView, WidestFreeFieldOfView, degrees, "Through a player's eyes it stays at 120\xC2\xB0.")) SetFreeFieldOfView(std::round(fieldOfView));

                static constexpr UiWidgets::Segment outlines[] = {{"In sight"}, {"Through walls"}};
                int enemies = enemiesThroughWalls.load(std::memory_order_relaxed) ? 1 : 0;
                if (UiWidgets::RingChoice("enemyOutlines", "Enemy outlines", outlines, 2, &enemies, "Teammates always show through walls.")) enemiesThroughWalls.store(enemies == 1, std::memory_order_relaxed);
                AtomicRing("Circles under players", showRings);
                AtomicRing("Adjust for lag in replay", asTheySawIt, "Experimental!");

                // Last, so that nothing moves as it comes and goes.
                if (const std::string& problem = FightView::GameLookProblem(); !problem.empty()) {
                    ImGui::Dummy({0, std::round(ImGui::GetFontSize() * 0.5f)});
                    UiWidgets::StatusLine(UiWidgets::Tone::Warning, "This map shows the plain look", problem.c_str());
                }
                UiWidgets::EndRings();
            }

            // What the chosen quality comes to. Changing any of it makes the quality one's own.
            void QualityLevels() {
                static constexpr UiWidgets::Segment offLowHigh[] = {{"Off"}, {"Low"}, {"High"}};
                static constexpr UiWidgets::Segment lowMediumHigh[] = {{"Low"}, {"Medium"}, {"High"}};
                static constexpr UiWidgets::Segment models[] = {{"Standard"}, {"Highest"}};
                constexpr const char* fullTextures = "High uses the most memory and loads slowest.";
                const auto percent = [](float value, char* buffer, std::size_t size) { std::snprintf(buffer, size, "%ld%%", std::lround(value / 5) * 5); };

                Quality::Levels levels = Quality::CurrentPreset() == Quality::Preset::Custom ? Quality::CustomLevels() : Quality::EffectiveLevels();
                const Quality::Levels before = levels;
                UiWidgets::BeginRings("Quality levels", "What the picture quality you chose comes to. Changing one makes it Custom.");
                float scale = static_cast<float>(levels.renderScalePercent);
                if (UiWidgets::RingAmount("viewScale", "Resolution", &scale, 50, 100, percent)) levels.renderScalePercent = static_cast<int>(std::lround(scale / 5) * 5);
                UiWidgets::RingChoice("viewAntiAliasing", "Smooth edges", offLowHigh, 3, &levels.antiAliasing);
                UiWidgets::RingChoice("viewShadows", "Shadows", offLowHigh, 3, &levels.shadows);
                UiWidgets::RingChoice("viewCharacterModels", "Character detail", models, 2, &levels.characterModels);
                UiWidgets::RingChoice("viewCharacterTextures", "Character textures", lowMediumHigh, 3, &levels.characterTextures, fullTextures);
                UiWidgets::RingChoice("viewMapTextures", "Map textures", lowMediumHigh, 3, &levels.mapTextures, fullTextures);
                UiWidgets::RingChoice("viewMapLighting", "Map lighting", lowMediumHigh, 3, &levels.mapLighting);
                UiWidgets::EndRings();
                if (levels == before) return;
                Quality::SetCustomLevels(levels);
                Quality::SetPreset(Quality::Preset::Custom);
            }

        } // namespace

        void OptionsPage(bool* recording) {
            const bool replays = FightView::Supported();
            MatchMoments(replays, recording);
            if (!replays) return;

            ImGui::Dummy({0, std::round(ImGui::GetFontSize() * 1.4f)});
            UiWidgets::PushAccent(Palette::Hue::Teal);
            UiWidgets::BeginGroups();
            WatchingGroup();
            QualityLevels();
            ReplaysGroup();
            PlaysGroup();
            UiWidgets::EndGroups();
            UiWidgets::PopAccent();
        }

#ifdef _WIN32
        namespace {
            template<std::size_t Size>
            void Fill(char (&buffer)[Size], const std::string& text) {
                if (text != buffer) std::snprintf(buffer, Size, "%s", text.c_str());
            }

            struct FieldInput {
                bool changed = false;
                bool pressed = false;
            };

            // A text field with a button at its end, `width` wide together.
            template<std::size_t Size>
            FieldInput FieldAndButton(const char* id, const char* hint, char (&buffer)[Size], ImGuiInputTextFlags flags, const char* button, bool enabled, float width) {
                const float spacing = std::round(ImGui::GetFontSize() * 0.5f);
                FieldInput input;
                input.changed = UiWidgets::TextField(id, hint, buffer, Size, flags, width - spacing - UiWidgets::ButtonWidth(button));
                ImGui::SameLine(0, spacing);
                ImGui::BeginDisabled(!enabled);
                input.pressed = UiWidgets::Button(button);
                ImGui::EndDisabled();
                return input;
            }

            // The same as wide as what it stands in, with its name over it.
            template<std::size_t Size>
            FieldInput NamedField(const char* label, const char* help, const char* id, const char* hint, char (&buffer)[Size], ImGuiInputTextFlags flags, const char* button, bool enabled) {
                const float width = ImGui::GetContentRegionAvail().x;
                // Only a row is found by the search, which shows it with its name before it.
                if (UiWidgets::ReadingForSearch()) {
                    const float control = (std::min)(width * 0.6f, ImGui::GetFontSize() * 16);
                    UiWidgets::BeginRow(label, help, control);
                    const FieldInput input = FieldAndButton(id, hint, buffer, flags, button, enabled, control);
                    UiWidgets::EndRow();
                    return input;
                }

                ImGui::TextUnformatted(label);
                UiWidgets::HelpMarker(help);
                ImGui::Dummy({0, Px(4)});
                return FieldAndButton(id, hint, buffer, flags, button, enabled, width);
            }

            void GroupGap() {
                ImGui::Dummy({0, std::round(ImGui::GetFontSize() * 0.6f)});
            }

            struct StreamLine {
                UiWidgets::Tone tone = UiWidgets::Tone::Neutral;
                const char* text = nullptr;
                const char* detail = nullptr;
                bool pulse = false;
            };

            // Whether this match streams, or what keeps it from streaming, as the settings are edited.
            StreamLine DescribeStream(const LiveUpload::Status& status, const char* problem) {
                using UiWidgets::Tone;
                const char* const detail = status.detail.empty() ? nullptr : status.detail.c_str();
                switch (status.state) {
                    case LiveUpload::State::Starting:
                        return {Tone::Info, "Starting the stream", detail, true};
                    case LiveUpload::State::Live:
                        return {Tone::Success, "Streaming this match", nullptr, true};
                    case LiveUpload::State::Retrying:
                        return {Tone::Warning, "Stream interrupted", detail, true};
                    case LiveUpload::State::Idle:
                    case LiveUpload::State::Ended:
                    case LiveUpload::State::Failed:
                        break;
                }
                if (problem) return {Tone::Warning, "Not streaming", problem};
                if (status.state == LiveUpload::State::Failed) return {Tone::Danger, "Streaming stopped", detail};
                if (status.startAsked) return {Tone::Info, "Starting the stream", nullptr, true};
                if (status.state == LiveUpload::State::Ended) return {Tone::Neutral, "Not streaming", "The last match was streamed whole."};
                return {Tone::Neutral, "Not streaming", status.inMatch ? nullptr : "You can start once a match begins."};
            }

            // The sheet's choices, from the last stream started. They stay as it fades out.
            struct StartDraft {
                bool open = false;
                char password[128] = {};
                float delay = 0;
                int shownTo = 0;
            };
            StartDraft startDraft;

            void OpenStartSheet() {
                const auto settings = LiveUpload::Current();
                startDraft = {};
                startDraft.open = true;
                Fill(startDraft.password, settings.password);
                startDraft.delay = static_cast<float>(settings.delaySeconds);
                startDraft.shownTo = settings.listed ? 0 : 1;
            }

            // The delay as a dial, and beside it who gets to watch.
            void StartSheetSettings(StartDraft& draft) {
                const ImVec2 at = ImGui::GetCursorScreenPos();
                const float width = ImGui::GetContentRegionAvail().x;
                const float dial = UiWidgets::DialSize().x;
                const auto delayText = [](float value, char* buffer, std::size_t size) { std::snprintf(buffer, size, "%d s", static_cast<int>(std::lround(value))); };
                UiWidgets::BeginRegion(at, dial);
                UiWidgets::BeginDials(1);
                UiWidgets::DialAmount("liveDelay", "Delay", &draft.delay, 0, static_cast<float>(LiveUpload::MostDelaySeconds), delayText, "How far behind the match viewers are, so opponents can't use what they see.");
                UiWidgets::EndDials();
                const float dialFoot = UiWidgets::EndRegion();

                const char* const visibility[] = {"Listed", "Link only"};
                const float column = UiWidgets::RingWordsWidth(visibility, 2);
                const float left = at.x + dial + Px(18);
                UiWidgets::BeginRegion({left, at.y + Px(8)}, at.x + width - left);
                UiWidgets::BeginRow("Shown to", "Listed matches show on Wolper Live's front page to everyone signed in there.", column);
                UiWidgets::RingWords("liveVisibility", visibility, 2, &draft.shownTo);
                UiWidgets::EndRow();
                UiWidgets::BeginRow("Viewing password", "Everyone watching needs it. Leave it empty for none.", column);
                UiWidgets::TextField("##livePassword", "None", draft.password, sizeof(draft.password), ImGuiInputTextFlags_Password, column);
                UiWidgets::EndRow();
                const float foot = (std::max)(dialFoot, UiWidgets::EndRegion());
                ImGui::SetCursorScreenPos(at);
                ImGui::Dummy({width, foot - at.y});
            }

            // Asks what viewers get as a stream starts; the answers are kept for the next one.
            void StartSheet() {
                // A match that ends meanwhile takes the sheet with it.
                if (startDraft.open && !LiveUpload::Read().inMatch) startDraft.open = false;
                if (!SetupSheet::Begin("startStream", startDraft.open, "Start streaming", std::round(ImGui::GetFontSize() * 38.0f))) return;
                StartSheetSettings(startDraft);
                GroupGap();
                const SheetAnswer answer = SheetButtons("Start streaming");
                SetupSheet::End();
                if (!startDraft.open || answer == SheetAnswer::None) return;
                startDraft.open = false;
                if (answer == SheetAnswer::Cancel) return;

                auto settings = LiveUpload::Current();
                settings.password = startDraft.password;
                settings.delaySeconds = static_cast<int>(std::lround(startDraft.delay));
                settings.listed = startDraft.shownTo == 0;
                LiveUpload::Set(std::move(settings));
                LiveUpload::Start();
            }

            // A dot sending to both sides.
            void BroadcastIcon(ImDrawList* draw, ImVec2 center, float size, ImU32 color, int) {
                constexpr float Reach = IM_PI * 0.25f;
                draw->AddCircleFilled(center, size * 0.26f, color, 16);
                for (const float radius : {size * 0.68f, size * 1.12f})
                    for (const float side : {0.0f, IM_PI}) {
                        draw->PathArcTo(center, radius, side - Reach, side + Reach, 12);
                        draw->PathStroke(color, 0, size * IconLine);
                    }
            }

            // What the stream is doing, with what else can be done about it.
            void StreamStatus(const LiveUpload::Status& status, const char* problem, bool streaming) {
                const StreamLine line = DescribeStream(status, problem);
                UiWidgets::StatusLine(line.tone, line.text, line.detail, line.pulse);
                const bool retry = status.canRetry && !problem;
                if (!retry && status.watchUrl.empty()) return;
                GroupGap();
                ImGui::Indent(OverlayMenuTheme::Metrics::RevealIndent);
                if (retry && UiWidgets::SmallButton(streaming ? "Retry now" : "Retry")) LiveUpload::Retry();
                if (!status.watchUrl.empty()) {
                    if (retry) ImGui::SameLine();
                    if (UiWidgets::CopyButton("Copy watch link")) ImGui::SetClipboardText(status.watchUrl.c_str());
                    if (ImGui::IsItemHovered()) UiWidgets::Tooltip("The page of the last match streamed.");
                }
                ImGui::Unindent(OverlayMenuTheme::Metrics::RevealIndent);
            }

            // On while this match streams. Only a match being played can start it.
            void YourStream(bool recording) {
                const auto status = LiveUpload::Read();
                const char* const problem = !recording ? "Record matches is off in Settings." : LiveUpload::Problem(LiveUpload::Current());
                const bool streaming = status.startAsked || status.state == LiveUpload::State::Starting || status.state == LiveUpload::State::Live || status.state == LiveUpload::State::Retrying;

                UiWidgets::BeginRings("Your stream");
                ImGui::Dummy({0, Px(4)});
                const ImVec2 at = ImGui::GetCursorScreenPos();
                const float width = ImGui::GetContentRegionAvail().x;
                const ImVec2 dial = UiWidgets::DialSize();
                UiWidgets::BeginRegion(at, dial.x);
                UiWidgets::BeginDials(1);
                bool on = streaming;
                // The sheet that starts one shows on this page only, so the menu search can't open it.
                ImGui::BeginDisabled(!streaming && (problem != nullptr || !status.inMatch || UiWidgets::ReadingForSearch()));
                if (UiWidgets::DialSwitch("Stream this match", BroadcastIcon, 0, &on, "Streams the match being played, from its start, to Wolper Live. Others watch it there or in Wolper, as far behind as the delay.")) {
                    if (streaming)
                        LiveUpload::Stop();
                    else
                        OpenStartSheet();
                }
                ImGui::EndDisabled();
                UiWidgets::EndDials();
                const float dialFoot = UiWidgets::EndRegion();

                const float left = at.x + dial.x + Px(4);
                UiWidgets::BeginRegion({left, at.y + Px(20)}, at.x + width - left);
                StreamStatus(status, problem, streaming);
                const float foot = (std::max)(dialFoot, UiWidgets::EndRegion());
                ImGui::SetCursorScreenPos(at);
                ImGui::Dummy({width, foot - at.y});
                UiWidgets::EndRings();
            }

            void TokenCheckLine(LiveUpload::TokenCheck check) {
                using UiWidgets::Tone;
                switch (check) {
                    case LiveUpload::TokenCheck::Unchecked:
                        break;
                    case LiveUpload::TokenCheck::Checking:
                        UiWidgets::StatusLine(Tone::Info, "Testing your token", nullptr, true);
                        break;
                    case LiveUpload::TokenCheck::Works:
                        UiWidgets::StatusLine(Tone::Success, "Your token works");
                        break;
                    case LiveUpload::TokenCheck::Refused:
                        UiWidgets::StatusLine(Tone::Warning, "Invalid token");
                        break;
                    case LiveUpload::TokenCheck::Unreachable:
                        UiWidgets::StatusLine(Tone::Warning, "Couldn't reach Wolper Live", "Try again in a moment.");
                        break;
                }
            }

            void Account() {
                static char token[128] = {};
                // Each edit is stored at once, so the field only differs from the settings when they were loaded or reset.
                auto settings = LiveUpload::Current();
                Fill(token, settings.token);
                const auto check = LiveUpload::CheckedToken();

                UiWidgets::BeginRings("Wolper Live account");
                const auto input = NamedField("Personal token", "From your account page on wolper-live.shirolabs.dev. Making a new one there ends this one.", "##liveToken", "wlp_...", token, ImGuiInputTextFlags_Password, "Test", token[0] != '\0' && check != LiveUpload::TokenCheck::Checking);
                if (input.changed) {
                    settings.token = token;
                    LiveUpload::Set(std::move(settings));
                }
                if (input.pressed) LiveUpload::CheckToken();
                if (check != LiveUpload::TokenCheck::Unchecked) GroupGap();
                TokenCheckLine(check);
                UiWidgets::EndRings();
            }

            // The watch link of the match followed from this page, and of the one whose password is being asked for.
            std::string followedLink;
            std::string askingPassword;
            char watchPassword[128] = {};

            bool Following(const LiveWatch::Status& status) {
                return status.state == LiveWatch::State::Connecting || status.state == LiveWatch::State::Waiting || status.state == LiveWatch::State::Watching;
            }

            bool AskingPassword(const std::string& link, const LiveWatch::Status& status) {
                if (link.empty()) return false;
                return askingPassword == link || (followedLink == link && status.state == LiveWatch::State::NeedsPassword);
            }

            void Follow(const std::string& link, const char* password) {
                LiveWatch::Start(link, password);
                followedLink = link;
                askingPassword.clear();
                watchPassword[0] = '\0';
                openFollowed = true;
            }

            void StopFollowing() {
                LiveWatch::Stop();
                followedLink.clear();
                askingPassword.clear();
            }

            bool FollowShows(const std::string& link, const LiveWatch::Status& status) {
                return AskingPassword(link, status) || (!link.empty() && followedLink == link && status.state != LiveWatch::State::Idle);
            }

            // How the match followed from `link` is going, or the password it asks for.
            void FollowRows(const std::string& link, const LiveWatch::Status& status) {
                using UiWidgets::Tone;
                const char* const detail = status.detail.empty() ? nullptr : status.detail.c_str();
                if (AskingPassword(link, status)) {
                    if (NamedField("Viewing password", nullptr, "##watchPassword", "", watchPassword, ImGuiInputTextFlags_Password, "Watch", watchPassword[0] != '\0').pressed) Follow(link, watchPassword);
                    // A wrong password, or too many of them.
                    if (followedLink == link && detail) {
                        GroupGap();
                        UiWidgets::StatusLine(Tone::Warning, detail);
                    }
                    return;
                }
                if (link.empty() || followedLink != link) return;

                switch (status.state) {
                    case LiveWatch::State::Idle:
                    case LiveWatch::State::NeedsPassword:
                        break;
                    case LiveWatch::State::Connecting:
                        UiWidgets::StatusLine(Tone::Info, "Connecting", detail, true);
                        break;
                    case LiveWatch::State::Waiting:
                        UiWidgets::StatusLine(Tone::Info, "Waiting for the match to reach viewers", nullptr, true);
                        break;
                    case LiveWatch::State::Watching:
                        UiWidgets::StatusLine(Tone::Success, "Following on Replay", nullptr, true);
                        break;
                    case LiveWatch::State::Ended:
                        UiWidgets::StatusLine(Tone::Neutral, "The match is over", detail);
                        break;
                    case LiveWatch::State::Failed:
                        UiWidgets::StatusLine(Tone::Danger, "Can't watch this match", detail);
                        break;
                }
            }

            void WatchByLink(const LiveWatch::Status& status) {
                static char link[512] = {};
                const std::string typed = link;
                const bool following = followedLink == typed && Following(status);
                const char* const button = following ? "Stop" : "Watch";
                const bool enabled = following || link[0] != '\0';

                UiWidgets::BeginRings("Watch by link", "For a match that isn't listed.");
                // The title names the field on the page. The search needs a row of its own.
                const FieldInput input = UiWidgets::ReadingForSearch() ? NamedField("Watch link", nullptr, "##watchLink", "", link, 0, button, enabled) : FieldAndButton("##watchLink", "https://wolper-live.shirolabs.dev/s/...", link, 0, button, enabled, ImGui::GetContentRegionAvail().x);
                if (input.pressed) {
                    if (following)
                        StopFollowing();
                    else
                        Follow(typed, "");
                }
                if (FollowShows(typed, status)) {
                    GroupGap();
                    FollowRows(typed, status);
                }
                UiWidgets::EndRings();
            }

            // Who streams, on which map and for how many, with the button that opens it at the end. A narrow list has the
            // map and the viewers under the name.
            struct LiveColumns {
                // The map starts at the page's next column, `nextColumn` from the list's left.
                LiveColumns(float listWidth, float nextColumn) : width(listWidth), wide(listWidth >= Px(430)), mapX(nextColumn) {
                    button = (std::max)({UiWidgets::ButtonWidth("Watch"), UiWidgets::ButtonWidth("Stop"), UiWidgets::ButtonWidth("Cancel")});
                    buttonX = width - button;
                    viewersRight = buttonX - Px(32);
                    nameWidth = (wide ? mapX : buttonX) - Px(16);
                }

                float width = 0;
                bool wide = false;
                float mapX = 0;
                float button = 0;
                float buttonX = 0;
                float viewersRight = 0;
                float nameWidth = 0;
            };

            void ListedRow(const LiveWatch::ListedMatch& match, const LiveWatch::Status& status, const LiveColumns& columns) {
                constexpr float DetailScale = 0.86f;
                const std::string link = LiveWatch::LinkOf(match.id);
                const bool following = followedLink == link && Following(status);
                const bool asking = AskingPassword(link, status);
                const std::string name = match.title.empty() ? "Match" : StreamerMode::PlayerName(match.title);
                const std::string map = match.needsPassword ? "Needs a password" : match.map.empty() ? std::string() : DisplayMapName(match.map);
                const std::string viewers = match.viewers > 0 ? std::to_string(match.viewers) + " watching" : std::string();

                const ImVec2 at = ImGui::GetCursorScreenPos();
                const float line = ImGui::GetTextLineHeight();
                const float frame = ImGui::GetFrameHeight();
                const float height = Px(42);
                const float textY = std::round(at.y + (height - line) * 0.5f);
                Hairline(at, columns.width);
                if (columns.wide) {
                    TextAt({at.x, textY}, columns.nameWidth, name, Palette::Text, true);
                    TextAt({at.x + columns.mapX, textY}, columns.viewersRight - columns.mapX - Px(90), map, Palette::TextMuted);
                    RightText(at.x + columns.viewersRight, textY, viewers, Palette::TextMuted);
                } else {
                    const std::string detail = map + (map.empty() || viewers.empty() ? "" : "  \xC2\xB7  ") + viewers;
                    const float block = detail.empty() ? line : line * (1 + DetailScale) + Px(2);
                    const float top = std::round(at.y + (height - block) * 0.5f);
                    TextAt({at.x, top}, columns.nameWidth, name, Palette::Text, true);
                    TextAt({at.x, top + line + Px(2)}, columns.nameWidth, detail, Palette::TextMuted, false, DetailScale);
                }
                if (TextWidth(name, true) > columns.nameWidth) HoverTooltip(at, {columns.nameWidth, height}, name);

                ImGui::PushID(match.id.c_str());
                ImGui::SetCursorScreenPos({at.x + columns.buttonX, std::round(at.y + (height - frame) * 0.5f)});
                if (UiWidgets::Button(following ? "Stop" : asking ? "Cancel" : "Watch", {columns.button, frame})) {
                    if (following || asking)
                        StopFollowing();
                    else if (match.needsPassword)
                        askingPassword = link;
                    else
                        Follow(link, "");
                }

                float foot = at.y + height;
                if (FollowShows(link, status)) {
                    UiWidgets::BeginRegion({at.x, foot}, (std::min)(columns.buttonX, Px(300)));
                    FollowRows(link, status);
                    foot = UiWidgets::EndRegion() + Px(10);
                }
                ImGui::PopID();
                ImGui::SetCursorScreenPos(at);
                ImGui::Dummy({columns.width, foot - at.y});
            }

            // What stands in the list's place while there is none.
            bool NoLiveMatches(const LiveWatch::Listing& listing, ImVec2 size) {
                const auto say = [size](const char* title, const char* body) {
                    UiWidgets::EmptyState(title, body, nullptr, size);
                    return true;
                };

                switch (listing.state) {
                    case LiveWatch::ListState::NoToken:
                        return say("Sign in to see live matches", "Add your personal token under Wolper Live account.");
                    case LiveWatch::ListState::Loading:
                        return say("Looking for live matches", nullptr);
                    case LiveWatch::ListState::InvalidToken:
                        return say("Invalid token", "Wolper Live doesn't take your personal token.");
                    case LiveWatch::ListState::Unreachable:
                        return say("Couldn't reach Wolper Live", "Trying again.");
                    case LiveWatch::ListState::Ready:
                        break;
                }
                return listing.matches.empty() && say("No one is streaming right now", "Matches streamed for everyone show up here.");
            }

            void LiveMatches(const LiveWatch::Status& status, ImVec2 at, ImVec2 size, float nextColumn) {
                UiWidgets::BeginRegion(at, size.x);
                UiWidgets::BeginRings("Live matches", "Matches streamed to Wolper Live for everyone. Watch opens one on Replay and follows it as it arrives.");
                const float height = at.y + size.y - ImGui::GetCursorScreenPos().y;
                const auto listing = LiveWatch::Listed();
                if (!NoLiveMatches(*listing, {size.x, height})) {
                    const LiveColumns columns(size.x - ScrollGutter(), nextColumn);
                    if (BeginScrollList("##liveMatches", height)) {
                        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {ImGui::GetStyle().ItemSpacing.x, 0});
                        for (const auto& match : listing->matches)
                            ListedRow(match, status, columns);
                        ImGui::PopStyleVar();
                    }
                    EndScrollList();
                }
                UiWidgets::EndRings();
                UiWidgets::EndRegion();
            }
        } // namespace

        // What can be done stands first in the first column, then the account it needs; the live matches fill the rest.
        void StreamingPage(bool recording) {
            const auto watching = LiveWatch::Read();
            const UiWidgets::Grid grid = UiWidgets::PageGrid();
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const float width = ImGui::GetContentRegionAvail().x;
            const float room = UiWidgets::PageRoom();
            UiWidgets::BeginRegion(at, grid.column);
            UiWidgets::BeginGroups(1);
            YourStream(recording);
            WatchByLink(watching);
            Account();
            UiWidgets::EndGroups();
            const float foot = UiWidgets::EndRegion();

            // Read for the menu search, the list would ask the server and offer strangers' names as settings.
            if (UiWidgets::ReadingForSearch()) return;
            const bool beside = grid.columns > 1;
            const ImVec2 listAt = beside ? ImVec2(at.x + grid.column + grid.gap, at.y) : ImVec2(at.x, foot + grid.gap);
            const float listHeight = (std::max)(Px(160), at.y + room - listAt.y);
            LiveMatches(watching, listAt, {at.x + width - listAt.x, listHeight}, grid.column + grid.gap);
            ImGui::SetCursorScreenPos(at);
            ImGui::Dummy({width, (std::max)(foot, listAt.y + listHeight) - at.y});
            StartSheet();
        }

        namespace {
            enum DuringMatch {
                Quiet,
                Highlights,
                Everything,
                YourMix
            };

            struct Shown {
                bool rivals;
                bool report;
                bool deathRecap;
                bool roundCard;
                bool killcam;
                bool potg;
                bool potr;

                bool operator==(const Shown&) const = default;
            };

            Shown CurrentShown() {
                return {ShowRivals(), ShowReport(), ShowDeathRecap(), ShowRoundCard(), ShowKillcam(), ShowPlayOfTheGame(), ShowPlayOfTheRound()};
            }

            void Apply(const Shown& shown) {
                SetShowRivals(shown.rivals);
                SetShowReport(shown.report);
                SetShowDeathRecap(shown.deathRecap);
                SetShowRoundCard(shown.roundCard);
                SetShowKillcam(shown.killcam);
                SetShowPlayOfTheGame(shown.potg);
                SetShowPlayOfTheRound(shown.potr);
            }

            // Everything is what a new install starts with; the death recap and round card stay extras in Settings.
            constexpr Shown Presets[] = {
                {false, false, false, false, false, false, false},
                {false, false, false, false, true, true, true},
                {true, true, false, false, true, true, true},
            };

            int CurrentDuring() {
                const Shown shown = CurrentShown();
                for (int index = 0; index < static_cast<int>(std::size(Presets)); ++index)
                    if (Presets[index] == shown) return index;
                return YourMix;
            }

            // Two cards, one over the other.
            void CardsIcon(ImDrawList* draw, ImVec2 center, float size, ImU32 color) {
                draw->AddRect({center.x - size * 0.45f, center.y - size * 0.95f}, {center.x + size * 1.1f, center.y + size * 0.2f}, color, size * 0.2f, 0, size * IconLine);
                draw->AddRectFilled({center.x - size * 1.1f, center.y - size * 0.2f}, {center.x + size * 0.45f, center.y + size * 0.95f}, color, size * 0.2f);
            }

            void DuringIcon(ImDrawList* draw, ImVec2 center, float size, ImU32 color, int during) {
                switch (during) {
                    case Quiet:
                        RecordIcon(draw, center, size, color, 0);
                        break;
                    case Highlights:
                        StarIcon(draw, center, size, color, 0);
                        break;
                    case Everything:
                        CardsIcon(draw, center, size, color);
                        break;
                    default:
                        DotsIcon(draw, center, size, color);
                        break;
                }
            }

            void CameraIcon(ImDrawList* draw, ImVec2 center, float size, ImU32 color) {
                const float lens = center.x + size * 0.38f;
                draw->AddRectFilled({center.x - size * 1.15f, center.y - size * 0.7f}, {lens, center.y + size * 0.7f}, color, size * 0.25f);
                draw->AddTriangleFilled({lens + size * 0.15f, center.y}, {center.x + size * 1.15f, center.y - size * 0.6f}, {center.x + size * 1.15f, center.y + size * 0.6f}, color);
            }

            void PlayCameraIcon(ImDrawList* draw, ImVec2 center, float size, ImU32 color, int camera) {
                switch (camera) {
                    case 0:
                        EyeIcon(draw, center, size, color, 0);
                        break;
                    case 1:
                        EyeIcon(draw, {center.x - size * 0.5f, center.y - size * 0.55f}, size * 0.66f, color, 0);
                        CameraIcon(draw, {center.x + size * 0.5f, center.y + size * 0.55f}, size * 0.66f, color);
                        break;
                    case 2:
                        CameraIcon(draw, center, size, color);
                        break;
                    default:
                        DotsIcon(draw, center, size, color);
                        break;
                }
            }

            struct SetupChoice {
                const char* id;
                const char* title;
                const char* detail;
                int value;
            };

            // One row of dials. Returns the picked value, or -1.
            int ChoiceRow(const char* title, std::span<const SetupChoice> choices, int selected, UiWidgets::TileIconFn icon) {
                UiWidgets::SubHeader(title);
                ImGui::Dummy({0, 4});
                UiWidgets::BeginDials(static_cast<int>(choices.size()), true);
                int picked = -1;
                for (const SetupChoice& choice : choices) {
                    UiWidgets::DialContent content;
                    content.icon = icon;
                    content.iconValue = choice.value;
                    content.detail = choice.detail;
                    if (UiWidgets::DialOption(choice.id, choice.title, content, nullptr, choice.value == selected)) picked = choice.value;
                }
                UiWidgets::EndDials();
                ImGui::Dummy({0, std::round(ImGui::GetFontSize() * 0.6f)});
                return picked;
            }
        } // namespace

        void SetupSheetPanel() {
            // What the player had when the sheet opened stays a choice, so trying the others never loses it.
            static std::optional<Shown> start;
            static int startCamera = 0;
            if (!SetupSheet::Begin("matchLedgerSetup", !setupDone.load(std::memory_order_relaxed), "Set up Match Ledger", std::round(ImGui::GetFontSize() * 40.0f))) {
                start.reset();
                return;
            }
            if (!start) {
                start = CurrentShown();
                startCamera = PlayCamera();
            }

            constexpr SetupChoice during[] = {
                {"quiet", "Quiet", "Only recording", Quiet},
                {"highlights", "Highlights", "Killcam and plays", Highlights},
                {"everything", "Everything", "Plus match cards", Everything},
                {"yourMix", "Your choice", nullptr, YourMix},
            };
            const bool hadMix = std::find(std::begin(Presets), std::end(Presets), *start) == std::end(Presets);
            const int pickedDuring = ChoiceRow("During a match", std::span(during).first(hadMix ? 4 : 3), CurrentDuring(), DuringIcon);
            if (pickedDuring >= 0) Apply(pickedDuring == YourMix ? *start : Presets[pickedDuring]);

            constexpr SetupChoice cameras[] = {
                {"firstPerson", "First person", "Their own view", 0},
                {"mixed", "Mixed", "Both, cut together", 1},
                {"cinematic", "Cinematic", "Moving camera", 2},
                {"random", "Random", "A new one each time", 3},
            };
            const int pickedCamera = ChoiceRow("Play of the game", std::span(cameras).first(startCamera == 3 ? 4 : 3), PlayCamera(), PlayCameraIcon);
            if (pickedCamera >= 0) SetPlayCamera(pickedCamera);

            const float buttonWidth = std::round(ImGui::GetFontSize() * 7.0f);
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - buttonWidth);
            if (UiWidgets::Button("Done", {buttonWidth, ImGui::GetFrameHeight()}, UiWidgets::ButtonKind::Primary)) setupDone.store(true, std::memory_order_relaxed);
            SetupSheet::End();
        }
#else
        // The browser viewer shows nothing over a game.
        void SetupSheetPanel() {}
#endif

    } // namespace Detail

    using namespace Detail;

    bool SetupDone() {
        return setupDone.load(std::memory_order_relaxed);
    }

    void SetSetupDone(bool done) {
        setupDone.store(done, std::memory_order_relaxed);
    }

    bool ShowDeathRecap() {
        return showDeathRecap.load(std::memory_order_relaxed);
    }

    bool ShowRoundCard() {
        return showRoundCard.load(std::memory_order_relaxed);
    }

    bool ShowRivals() {
        return showRivals.load(std::memory_order_relaxed);
    }

    bool ShowReport() {
        return showReport.load(std::memory_order_relaxed);
    }

    void SetShowRivals(bool show) {
        showRivals.store(show, std::memory_order_relaxed);
    }

    void SetShowReport(bool show) {
        showReport.store(show, std::memory_order_relaxed);
    }

    void SetShowDeathRecap(bool show) {
        showDeathRecap.store(show, std::memory_order_relaxed);
    }

    void SetShowRoundCard(bool show) {
        showRoundCard.store(show, std::memory_order_relaxed);
    }

    bool ShowKillcam() {
        return showKillcam.load(std::memory_order_relaxed);
    }

    void SetShowKillcam(bool show) {
        showKillcam.store(show, std::memory_order_relaxed);
    }

    bool ShowPlayOfTheGame() {
        return showPotg.load(std::memory_order_relaxed);
    }

    void SetShowPlayOfTheGame(bool show) {
        showPotg.store(show, std::memory_order_relaxed);
    }

    bool ShowPlayOfTheRound() {
        return showPotr.load(std::memory_order_relaxed);
    }

    void SetShowPlayOfTheRound(bool show) {
        showPotr.store(show, std::memory_order_relaxed);
    }

    int PlayCamera() {
        return playCamera.load(std::memory_order_relaxed);
    }

    void SetPlayCamera(int camera) {
        playCamera.store(std::clamp(camera, 0, 3), std::memory_order_relaxed);
    }

    int PlayIntro() {
        return playIntro.load(std::memory_order_relaxed);
    }

    void SetPlayIntro(int intro) {
        playIntro.store(std::clamp(intro, 0, 2), std::memory_order_relaxed);
    }

    bool EnemiesThroughWalls() {
        return enemiesThroughWalls.load(std::memory_order_relaxed);
    }

    void SetEnemiesThroughWalls(bool on) {
        enemiesThroughWalls.store(on, std::memory_order_relaxed);
    }

    bool ShowRings() {
        return showRings.load(std::memory_order_relaxed);
    }

    void SetShowRings(bool show) {
        showRings.store(show, std::memory_order_relaxed);
    }

    float FreeFieldOfView() {
        return freeFieldOfView.load(std::memory_order_relaxed);
    }

    void SetFreeFieldOfView(float degrees) {
        freeFieldOfView.store(std::clamp(degrees, NarrowestFreeFieldOfView, WidestFreeFieldOfView), std::memory_order_relaxed);
    }

    bool AsTheySawIt() {
        return asTheySawIt.load(std::memory_order_relaxed);
    }

    void SetAsTheySawIt(bool on) {
        asTheySawIt.store(on, std::memory_order_relaxed);
    }

    ClipSettings ClipExportSettings() {
        return {clipSize.load(std::memory_order_relaxed), clipRate.load(std::memory_order_relaxed), clipUnderLimit.load(std::memory_order_relaxed), clipLimit.load(std::memory_order_relaxed), clipHud.load(std::memory_order_relaxed)};
    }

    void SetClipExportSettings(const ClipSettings& settings) {
        clipSize.store(std::clamp(settings.size, 0, 3), std::memory_order_relaxed);
        clipRate.store(std::clamp(settings.rate, 0, 2), std::memory_order_relaxed);
        clipUnderLimit.store(settings.underLimit, std::memory_order_relaxed);
        clipLimit.store(std::clamp(settings.limit, 1, 9999), std::memory_order_relaxed);
        clipHud.store(settings.hud, std::memory_order_relaxed);
    }

} // namespace MatchLedger::Ui
