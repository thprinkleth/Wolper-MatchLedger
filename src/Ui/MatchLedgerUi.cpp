#include "Ui/MatchLedgerUi.h"
#include "Ui/MatchLedgerUiClipExport.h"
#include "Ui/MatchLedgerUiCommon.h"
#include "Ui/MatchLedgerUiFightScene.h"
#include "Ui/MatchLedgerUiLegacy.h"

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
            constexpr const char* PageNames[PageCount] = {"Scoreboard", "Players", "Stats", "Plays", "Cheat check", "Replay", "History", "Your record", "Streaming", "Settings"};
            // For a menu too narrow for the full names.
            constexpr const char* ShortPageNames[PageCount] = {"Scoreboard", "Players", "Stats", "Plays", "Cheat check", "Replay", "History", "Record", "Streaming", "Settings"};

            constexpr int MatchPageCount = Replay + 1;
            // The pages about every match and the product, after the match's own.
#ifdef _WIN32
            constexpr int OtherPages[] = {History, Record, Streaming, Options};
#else
            constexpr int OtherPages[] = {History, Record, Options};
#endif
            constexpr int OtherPageCount = static_cast<int>(std::size(OtherPages));

            bool AboutMatch() {
                return page < MatchPageCount;
            }

            // The matches Your record is made of: how many, and since when.
            std::string RecordDetail() {
                const auto& rows = archive->matches;
                const auto oldest = std::find_if(rows.rbegin(), rows.rend(), [](const Archive::MatchRow& row) { return row.result != Result::Unknown; });
                if (oldest == rows.rend()) return archive->complete ? "" : "Reading older matches...";
                const std::string counted = Counted(static_cast<std::uint64_t>(archive->wins + archive->losses), "finished match", "finished matches");
                if (!archive->complete) return counted + ", reading older ones...";
                const std::string day = ShortDay(oldest->finishedAt);
                return day.empty() ? counted : counted + " since " + day;
            }

            // The line under the headline: which match the pages show and when it was played, or what History and Your
            // record hold.
            std::string HeaderDetail(const Snapshot* s) {
                if (page == Record) return RecordDetail();
                if (!AboutMatch()) return page == History && archive->loaded ? Counted(archive->matches.size(), "saved match", "saved matches") : std::string{};
                if (!s) return "Starts when a match begins";
                std::string detail = archived ? (archivedPath.empty() ? "Live stream" : "Saved match") : s->active ? "Live" : "Last match";
                if (!archived && !s->streams) detail = "Stats only  /  " + detail;
                if (!s->active && s->finishedAt > 0) detail += "  /  " + Date(s->finishedAt);
                detail += "  /  " + Duration(s->seconds);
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

            void ViewRows(float width, float y) {
                const float font = ImGui::GetFontSize();
                const float frame = ImGui::GetFrameHeight();
                const float x = ImGui::GetCursorScreenPos().x;
                const float padding = font * 1.6f;
                const float gap = font * 2;
                const float room = width - gap;
                const char* matchLabels[MatchPageCount] = {};
                const char* otherLabels[OtherPageCount] = {};
                float matchWidth = 0;
                float otherWidth = 0;
                const auto measure = [&](const char* const* names) {
                    float matchWidest = 0;
                    for (int index = 0; index < MatchPageCount; ++index) {
                        matchLabels[index] = names[index];
                        matchWidest = (std::max)(matchWidest, TextWidth(names[index], true));
                    }
                    float otherWidest = 0;
                    for (int index = 0; index < OtherPageCount; ++index) {
                        otherLabels[index] = names[OtherPages[index]];
                        otherWidest = (std::max)(otherWidest, TextWidth(otherLabels[index], true));
                    }
                    matchWidth = (matchWidest + padding) * MatchPageCount;
                    otherWidth = (otherWidest + padding) * OtherPageCount;
                };
                measure(PageNames);
                if (matchWidth + otherWidth > room) measure(ShortPageNames);
                // Both shrink alike, their text with them, when the menu is too narrow even for the short names.
                float scale = 1;
                if (matchWidth + otherWidth > room) {
                    scale = room / (matchWidth + otherWidth);
                    matchWidth *= scale;
                    otherWidth *= scale;
                }

                ImGui::PushFont(nullptr, font * (std::max)(0.75f, scale));
                ImGui::SetCursorScreenPos({x, y});
                int matchChoice = AboutMatch() ? page : -1;
                if (UiWidgets::Segmented("page", matchLabels, MatchPageCount, &matchChoice, matchWidth, frame)) page = matchChoice;
                ImGui::SetCursorScreenPos({x + width - otherWidth, y});
                const auto shownOther = std::find(std::begin(OtherPages), std::end(OtherPages), page);
                int otherChoice = shownOther != std::end(OtherPages) ? static_cast<int>(shownOther - std::begin(OtherPages)) : -1;
                if (UiWidgets::Segmented("otherPage", otherLabels, OtherPageCount, &otherChoice, otherWidth, frame)) page = OtherPages[otherChoice];
                ImGui::PopFont();
            }

            // The match's map with its result and score, or the page's name, then the views.
            void Header(const Snapshot* s, bool recording) {
                const float width = ImGui::GetContentRegionAvail().x;
                const float font = ImGui::GetFontSize();
                const float line = ImGui::GetTextLineHeight();
                const float frame = ImGui::GetFrameHeight();
                const float gap = ImGui::GetStyle().ItemSpacing.x;
                const auto at = ImGui::GetCursorScreenPos();
                const float identity = std::round(font * 3.4f);
                const float titleY = at.y + std::round(font * 0.25f);

                // The views come first, so the buttons below follow the page chosen this frame rather than the one
                // before it.
                ImGui::SetCursorScreenPos(at);
                ViewRows(width, at.y + identity);
                const bool aboutMatch = AboutMatch();
                const bool hasMatch = s && !s->players.empty();
                const bool isArchived = archived != nullptr;
                const bool hasLive = liveMatch && !liveMatch->players.empty();

                // Right: back to the live match, then the steps through the saved ones.
                float actionsX = at.x + width;
                const float buttonY = at.y + (identity - frame) * 0.5f;
                if (aboutMatch && (hasMatch || isArchived)) {
                    const Archive::MatchRow* older = NeighbourMatch(1);
                    const Archive::MatchRow* newer = NeighbourMatch(-1);
                    actionsX -= frame;
                    if (StepButton("##newer", false, {actionsX, buttonY}, frame, newer)) OpenNeighbourMatch(-1);
                    actionsX -= frame + 2;
                    if (StepButton("##older", true, {actionsX, buttonY}, frame, older)) OpenNeighbourMatch(1);
                    actionsX -= gap;
                }
                if (isArchived) {
                    const char* returnLabel = hasLive ? (liveMatch->active ? "Back to live" : "Back to last match") : "Close match";
                    const float returnWidth = TextWidth(returnLabel, true) + font * 1.6f;
                    actionsX -= returnWidth;
                    ImGui::SetCursorScreenPos({actionsX, buttonY});
                    if (UiWidgets::Button(returnLabel, {returnWidth, frame})) {
                        ShowLive(liveMatch);
                        // Back to a match's own page, or to the saved ones where there is no other match to show.
                        if (!hasLive)
                            page = History;
                        else if (!aboutMatch)
                            page = Scoreboard;
                    }
                    if (ImGui::IsItemHovered()) UiWidgets::Tooltip(hasLive ? (liveMatch->active ? "Leave the saved match and return to the live match." : "Leave the saved match and return to the most recent match.") : "Close the saved match.");
                    actionsX -= gap;
                }

                const float titleRight = (std::max)(at.x + font * 8, actionsX - font);
                const float titleRoom = titleRight - at.x;
                const std::string titleText = !aboutMatch ? PageNames[page] : hasMatch ? MapName(*s) : "Match Ledger";
                const float titleWidth = (std::min)(titleRoom, TextWidth(titleText, true, 1.3f) + 2);
                TextAt({at.x, titleY}, titleWidth, titleText, Palette::Text, true, 1.3f);
                float afterTitle = at.x + titleWidth + font * 0.75f;
                // On the title's baseline.
                const float resultY = titleY + line * 0.16f;
                const float pillY = titleY + (line * 1.3f - PillHeight(0.80f)) * 0.5f;
                const float pulse = OverlayMenuTheme::ReduceMotion() ? 1.0f : 0.55f + 0.45f * std::sin(static_cast<float>(ImGui::GetTime()) * 3.4f);
                if (aboutMatch && hasMatch && s->active) {
                    std::string live = "Live";
                    if (const auto score = Score(*s); !score.empty()) live += "  " + score;
                    if (afterTitle + PillWidth(live, true, 0.80f, true) <= titleRight) DrawPill({afterTitle, pillY}, live, Palette::Success, Palette::Success, 0.16f, true, 0.80f, Palette::Success, pulse);
                } else if (aboutMatch && hasMatch) {
                    const auto result = MatchResult(*s);
                    const char* label = result == Result::Win ? "Victory" : result == Result::Loss ? "Defeat" : "No result";
                    const float labelWidth = TextWidth(label, true, 1.1f) + 2;
                    if (afterTitle + labelWidth <= titleRight) {
                        TextAt({afterTitle, resultY}, labelWidth, label, result == Result::Unknown ? Palette::TextMuted : ResultColor(result), true, 1.1f);
                        afterTitle += labelWidth + font * 0.6f;
                    }
                    if (const auto score = Score(*s); result != Result::Unknown && !score.empty()) {
                        const float scoreWidth = TextWidth(score, false, 1.1f) + 2;
                        if (afterTitle + scoreWidth <= titleRight) TextAt({afterTitle, resultY}, scoreWidth, score, Palette::TextMuted, false, 1.1f);
                    }
                } else if (aboutMatch && recording) {
                    if (afterTitle + PillWidth("Recording", true, 0.80f, true) <= titleRight) DrawPill({afterTitle, pillY}, "Recording", Palette::Success, Palette::Success, 0.14f, true, 0.80f, Palette::Success, pulse);
                }
                TextAt({at.x, titleY + line * 1.5f}, titleRoom, HeaderDetail(s), Palette::TextMuted, false, 0.85f);
                ImGui::SetCursorScreenPos({at.x, at.y + identity + frame + std::round(font * 0.4f)});
                Hairline(ImGui::GetCursorScreenPos(), width);
                ImGui::Dummy({width, 2});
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

        // The menu's search reads the settings alone, and opens them for a result.
        const bool legacy = LegacyStyle();
        // The menu's search can change the style from any page.
        if (!legacy && page == LegacyRankings) page = AllStats;
        if (!legacy) UiWidgets::SearchViews(PageNames, PageCount, &page);
        const int view = legacy ? Legacy::SearchPage() : page;
        bool recording = Runtime::Recording();
        if (UiWidgets::ReadingForSearch()) {
            if (view == Options) OptionsPage(&recording);
#ifdef _WIN32
            if (view == Streaming) StreamingPage(recording);
#endif
            return false;
        }

        // Held for the frame: the header's buttons replace the archived match while the header still draws it.
        const std::shared_ptr<const Snapshot> match = archived ? archived : hasLive ? live : nullptr;
        const Snapshot* s = match.get();
        shownMatch = s;
        // A saved match's plays are worked out on the worker too, so that opening one never stalls a frame.
        if (archived) PlayOfTheGame::Request(archived);
        if (s) SelectDefault(*s);

        page = view;
        if (legacy)
            Legacy::Header(s, recording);
        else
            Header(s, recording);
        s = shownMatch;
        if (previousPage != page) {
            ImGui::SetScrollY(0);
            // Files copied into the folder by hand show up on the next visit.
            if (page == History || page == Record) Archive::Refresh();
            previousPage = page;
        }
        if (page != Replay) {
            replayTransportKeys.store(false, std::memory_order_relaxed);
            watchReturnPage = -1;
            watchReturnTo = -1;
        }

        const bool showsMatch = s && !s->players.empty();
        if (page == History) {
            if (legacy)
                Legacy::HistoryPage();
            else
                HistoryPage();
        } else if (page == Record) {
            RecordPage();
#ifdef _WIN32
        } else if (page == Streaming) {
            StreamingPage(recording);
#endif
        } else if (page == Options) {
            OptionsPage(&recording);
        } else if (!showsMatch) {
            UiWidgets::Notice(UiWidgets::Tone::Neutral, "Waiting for a match", "This page fills in when a match begins. Saved matches are in History.");
        } else {
            // The plays are scored on the worker, for the Plays page and the replay's arrows.
            if (!archived && hasLive && (page == Plays || page == Replay)) PlayOfTheGame::Request(live);
            if (!legacy && (page == Scoreboard || page == Players)) RequestLoadoutArt(*s);
            switch (page) {
                case Scoreboard:
                    if (legacy)
                        Legacy::OverviewPage(*s);
                    else
                        ScoreboardPage(*s);
                    break;
                case Players:
                    PlayersPage(*s);
                    break;
                case AllStats:
                    if (legacy)
                        Legacy::StatsPage(*s);
                    else
                        StatsPage(*s);
                    break;
                case LegacyRankings:
                    Legacy::RankingsPage(*s);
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
