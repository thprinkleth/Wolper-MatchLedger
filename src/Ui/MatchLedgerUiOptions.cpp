#include "Ui/MatchLedgerUi.h"
#include "Ui/MatchLedgerUiCommon.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <optional>
#include <string>

#include "Assets/MatchLedgerGameFiles.h"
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
            void AtomicSwitch(const char* label, std::atomic<bool>& setting, const char* help = nullptr) {
                bool value = setting.load(std::memory_order_relaxed);
                if (UiWidgets::SwitchRow(label, &value, help)) setting.store(value, std::memory_order_relaxed);
            }

            void MatchCardsSection() {
                UiWidgets::BeginSection("Match cards", "Each card shows by itself at its moment, for up to 10 seconds.");
                AtomicSwitch("Players you know", showRivals, "Before the match starts: who here you have played with or against.");
                AtomicSwitch("Death recap", showDeathRecap, "While you are dead: who killed you and what hit you.");
                AtomicSwitch("Round summary", showRoundCard, "Between rounds: the score and the round's totals.");
                AtomicSwitch("Match report", showReport, "After the match: the result and your highlights.");
                UiWidgets::EndSection();
            }

#ifdef _WIN32
            template<std::size_t Size>
            void Fill(char (&buffer)[Size], const std::string& text) {
                if (text != buffer) std::snprintf(buffer, Size, "%s", text.c_str());
            }

            struct FieldRowInput {
                bool changed = false;
                bool pressed = false;
            };

            // A text field with a button beside it, as the row's control.
            template<std::size_t Size>
            FieldRowInput FieldButtonRow(const char* label, const char* help, const char* id, const char* hint, char (&buffer)[Size], ImGuiInputTextFlags flags, const char* button, bool enabled) {
                const float spacing = std::round(ImGui::GetFontSize() * 0.5f);
                const float width = (std::min)(ImGui::GetContentRegionAvail().x * 0.6f, ImGui::GetFontSize() * 16);
                FieldRowInput input;
                UiWidgets::BeginRow(label, help, width);
                input.changed = UiWidgets::TextField(id, hint, buffer, Size, flags, width - spacing - UiWidgets::ButtonWidth(button));
                ImGui::SameLine(0, spacing);
                ImGui::BeginDisabled(!enabled);
                input.pressed = UiWidgets::Button(button);
                ImGui::EndDisabled();
                UiWidgets::EndRow();
                return input;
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

            const ImGuiID StartSheetId = ImHashStr("##matchLedgerStartStream");

            // The sheet's choices, from the last stream started, until it is closed.
            struct StartDraft {
                char password[128] = {};
                float delay = 0;
                int shownTo = 0;
            };
            std::optional<StartDraft> startDraft;

            void OpenStartSheet() {
                const auto settings = LiveUpload::Current();
                StartDraft draft;
                Fill(draft.password, settings.password);
                draft.delay = static_cast<float>(settings.delaySeconds);
                draft.shownTo = settings.listed ? 0 : 1;
                startDraft = draft;
                ImGui::OpenPopupEx(StartSheetId);
            }

            void StartSheetRows(StartDraft& draft) {
                const char* const visibility[] = {"Listed", "Link only"};
                UiWidgets::SegmentedRow("liveVisibility", "Shown to", visibility, 2, &draft.shownTo, "Listed matches show on Wolper Live's front page to everyone signed in there.");
                // The list's control column, which a text field doesn't take by itself.
                const float column = ImGui::GetItemRectSize().x;
                UiWidgets::BeginRow("Viewing password", "Everyone watching needs it. Leave it empty for none.", column);
                UiWidgets::TextField("##livePassword", "None", draft.password, sizeof(draft.password), ImGuiInputTextFlags_Password, column);
                UiWidgets::EndRow();
                const auto delayText = [](float value, char* buffer, std::size_t size) { std::snprintf(buffer, size, "%d s", static_cast<int>(std::lround(value))); };
                UiWidgets::SliderRow("liveDelay", "Delay", &draft.delay, 0, static_cast<float>(LiveUpload::MostDelaySeconds), delayText, "How far behind the match viewers are, so opponents can't use what they see.");
            }

            // Asks what viewers get as a stream starts; the answers are kept for the next one.
            void StartSheet() {
                if (!ImGui::IsPopupOpen(StartSheetId, ImGuiPopupFlags_AnyPopupLevel)) {
                    startDraft.reset();
                    return;
                }

                const ImVec2 display = ImGui::GetIO().DisplaySize;
                const float font = ImGui::GetFontSize();
                const float frame = ImGui::GetFrameHeight();
                const float pad = std::round(font * 1.5f);
                const float width = std::round((std::min)(font * 34.0f, display.x - 32.0f));
                const float appear = OverlayMenuTheme::AppearAnimation(StartSheetId, 16.0f);
                // Centred on the height it had last frame; the sheet fades in over the first.
                static float lastHeight = 0;

                ImGui::SetNextWindowPos({0, 0});
                ImGui::SetNextWindowSize(display);
                ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * appear);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
                ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 0);
                constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoNav;
                const bool shown = ImGui::BeginPopupEx(StartSheetId, flags);
                ImGui::PopStyleVar(2);
                if (!shown) {
                    ImGui::PopStyleVar();
                    return;
                }
                // Esc in the password field only leaves the field. A match that ends meanwhile takes the sheet with it.
                if (!startDraft || !LiveUpload::Read().inMatch || (!ImGui::GetIO().WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Escape, false))) {
                    startDraft.reset();
                    ImGui::CloseCurrentPopup();
                    ImGui::EndPopup();
                    ImGui::PopStyleVar();
                    return;
                }

                ImDrawList* draw = ImGui::GetWindowDrawList();
                draw->AddRectFilled({0, 0}, display, ImGui::GetColorU32(IM_COL32(0, 0, 0, 150)));
                const float lift = OverlayMenuTheme::ReduceMotion() ? 0.0f : (1.0f - appear) * 12.0f;
                const ImVec2 minimum{std::floor((display.x - width) * 0.5f), std::floor((std::max)(16.0f, (display.y - lastHeight) * 0.5f) + lift)};
                ImGui::SetCursorScreenPos(minimum);
                // The window's own surface, so the list on it reads as one on a page.
                ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(Palette::WindowBg));
                ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(Palette::Rim));
                ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, Metrics::WindowRounding);
                ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {pad, pad});
                ImGui::BeginChild("##startSheet", {width, 0}, ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
                ImGui::PopStyleVar(3);
                ImGui::PopStyleColor(2);

                ImGui::PushFont(StrongFont(), font * 1.3f);
                ImGui::TextUnformatted("Start streaming");
                ImGui::PopFont();
                ImGui::Dummy({0, font * 0.4f});
                auto& draft = *startDraft;
                UiWidgets::BeginSection(nullptr);
                StartSheetRows(draft);
                UiWidgets::EndSection();
                ImGui::Dummy({0, font * 0.4f});

                const float inner = ImGui::GetContentRegionAvail().x;
                const float spacing = std::round(font * 0.6f);
                const float buttonWidth = std::floor((inner - spacing) * 0.5f);
                const bool cancel = UiWidgets::Button("Cancel", {buttonWidth, frame});
                ImGui::SameLine(0, spacing);
                const bool start = UiWidgets::Button("Start streaming", {inner - buttonWidth - spacing, frame}, UiWidgets::ButtonKind::Primary);
                ImGui::EndChild();

                lastHeight = ImGui::GetItemRectSize().y;
                UiWidgets::DrawShadow(draw, ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), Metrics::WindowRounding, 0.55f * ImGui::GetStyle().Alpha);

                if (start) {
                    auto settings = LiveUpload::Current();
                    settings.password = draft.password;
                    settings.delaySeconds = static_cast<int>(std::lround(draft.delay));
                    settings.listed = draft.shownTo == 0;
                    LiveUpload::Set(std::move(settings));
                    LiveUpload::Start();
                }
                if (start || cancel) {
                    startDraft.reset();
                    ImGui::CloseCurrentPopup();
                }
                ImGui::EndPopup();
                ImGui::PopStyleVar();
            }

            // The status, with the button that acts on it at its right: Stop for a stream that is going, Retry for one
            // that stopped, or Start, which only a match being played can take.
            void StreamStatusRow(const LiveUpload::Status& status, const char* problem) {
                const StreamLine line = DescribeStream(status, problem);
                const bool streaming = status.startAsked || status.state == LiveUpload::State::Starting || status.state == LiveUpload::State::Live || status.state == LiveUpload::State::Retrying;
                const char* button = "Start streaming";
                void (*action)() = OpenStartSheet;
                UiWidgets::ButtonKind kind = UiWidgets::ButtonKind::Primary;
                if (streaming) {
                    button = "Stop streaming";
                    action = LiveUpload::Stop;
                    kind = UiWidgets::ButtonKind::Secondary;
                } else if (status.canRetry && !problem) {
                    button = "Retry";
                    action = LiveUpload::Retry;
                }
                ImVec4 dot = ImGui::ColorConvertU32ToFloat4(UiWidgets::ToneColor(line.tone));
                if (line.pulse) dot.w *= 0.35f + 0.65f * (0.5f + 0.5f * std::sin(static_cast<float>(ImGui::GetTime()) * 3.0f));
                UiWidgets::BeginRow(line.text, nullptr, UiWidgets::ButtonWidth(button, kind), 0.0f, ImGui::ColorConvertFloat4ToU32(dot), line.detail);
                ImGui::BeginDisabled(action == OpenStartSheet && (problem != nullptr || !status.inMatch));
                if (UiWidgets::Button(button, ImVec2(0.0f, 0.0f), kind)) action();
                ImGui::EndDisabled();
                UiWidgets::EndRow();
            }

            void YourStreamSection(bool recording) {
                const auto status = LiveUpload::Read();
                const char* const problem = !recording ? "Record matches is off in Settings." : LiveUpload::Problem(LiveUpload::Current());

                UiWidgets::BeginSection("Your stream", "Start streams the match being played, from its start, to Wolper Live. Others watch it there or in Wolper, as far behind as the delay.");
                StreamStatusRow(status, problem);
                if (!status.watchUrl.empty() && UiWidgets::ButtonRow("Watch link", "Copy link", "The page of the last match streamed.")) ImGui::SetClipboardText(status.watchUrl.c_str());
                UiWidgets::EndSection();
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

            void AccountSection() {
                static char token[128] = {};
                // Each edit is stored at once, so the field only differs from the settings when they were loaded or reset.
                auto settings = LiveUpload::Current();
                Fill(token, settings.token);
                const auto check = LiveUpload::CheckedToken();

                UiWidgets::BeginSection("Wolper Live account");
                const auto input = FieldButtonRow("Personal token", "From your account page on wolper-live.shirolabs.dev. Making a new one there ends this one.", "##liveToken", "wlp_...", token, ImGuiInputTextFlags_Password, "Test", token[0] != '\0' && check != LiveUpload::TokenCheck::Checking);
                if (input.changed) {
                    settings.token = token;
                    LiveUpload::Set(std::move(settings));
                }
                if (input.pressed) LiveUpload::CheckToken();
                TokenCheckLine(check);
                UiWidgets::EndSection();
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

            // How the match followed from `link` is going, or the password it asks for. Indented under the row it
            // was started from.
            void FollowRows(const std::string& link, const LiveWatch::Status& status) {
                using UiWidgets::Tone;
                const char* const detail = status.detail.empty() ? nullptr : status.detail.c_str();
                if (AskingPassword(link, status)) {
                    if (FieldButtonRow("Viewing password", nullptr, "##watchPassword", "", watchPassword, ImGuiInputTextFlags_Password, "Watch", watchPassword[0] != '\0').pressed) Follow(link, watchPassword);
                    // A wrong password, or too many of them.
                    if (followedLink == link && detail) UiWidgets::StatusLine(Tone::Warning, detail);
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

            void ListedRow(const LiveWatch::ListedMatch& match, const LiveWatch::Status& status, float buttonWidth) {
                const std::string link = LiveWatch::LinkOf(match.id);
                const bool following = followedLink == link && Following(status);
                const bool asking = AskingPassword(link, status);
                std::string detail = match.needsPassword ? "Needs a password" : match.map.empty() ? std::string() : DisplayMapName(match.map);
                if (match.viewers > 0) detail += (detail.empty() ? "" : "  \xC2\xB7  ") + std::to_string(match.viewers) + " watching";

                const std::string title = match.title.empty() ? "Match" : StreamerMode::PlayerName(match.title);
                ImGui::PushID(match.id.c_str());
                UiWidgets::BeginRow(title.c_str(), nullptr, buttonWidth, 0.0f, 0, detail.empty() ? nullptr : detail.c_str());
                if (UiWidgets::Button(following ? "Stop" : asking ? "Cancel" : "Watch", {buttonWidth, ImGui::GetFrameHeight()})) {
                    if (following || asking)
                        StopFollowing();
                    else if (match.needsPassword)
                        askingPassword = link;
                    else
                        Follow(link, "");
                }
                UiWidgets::EndRow();
                ImGui::Indent(OverlayMenuTheme::Metrics::RevealIndent);
                FollowRows(link, status);
                ImGui::Unindent(OverlayMenuTheme::Metrics::RevealIndent);
                ImGui::PopID();
            }

            void LiveMatchesSection(const LiveWatch::Status& status) {
                using UiWidgets::Tone;
                UiWidgets::BeginSection("Live matches", "Matches streamed to Wolper Live for everyone. Watch opens one on Replay and follows it as it arrives.");
                // Read for the menu search, the list would ask the server and offer strangers' names as settings.
                if (UiWidgets::ReadingForSearch()) {
                    UiWidgets::EndSection();
                    return;
                }

                const auto listing = LiveWatch::Listed();
                switch (listing->state) {
                    case LiveWatch::ListState::NoToken:
                        UiWidgets::StatusLine(Tone::Neutral, "Add your personal token to see live matches");
                        break;
                    case LiveWatch::ListState::Loading:
                        UiWidgets::StatusLine(Tone::Info, "Looking for live matches", nullptr, true);
                        break;
                    case LiveWatch::ListState::InvalidToken:
                        UiWidgets::StatusLine(Tone::Warning, "Invalid token");
                        break;
                    case LiveWatch::ListState::Unreachable:
                        UiWidgets::StatusLine(Tone::Warning, "Couldn't reach Wolper Live", "Trying again.");
                        break;
                    case LiveWatch::ListState::Ready: {
                        if (listing->matches.empty()) UiWidgets::StatusLine(Tone::Neutral, "No one is streaming right now");
                        const float buttonWidth = (std::max)({UiWidgets::ButtonWidth("Watch"), UiWidgets::ButtonWidth("Stop"), UiWidgets::ButtonWidth("Cancel")});
                        for (const auto& match : listing->matches)
                            ListedRow(match, status, buttonWidth);
                        break;
                    }
                }
                UiWidgets::EndSection();
            }

            void WatchLinkSection(const LiveWatch::Status& status) {
                static char link[512] = {};
                UiWidgets::BeginSection("Watch by link", "For a match that isn't listed.");
                const std::string typed = link;
                const bool following = followedLink == typed && Following(status);
                if (FieldButtonRow("Watch link", nullptr, "##watchLink", "https://wolper-live.shirolabs.dev/s/...", link, 0, following ? "Stop" : "Watch", following || link[0] != '\0').pressed) {
                    if (following)
                        StopFollowing();
                    else
                        Follow(typed, "");
                }
                ImGui::Indent(OverlayMenuTheme::Metrics::RevealIndent);
                FollowRows(typed, status);
                ImGui::Unindent(OverlayMenuTheme::Metrics::RevealIndent);
                UiWidgets::EndSection();
            }
#endif

            void KillcamAndPlaysSection() {
                UiWidgets::BeginSection("Killcam and plays");
                AtomicSwitch("Killcam", showKillcam, "While you are dead, your last seconds through your killer's eyes. Click to skip.");
                AtomicSwitch("Play of the game", showPotg, "After the match. Click to skip.");
                AtomicSwitch("Play of the round", showPotr, "Back in spawn between rounds.");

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
                constexpr const char* cameraLabel = "Camera";
                constexpr const char* introLabel = "Intro";
                // Keep both controls beside their labels while there is room, lined up with each other.
                const float controlWidth = (std::max)(UiWidgets::SegmentedWidth(cameras, 4), UiWidgets::SegmentedWidth(intros, 3));
                const float labelRoom = (std::max)(ImGui::CalcTextSize(cameraLabel).x, ImGui::CalcTextSize(introLabel).x) + ImGui::GetFontSize() * 3.0f;
                const bool inlineRows = controlWidth + labelRoom <= ImGui::GetContentRegionAvail().x;
                const auto playRow = [&](const char* id, const char* label, const UiWidgets::Segment* segments, int count, int* selected, const char* help) {
                    if (!inlineRows) return UiWidgets::SegmentedRow(id, label, segments, count, selected, help);
                    UiWidgets::BeginRow(label, help, controlWidth);
                    const bool changed = UiWidgets::Segmented(id, segments, count, selected, controlWidth);
                    UiWidgets::EndRow();
                    return changed;
                };

                int camera = playCamera.load(std::memory_order_relaxed);
                if (playRow("playCamera", cameraLabel, cameras, 4, &camera, "Also for plays opened on Replay.")) playCamera.store(camera, std::memory_order_relaxed);
                int intro = playIntro.load(std::memory_order_relaxed);
                if (playRow("playIntro", introLabel, intros, 3, &intro, nullptr)) playIntro.store(intro, std::memory_order_relaxed);
                UiWidgets::EndSection();
            }

            void RecordingSection(bool* recording) {
                UiWidgets::BeginSection("Recording");
                if (UiWidgets::SwitchRow("Record matches", recording, "Saved matches stay while it is off.")) Runtime::SetRecording(*recording);
                UiWidgets::EndSection();
            }

            void ReplaysSection() {
                UiWidgets::BeginSection("Replays", "Also for the killcam and plays.");
                if (const std::string& problem = FightView::GameLookProblem(); !problem.empty()) UiWidgets::StatusLine(UiWidgets::Tone::Warning, "This map shows the plain look", problem.c_str());
                float volume = SoundPlayer::Volume() * 100;
                const auto volumeText = [](float value, char* buffer, std::size_t size) {
                    if (value < 0.5f)
                        std::snprintf(buffer, size, "Off");
                    else
                        std::snprintf(buffer, size, "%.0f%%", value);
                };

                if (UiWidgets::SliderRow("soundVolume", "Sound", &volume, 0, 100, volumeText, "Plays in place of the game's sound. Off keeps the game's sound.")) SoundPlayer::SetVolume(std::round(volume) / 100);
                float fieldOfView = FreeFieldOfView();
                if (UiWidgets::SliderRow("freeFieldOfView", "Free camera FOV", &fieldOfView, NarrowestFreeFieldOfView, WidestFreeFieldOfView, "%.0f\xC2\xB0", "Through a player's eyes it stays at 120\xC2\xB0.")) SetFreeFieldOfView(std::round(fieldOfView));
                const char* const outlines[] = {"In sight", "Through walls"};
                int enemies = enemiesThroughWalls.load(std::memory_order_relaxed) ? 1 : 0;
                if (UiWidgets::SegmentedRow("enemyOutlines", "Enemy outlines", outlines, 2, &enemies, "Teammates always show through walls.")) enemiesThroughWalls.store(enemies == 1, std::memory_order_relaxed);
                AtomicSwitch("Circles under players", showRings);
                AtomicSwitch("Kill streaks", showStreaks, "On the portraits at the top and on health bars, as in the game.");
                AtomicSwitch("Load ahead", loadReplaysAhead, "A past match's replay loads while you look at its other pages, so it's ready to play.");
#ifdef _WIN32
                bool keepLoads = GameFiles::KeepsLoads();
                if (UiWidgets::SwitchRow("Faster loading", &keepLoads, "Keeps maps and champions on disk once a replay has loaded them, up to 4 GB, so the next one opens several times faster. Off deletes them.")) GameFiles::KeepLoads(keepLoads);
                bool useSpare = GameFiles::UsesSpare();
                if (UiWidgets::SwitchRow("Load with spare power", &useSpare, "A replay loads sooner by using more of your processor and memory while they are free. In a match, loading always stays light.")) GameFiles::UseSpare(useSpare);
                AtomicSwitch("Clip export", clipExport, "Saves a play, a killcam or any stretch of a saved match as a video in your Videos folder, from Replay and Plays.");
#endif
                AtomicSwitch("Adjust for lag in replay", asTheySawIt, "Experimental!");
                UiWidgets::EndSection();
            }

            void QualitySection() {
                UiWidgets::BeginSection("Picture quality", "Lower it if replays drop frames.");
                const Quality::Levels shown = Quality::EffectiveLevels();
                // As a row, five presets are too wide to sit beside the label, which would put every control in these
                // lists under its label.
                UiWidgets::BeginBlock();
                ImGui::TextUnformatted("Preset");
                static constexpr UiWidgets::Segment presets[] = {
                    {"Like the game", nullptr, true, "Follows your game's own video settings."}, {"Low"}, {"Medium"}, {"High"}, {"Custom"},
                };
                int preset = static_cast<int>(Quality::CurrentPreset());
                if (UiWidgets::Segmented("viewQuality", presets, 5, &preset)) {
                    if (static_cast<Quality::Preset>(preset) == Quality::Preset::Custom) Quality::SetCustomLevels(shown);
                    Quality::SetPreset(static_cast<Quality::Preset>(preset));
                }
                UiWidgets::EndBlock();
                if (!OverlayMenuTheme::BeginReveal("custom", Quality::CurrentPreset() == Quality::Preset::Custom)) {
                    UiWidgets::EndSection();
                    return;
                }

                Quality::Levels levels = Quality::CustomLevels();
                bool changed = false;
                float scale = static_cast<float>(levels.renderScalePercent);
                const auto scaleText = [](float value, char* buffer, std::size_t size) { std::snprintf(buffer, size, "%ld%%", std::lround(value / 5) * 5); };
                if (UiWidgets::SliderRow("viewScale", "Resolution", &scale, 50, 100, scaleText)) {
                    levels.renderScalePercent = static_cast<int>(std::lround(scale / 5) * 5);
                    changed = true;
                }
                const char* const offLowHigh[] = {"Off", "Low", "High"};
                const char* const lowMediumHigh[] = {"Low", "Medium", "High"};
                const char* const models[] = {"Standard", "Highest"};
                constexpr const char* fullTextures = "High uses the most memory and loads slowest.";
                changed |= UiWidgets::SegmentedRow("viewAntiAliasing", "Smooth edges", offLowHigh, 3, &levels.antiAliasing);
                changed |= UiWidgets::SegmentedRow("viewShadows", "Shadows", offLowHigh, 3, &levels.shadows);
                changed |= UiWidgets::SegmentedRow("viewCharacterModels", "Character detail", models, 2, &levels.characterModels);
                changed |= UiWidgets::SegmentedRow("viewCharacterTextures", "Character textures", lowMediumHigh, 3, &levels.characterTextures, fullTextures);
                changed |= UiWidgets::SegmentedRow("viewMapTextures", "Map textures", lowMediumHigh, 3, &levels.mapTextures, fullTextures);
                changed |= UiWidgets::SegmentedRow("viewMapLighting", "Map lighting", lowMediumHigh, 3, &levels.mapLighting);
                if (changed) Quality::SetCustomLevels(levels);
                OverlayMenuTheme::EndReveal();
                UiWidgets::EndSection();
            }

        } // namespace

        void OptionsPage(bool* recording) {
            UiWidgets::BeginColumns("settings", 2, ImGui::GetFontSize() * 22);
            MatchCardsSection();
            if (FightView::Supported()) KillcamAndPlaysSection();
            UiWidgets::NextColumn();
            RecordingSection(recording);
            if (FightView::Supported()) {
                ReplaysSection();
                QualitySection();
            }
            UiWidgets::EndColumns();
        }

#ifdef _WIN32
        void StreamingPage(bool recording) {
            UiWidgets::BeginColumns("streaming", 2, ImGui::GetFontSize() * 22);
            YourStreamSection(recording);
            AccountSection();
            UiWidgets::NextColumn();
            const auto watching = LiveWatch::Read();
            LiveMatchesSection(watching);
            WatchLinkSection(watching);
            UiWidgets::EndColumns();
            StartSheet();
        }
#endif

#ifdef _WIN32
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

            struct Tile {
                const char* id;
                const char* title;
                const char* detail;
                int value;
            };

            // One row of tiles. Returns the picked value, or -1.
            int TileRow(const char* title, const Tile* tiles, int count, int selected) {
                UiWidgets::SubHeader(title);
                ImGui::Dummy({0, 2});
                const float gap = ImGui::GetStyle().ItemSpacing.x;
                const float width = std::floor((ImGui::GetContentRegionAvail().x - gap * static_cast<float>(count - 1)) / static_cast<float>(count));
                int picked = -1;
                for (int index = 0; index < count; ++index) {
                    if (index > 0) ImGui::SameLine(0, gap);
                    if (UiWidgets::ChoiceCard(tiles[index].id, tiles[index].title, tiles[index].detail, nullptr, tiles[index].value == selected, {width, 0})) picked = tiles[index].value;
                }
                ImGui::Dummy({0, std::round(ImGui::GetFontSize() * 0.9f)});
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

            const Tile during[] = {
                {"quiet", "Quiet", "Only recording", Quiet},
                {"highlights", "Highlights", "Killcam and plays", Highlights},
                {"everything", "Everything", "Plus match cards", Everything},
                {"yourMix", "Your choice", "", YourMix},
            };
            const bool hadMix = std::find(std::begin(Presets), std::end(Presets), *start) == std::end(Presets);
            const int pickedDuring = TileRow("During a match", during, hadMix ? 4 : 3, CurrentDuring());
            if (pickedDuring >= 0) Apply(pickedDuring == YourMix ? *start : Presets[pickedDuring]);

            const Tile camera[] = {
                {"firstPerson", "First person", "Their own view", 0},
                {"mixed", "Mixed", "Both, cut together", 1},
                {"cinematic", "Cinematic", "Moving camera", 2},
                {"random", "Random", "A different one each time", 3},
            };
            const int pickedCamera = TileRow("Play of the game", camera, startCamera == 3 ? 4 : 3, PlayCamera());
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

    bool ShowStreaks() {
        return showStreaks.load(std::memory_order_relaxed);
    }

    void SetShowStreaks(bool show) {
        showStreaks.store(show, std::memory_order_relaxed);
    }

    bool AsTheySawIt() {
        return asTheySawIt.load(std::memory_order_relaxed);
    }

    void SetAsTheySawIt(bool on) {
        asTheySawIt.store(on, std::memory_order_relaxed);
    }

    bool LoadReplaysAhead() {
        return loadReplaysAhead.load(std::memory_order_relaxed);
    }

    void SetLoadReplaysAhead(bool on) {
        loadReplaysAhead.store(on, std::memory_order_relaxed);
    }

    ClipSettings ClipExportSettings() {
        return {clipExport.load(std::memory_order_relaxed), clipSize.load(std::memory_order_relaxed), clipRate.load(std::memory_order_relaxed), clipUnderLimit.load(std::memory_order_relaxed), clipLimit.load(std::memory_order_relaxed), clipHud.load(std::memory_order_relaxed)};
    }

    void SetClipExportSettings(const ClipSettings& settings) {
        clipExport.store(settings.offered, std::memory_order_relaxed);
        clipSize.store(std::clamp(settings.size, 0, 3), std::memory_order_relaxed);
        clipRate.store(std::clamp(settings.rate, 0, 2), std::memory_order_relaxed);
        clipUnderLimit.store(settings.underLimit, std::memory_order_relaxed);
        clipLimit.store(std::clamp(settings.limit, 1, 9999), std::memory_order_relaxed);
        clipHud.store(settings.hud, std::memory_order_relaxed);
    }

} // namespace MatchLedger::Ui
