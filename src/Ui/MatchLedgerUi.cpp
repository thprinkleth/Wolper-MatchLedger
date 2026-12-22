#include "Ui/MatchLedgerUi.h"
#include "Ui/MatchLedgerUiClipExport.h"
#include "Ui/MatchLedgerUiCommon.h"
#include "Ui/MatchLedgerUiFightScene.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <utility>

#include "FightView/MatchLedgerKillcamLayer.h"
#include "Model/MatchLedgerPlayOfTheGame.h"
#include "Product/MatchLedgerRuntime.h"
#include "Storage/MatchLedgerArchive.h"
#ifdef _WIN32
#include "Storage/MatchLedgerLiveWatch.h"
#endif
#include "src/Overlay/UiFeedback.h"
#include "src/State/OverlayState.h"

namespace MatchLedger::Ui {
    namespace Detail {

        namespace {
            const char* PageName(int view) {
                switch (view) {
                    case History:
                        return "History";
                    case Record:
                        return "Your record";
                    case Scoreboard:
                        return "Scoreboard";
                    case Players:
                        return "Players";
                    case AllStats:
                        return "Stats";
                    case Plays:
                        return "Plays";
                    case CheatCheck:
                        return "Cheat check";
                    case Replay:
                        return "Replay";
#ifdef _WIN32
                    case Streaming:
                        return "Streaming";
#endif
                    default:
                        return "Settings";
                }
            }

            bool AboutMatch(int view) {
                return view >= Scoreboard && view <= Replay;
            }

            bool AboutMatch() {
                return AboutMatch(page);
            }

            bool HasLive() {
                return liveMatch && !liveMatch->players.empty();
            }

            // The views of the chosen match stand between the list it is chosen from and the product's own.
            void Header(bool hasMatch) {
                UiWidgets::HeaderView views[PageCount];
                for (int index = 0; index < PageCount; ++index)
                    views[index] = {PageName(index), index == Scoreboard || index == Replay + 1, hasMatch || !AboutMatch(index)};
                UiWidgets::PageHeader("Match Ledger", views, PageCount, &page);
            }

            std::string MatchDetail(const Snapshot& s, bool recording) {
                std::string detail;
                const auto add = [&detail](const std::string& part) { detail += (detail.empty() ? "" : "  \xC2\xB7  ") + part; };
                if (!recording && !archived) add("Recording is off");
                if (archived && archivedPath.empty()) add("Live stream");
                if (!archived && !s.active) add("Last match");
                if (!s.active && s.finishedAt > 0) add(Date(s.finishedAt));
                add(Duration(s.seconds));
                return detail;
            }

            std::string NeighbourText(const Archive::MatchRow* row, const char* direction) {
                if (!row) return std::string("No ") + direction + " match";
                return std::string(direction[0] == 'o' ? "Older" : "Newer") + ": " + DisplayMapName(row->map) + ", " + Date(row->finishedAt);
            }

            // A chevron button that steps through the saved matches.
            bool StepButton(const char* id, bool older, ImVec2 at, float size, const Archive::MatchRow* row) {
                ImGui::SetCursorScreenPos(at);
                ImGui::BeginDisabled(!row);
                const bool pressed = ImGui::InvisibleButton(id, {size, size});
                const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
                ImGui::EndDisabled();
                auto* draw = ImGui::GetWindowDrawList();
                const float alpha = ImGui::GetStyle().Alpha * (row ? 1.0f : 0.35f);
                if (hovered && row) draw->AddRectFilled(at, {at.x + size, at.y + size}, UiColor::ScaleAlpha(Palette::BoxHover, alpha), Metrics::ControlRounding);
                const float reach = std::round(size * 0.16f) * (older ? -1.0f : 1.0f);
                const float rise = std::round(size * 0.2f);
                const ImVec2 center(at.x + size * 0.5f, at.y + size * 0.5f);
                const ImVec2 points[] = {{center.x - reach * 0.5f, center.y - rise}, {center.x + reach * 0.5f, center.y}, {center.x - reach * 0.5f, center.y + rise}};
                draw->AddPolyline(points, 3, UiColor::ScaleAlpha(hovered && row ? Palette::Text : Palette::TextMuted, alpha), ImDrawFlags_None, 1.8f);
                if (hovered) UiWidgets::Tooltip(NeighbourText(row, older ? "older" : "newer").c_str());
                if (pressed) UiFeedback::Play(UiFeedback::Sound::Click);
                return pressed;
            }

            enum class MatchStep {
                None,
                Older,
                Newer,
                Leave
            };

            // At the line's right end, the arrows outermost: they stay where they are as Close match comes and goes.
            // Moves `right` to the buttons' left edge.
            MatchStep MatchButtons(float y, float& right) {
                const float size = UiWidgets::TitleLineHeight();
                const float gap = std::round(ImGui::GetFontSize() * 0.6f);
                MatchStep step = MatchStep::None;
                right -= size;
                if (StepButton("##newer", false, {right, y}, size, NeighbourMatch(-1))) step = MatchStep::Newer;
                right -= size;
                if (StepButton("##older", true, {right, y}, size, NeighbourMatch(1))) step = MatchStep::Older;
                if (!archived) return step;

                const char* label = !HasLive() ? "Close match" : liveMatch->active ? "Back to live" : "Back to last match";
                right -= gap + UiWidgets::SmallButtonWidth(label);
                ImGui::SetCursorScreenPos({right, y});
                if (UiWidgets::SmallButton(label)) step = MatchStep::Leave;
                return step;
            }

            // Its result and score, or that it is being played. Returns the right edge.
            float MatchOutcome(const Snapshot& s, float x, float right, float y, float textY) {
                const std::string score = Score(s);
                if (s.active) {
                    constexpr float PillScale = 0.85f;
                    const std::string label = score.empty() ? "Live" : "Live  " + score;
                    const float pulse = ReduceMotion() ? 1.0f : 0.55f + 0.45f * std::sin(static_cast<float>(ImGui::GetTime()) * 3.4f);
                    const float height = UiWidgets::TitleLineHeight();
                    if (x + PillWidth(label, true, PillScale, true) > right) return x;
                    return x + DrawPill({x, y + std::round((height - PillHeight(PillScale)) * 0.5f)}, label, Palette::Success, Palette::Success, 0.16f, true, PillScale, Palette::Success, pulse);
                }

                const auto result = MatchResult(s);
                const char* const label = result == Result::Win ? "Victory" : result == Result::Loss ? "Defeat" : "No result";
                const float labelWidth = TextWidth(label, true) + 2;
                if (x + labelWidth > right) return x;
                TextAt({x, textY}, labelWidth, label, result == Result::Unknown ? Palette::TextMuted : ResultColor(result), true);
                x += labelWidth;
                if (result == Result::Unknown || score.empty()) return x;

                x += std::round(ImGui::GetFontSize() * 0.5f);
                const float scoreWidth = TextWidth(score, true) + 2;
                if (x + scoreWidth > right) return x;
                TextAt({x, textY}, scoreWidth, score, Palette::Text, true);
                return x + scoreWidth;
            }

            // Which match the views under it are about, and the way to its neighbours and out of it.
            void MatchLine(const Snapshot& s, bool recording) {
                constexpr float MapScale = 1.2f;
                const ImVec2 at = ImGui::GetCursorScreenPos();
                const float width = ImGui::GetContentRegionAvail().x;
                const float font = ImGui::GetFontSize();
                const float height = UiWidgets::TitleLineHeight();
                const float gap = std::round(font * 0.9f);
                float right = at.x + width;
                const MatchStep step = MatchButtons(at.y, right);
                right -= gap;

                // One baseline for the two sizes.
                const float mapY = std::round(at.y + (height - font * MapScale) * 0.5f);
                const float textY = std::round(mapY + font * (MapScale - 1.0f) * 0.8f);
                const std::string map = MapName(s);
                const float mapWidth = (std::min)(right - at.x, TextWidth(map, true, MapScale) + 2);
                TextAt({at.x, mapY}, mapWidth, map, Palette::Text, true, MapScale);
                const float x = MatchOutcome(s, at.x + mapWidth + gap, right, at.y, textY) + gap;
                TextAt({x, textY}, right - x, MatchDetail(s, recording), Palette::TextMuted);
                ImGui::SetCursorScreenPos(at);
                ImGui::Dummy({width, height + std::round(font * 0.4f)});

                // Last, as each of them lets go of the match drawn above.
                if (step == MatchStep::Older || step == MatchStep::Newer) {
                    OpenNeighbourMatch(step == MatchStep::Older ? 1 : -1);
                } else if (step == MatchStep::Leave) {
                    if (!HasLive()) page = History;
                    ShowLive(liveMatch);
                }
            }

        } // namespace

    } // namespace Detail

    using namespace Detail;

    bool OverlaysWanted() {
        // A clip being exported is drawn frame by frame, menu open or not.
        if (ClipExport::WantsFrames()) return true;
        const auto live = Runtime::Read();
        if (!live) return false;
        archive = Archive::Read();
        return CardsWanted(*live) || KillcamShows(*live) || PotgShows(*live);
    }

    bool ReplacesWorldView() {
        return KillcamLayer::Showing() || worldViewReplaced.load(std::memory_order_acquire);
    }

    void RenderOverlays() {
        killcamInterfaceScale = ImGui::GetIO().DisplayFramebufferScale.x;
        ClipExport::Step();
        const auto live = Runtime::Read();
        if (!live) return;
        archive = Archive::Read();
        // The cards wait for the play of the game and give way to the menu, while the killcam and the plays go on
        // behind it.
        const bool potgShows = PotgShows(*live);
        const bool cards = !potgShows && !overlayState.menuOpen.load(std::memory_order_acquire) && CardsWanted(*live);
        const bool killcamShows = KillcamShows(*live);
        if (!cards && !killcamShows && !potgShows) return;
        shownMatch = live.get();
        if (cards) {
            // In place of the world the killcam is the game's own death screen, which has its own death recap.
            float deathCardFoot = 0;
            if (killcamShows) deathCardFoot = !KillcamInPlaceOfWorld() ? KillcamRecapFoot() : KillcamSkippedFor(live->recap.diedAt) ? 0.0f : -1.0f;
            RenderCards(*live, deathCardFoot);
        }
        if (killcamShows) KillcamPanel(*live);
        if (potgShows) PotgPanel(*live);
        shownMatch = nullptr;
    }

#ifndef _WIN32
    bool RenderPlayer(int watch) {
        TakeOpenedMatch();
        const Snapshot* s = archived.get();
        shownMatch = s;
        if (!s || s->players.empty()) return false;
        // The plays are worked out on the worker, as on the Replay page: arrows skip to them.
        PlayOfTheGame::Request(archived);
        SelectDefault(*s);

        const ImGuiViewport* viewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(viewport->Pos);
        ImGui::SetNextWindowSize(viewport->Size);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
        constexpr ImGuiWindowFlags Flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollWithMouse;
        if (ImGui::Begin("##WolperPlayer", nullptr, Flags)) {
            const Player* recorder = LocalPlayer(*s);
            PlayerPage(*s, watch ? watch : recorder ? recorder->id : 0);
        }
        ImGui::End();
        ImGui::PopStyleVar(3);
        shownMatch = nullptr;
        return true;
    }

    bool PlayerPictureShows() {
        return fightPictureShows;
    }

    bool PlayerFullyLoaded() {
        return PlayerLoaded();
    }
#endif

    bool Render() {
        static int previousPage = -1;
        static bool archiveAsked = false;
        if (!archiveAsked) {
            archiveAsked = true;
            Archive::Refresh();
        }

        archive = Archive::Read();
        TakeOpenedMatch();
#ifdef _WIN32
        if (auto followed = LiveWatch::TakeNewest()) ShowFollowed(std::move(followed), std::exchange(openFollowed, false));
#endif
        const auto live = Runtime::Read();
        if (liveMatch != live) liveMatch = live;
        const bool hasLive = live && !live->players.empty();
        // With no match to show, the menu first opens on the saved ones.
        static bool firstPageChosen = false;
        if (!std::exchange(firstPageChosen, true) && !hasLive && !archived) page = History;

        Header(archived || hasLive);
        bool recording = Runtime::Recording();
        // The menu's search reads the settings alone.
        if (UiWidgets::ReadingForSearch()) {
            if (page == Options) OptionsPage(&recording);
#ifdef _WIN32
            if (page == Streaming) StreamingPage(recording);
#endif
            return false;
        }

        const Snapshot* s = archived ? archived.get() : hasLive ? live.get() : nullptr;
        shownMatch = s;
        // A saved match's plays are worked out on the worker too, so that opening one never stalls a frame.
        if (archived) PlayOfTheGame::Request(archived);
        if (s) SelectDefault(*s);

        // Stepping to another match changes it, and closing it the page.
        if (s && !s->players.empty() && AboutMatch()) MatchLine(*s, recording);
        s = shownMatch;
        if (previousPage != page) {
            ImGui::SetScrollY(0);
            // Files copied into the folder by hand show up on the next visit.
            if (page == History || page == Record) Archive::Refresh();
            previousPage = page;
        }
        if (page != Replay) replayTransportKeys.store(false, std::memory_order_relaxed);

        const bool showsMatch = s && !s->players.empty();
        if (page == History) {
            HistoryPage();
        } else if (page == Record) {
            RecordPage();
#ifdef _WIN32
        } else if (page == Streaming) {
            StreamingPage(recording);
#endif
        } else if (page == Options) {
            OptionsPage(&recording);
        } else if (!showsMatch && !recording) {
            if (UiWidgets::EmptyState("Recording is off", "Turn on Record matches to see your matches here.", "Open Settings")) page = Options;
        } else if (!showsMatch) {
            if (UiWidgets::EmptyState("Waiting for a match", "This page fills in when a match begins.", "Open History")) page = History;
        } else {
            // The plays are scored on the worker, for the Plays page and the replay's arrows.
            if (!archived && hasLive && (page == Plays || page == Replay)) PlayOfTheGame::Request(live);
            if (page == Scoreboard || page == Players) RequestLoadoutArt(*s);
            switch (page) {
                case Scoreboard:
                    ScoreboardPage(*s);
                    break;
                case Players:
                    PlayersPage(*s);
                    break;
                case AllStats:
                    StatsPage(*s);
                    break;
                case Plays:
                    PlaysPage(*s);
                    break;
                case CheatCheck:
                    CheatCheckPage(*s);
                    break;
                default:
                    ReplayPage(*s);
                    break;
            }
        }
        ReportSheet();
        SetupSheetPanel();
        ClipExport::Sheet();

        // The fullscreen view gives way as a break ends, so the player is back in the game when the gates open.
        constexpr float FullscreenGoneBeforeStart = 5;
        static bool startedSoon = false;
        const bool startsSoon = live && RoundStartsWithin(*live, FullscreenGoneBeforeStart);
        const bool closeMenu = startsSoon && !startedSoon && Flying();
        startedSoon = startsSoon;
        return closeMenu;
    }
} // namespace MatchLedger::Ui
