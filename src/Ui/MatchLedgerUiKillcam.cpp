#include "Ui/MatchLedgerUi.h"
#include "Ui/MatchLedgerUiReplayHud.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <string>

#include "Assets/MatchLedgerGameFiles.h"
#include "FightView/MatchLedgerKillcamLayer.h"
#include "Model/MatchLedgerPlayOfTheGame.h"
#include "Product/MatchLedgerRuntime.h"
#include "src/Input/InputBinding.h"
#include "src/Overlay/Audience.h"
#include "src/Overlay/UiScale.h"
#include "src/State/OverlayState.h"

namespace MatchLedger::Ui {
    namespace Detail {

        namespace {
            constexpr bool KillcamLoadsHands = true;

            constexpr double KillcamLoadAfterSeconds = 5;

            constexpr double KillcamAfterDeath = 1.5, KillcamGoneBeforeRespawn = 2;

            constexpr double KillcamFadeIn = 0.5, KillcamFadeOut = 0.5;

            constexpr double KillcamShortestShown = 2.5;

            constexpr double RespawnMayLag = 1, RespawnWhenUnknown = 8;

            struct KillcamClip {
                double diedAt = -1, clock = 0;
                // Clip seconds at which the picture last came into sight, -1 while it isn't.
                double inSightFrom = -1;
                std::chrono::steady_clock::time_point clockAt;
                bool clockStarted = false;
                BarFades barFades;
                FightPicture picture;
                bool pictureTaken = false, pictureShows = false;
                // This death has no clip: the respawn comes too soon, or the player has no recorded track.
                bool skipped = false;
                // Cut short by the player. A key or button already down when the clip starts doesn't cut it.
                bool cutShort = false, skipHeld = true;
                // The clip's time when its picture first showed, -1 before.
                double shownFrom = -1;
                float presence = 0;
                int shownFrame = -1;
            };

            KillcamClip killcam;

        } // namespace

        bool SkipClicked(bool& held) {
#ifdef _WIN32
            DWORD process = 0;
            GetWindowThreadProcessId(GetForegroundWindow(), &process);
            const bool clickDown = GetAsyncKeyState(VK_LBUTTON) & 0x8000;
            const bool foreground = process == GetCurrentProcessId();
#else
            const bool clickDown = InputBinding::IsDown(VK_LBUTTON);
            const bool foreground = true;
#endif
            const bool down = foreground && (clickDown || InputBinding::IsDown(static_cast<int>(InputBinding::GamepadButton::RightTrigger)));
            const bool pressed = down && !held;
            held = down;
            return pressed && !KillcamLayer::GameCursorShown() && !overlayState.menuOpen.load(std::memory_order_acquire);
        }

        namespace {
            bool KillcamAllowed(const Snapshot& s) {
                return showKillcam.load(std::memory_order_relaxed) && s.active && s.streams && !s.replay && !s.practice && s.winningTeam < 0 && FightView::Supported() && LocalPlayer(s);
            }

        } // namespace

        bool KillcamShows(const Snapshot& s) {
            return s.recap.active && KillcamAllowed(s) && !PotgShows(s);
        }

        namespace {
            // The match last kept ready, by its session.
            std::uint64_t readiedSession = 0;

            bool LoadTimeCome(const Snapshot& s) {
                return s.session == readiedSession || s.seconds >= KillcamLoadAfterSeconds;
            }

            bool KillcamKeptReady(const Snapshot& s) {
                return KillcamAllowed(s) && LoadTimeCome(s);
            }

            bool PlaysSwitchedOn() {
                return showPotg.load(std::memory_order_relaxed) || showPotr.load(std::memory_order_relaxed);
            }

            bool PlaysKeptReady(const Snapshot& s) {
                return PlaysSwitchedOn() && s.active && s.streams && !s.replay && !s.practice && FightView::Supported() && LocalPlayer(s) && (LoadTimeCome(s) || s.betweenRounds);
            }

        } // namespace

        bool KillcamInPlaceOfWorld() {
            return KillcamLayer::Available();
        }

        namespace {
            ImVec2 KillcamSize() {
                if (KillcamInPlaceOfWorld()) return KillcamLayer::TargetSize();
                const auto [width, height] = Runtime::GameWindowSize();
                const float scale = killcamInterfaceScale > 0 ? killcamInterfaceScale : UiScale::Current();
                return ImmersiveRectOn({static_cast<float>(width) / scale, static_cast<float>(height) / scale}).GetSize();
            }

            FightView::Readied KillcamReadied(const Snapshot& s, bool everyonesHands) {
                FightView::Readied readied;
                readied.map = s.map;
                const ImVec2 size = KillcamSize();
                readied.width = static_cast<int>(size.x);
                readied.height = static_cast<int>(size.y);
                for (const auto& [id, player] : s.players) {
                    // Not read from their pawn yet, and the look it would load may not be theirs.
                    if (player.profile <= 0) continue;
                    readied.models.push_back({player.profile, player.skin, player.weaponSkin, player.champion});
                    if (KillcamLoadsHands && (everyonesHands || player.local || player.team != LocalTeam(s))) readied.hands.push_back(readied.models.back());
                }
                return readied;
            }

            Fight KillcamFight(const Snapshot& s, double clipStart) {
                constexpr double PointsBeforeStart = 2;
                Fight fight;
                fight.start = (std::max)(0.0, clipStart - PointsBeforeStart);
                fight.end = s.seconds;
                fight.whole = true;
                fight.showsEveryone = true;
                return fight;
            }

            int KillcamEyes(const Snapshot& s, const std::map<int, FightPose::Track>& tracks) {
                const Player* killer = PlayerById(s, s.recap.killer);
                const auto track = killer ? tracks.find(killer->id) : tracks.end();
                return track != tracks.end() && FightPose::PointAt(track->second, killcam.clock) ? killer->id : LocalPlayer(s)->id;
            }

            double KillcamRespawnAt(const Snapshot& s) {
                constexpr double LongestWait = 60;
                const Player* local = LocalPlayer(s);
                const PlayerStreams* streams = local ? s.StreamsOf(local->id) : nullptr;
                const auto* state = streams ? LastAt(streams->state.View(), static_cast<float>(s.seconds)) : nullptr;
                if (!state || state->respawnAt <= s.recap.diedAt || state->respawnAt > s.recap.diedAt + LongestWait) return 0;
                return state->respawnAt;
            }

            float KillcamPresence(double clock, double inSightFrom, double end) {
                const auto eased = [](double t) {
                    t = std::clamp(t, 0.0, 1.0);
                    return static_cast<float>(t * t * (3 - 2 * t));
                };

                return eased((clock - inSightFrom) / KillcamFadeIn) * eased((end - clock) / KillcamFadeOut);
            }

            ImRect KillcamArea() {
                constexpr float KillcamInset = 0.06f;
                ImRect area = ImmersiveRect();
                area.Expand({-area.GetWidth() * KillcamInset * 0.5f, -area.GetHeight() * KillcamInset * 0.5f});
                return area;
            }

        } // namespace

        float KillcamRecapFoot() {
            const ImRect area = KillcamArea();
            const ImVec2 size = area.GetSize();
            return HudStage{area.Min, size, HudScale(size)}.Bottom(AbilityBar::Highest) - ImGui::GetFontSize() * 0.5f;
        }

        namespace {
            void YouMarker(const Snapshot& s, std::span<const FightBar> bars, ImVec2 size, const std::function<std::optional<ImVec2>(const Position&)>& screen) {
                const Player* local = LocalPlayer(s);
                const FightBar* bar = local ? BarOfPlayer(bars, local->id) : nullptr;
                const auto anchor = bar && bar->shown > 0 ? screen(bar->anchor) : std::nullopt;
                if (!anchor) return;
                constexpr ImU32 Gold = IM_COL32(0xf5, 0xbe, 0x46, 255);
                constexpr float StageEm = 30;
                const BarPlace place = PlaceBar(*bar, OnWorldOverlay(*anchor, {}, size), HudScale(size));
                const float alpha = bar->shown * Playback::DistanceOpacity(bar->distance), pixels = FontPixels(StageEm * MovieEm * place.scale);
                const float arrowHalf = std::round(pixels * 0.22f), arrowHeight = std::round(pixels * 0.16f), gap = std::round(pixels * 0.12f);
                const float arrowBottom = place.nameTop - gap, arrowTop = arrowBottom - arrowHeight, middle = std::round(anchor->x);
                const ImU32 color = UiColor::ScaleAlpha(Gold, alpha);
                ImGui::GetWindowDrawList()->AddPolyline(std::array{ImVec2(middle - arrowHalf, arrowTop), ImVec2(middle, arrowBottom), ImVec2(middle + arrowHalf, arrowTop)}.data(), 3, color, ImDrawFlags_None, (std::max)(1.5f, pixels * 0.09f));
                const std::string text = "YOU";
                const float em = StageEm * place.scale;
                HudText({std::round(middle - HudTextWidth(em, text) * 0.5f), std::round(arrowTop - gap - pixels)}, em, text, Gold, alpha);
            }

        } // namespace

        void UnderInterface(const char* name, ImTextureID texture, float presence, bool coversWorld, bool underMenu, const std::function<void(ImVec2)>& draw) {
            // Kept for the game's next frame, which draws it after this overlay frame has gone. Known to the overlay's
            // shared data, so a font atlas that grows moves it to the new texture as it does the windows. Never freed.
            static ImDrawList* over = nullptr;
            if (!over || over->_Data != ImGui::GetDrawListSharedData()) over = new ImDrawList(ImGui::GetDrawListSharedData());
            const ImVec2 display = ImGui::GetIO().DisplaySize;
            over->_ResetForNewFrame();
            over->PushTexture(ImGui::GetIO().Fonts->TexRef);
            over->PushClipRect({0, 0}, display);
            ImGui::SetNextWindowPos({0, 0});
            ImGui::SetNextWindowSize(display);
            if (ImGui::Begin(name, nullptr, (HudPanel & ~ImGuiWindowFlags_AlwaysAutoResize) | ImGuiWindowFlags_NoBackground)) {
                // Everything below draws into over instead of the window, so the overlay shows none of it.
                ImGuiWindow* window = ImGui::GetCurrentWindow();
                ImDrawList* own = window->DrawList;
                window->DrawList = over;
                ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
                draw(display);
                ImGui::PopStyleVar();
                window->DrawList = own;
                // Names that only viewers don't see are the overlay's, which would show them over a menu of the game.
                Audience::Share(*over, underMenu ? nullptr : own, presence);
            }

            ImGui::End();
            over->_PopUnusedDrawCmd();
            KillcamLayer::Show(texture, presence, over, display, coversWorld);
        }

        namespace {
            void KillcamUnderInterface(const Snapshot& s, const FightPicture& picture, ImTextureID texture) {
                UnderInterface("Killcam###WolperLedgerKillcam", texture, killcam.presence, true, KillcamLayer::GameCursorShown(), [&](ImVec2 display) {
                    const auto screen = [&](const Position& where) { return FightView::Project(picture.camera, display, where); };
                    FightBars(s, picture, {0, 0}, display, screen);
                    EyeOverlays(picture, {0, 0}, display);
                    YouMarker(s, picture.bars, display, screen);
                    FightNumbers(picture.numbers, {0, 0}, display, screen, {});
                    if (picture.watching && !picture.watchedDead && !picture.binoculars) FightCrosshair({display.x * 0.5f, display.y * 0.5f});
                });
            }

        } // namespace

        void KillcamPanel(const Snapshot& s) {
            using Clock = std::chrono::steady_clock;
            // Only one view can draw into the shared target in a frame, and the menu's may still be fading out.
            constexpr std::uint64_t MenuViewGoneMs = 100;
            KillcamLayer::Hide();
            if (Platform::TickMs() - fightViewDrawnAt < MenuViewGoneMs) return;
            const DeathRecap& recap = s.recap;
            if (killcam.diedAt != recap.diedAt) {
                killcam = {};
                killcam.diedAt = recap.diedAt;
            }

            // The kill event and the death arrive in either order.
            constexpr double KillEventMayLag = 1;
            if (!recap.killer && s.seconds - recap.diedAt < KillEventMayLag) return;
            double respawnAt = KillcamRespawnAt(s);
            if (!respawnAt) {
                if (s.seconds - recap.diedAt < RespawnMayLag) return;
                respawnAt = recap.diedAt + RespawnWhenUnknown;
            }

            const double end = recap.diedAt + KillcamAfterDeath, goneAt = respawnAt - KillcamGoneBeforeRespawn;
            killcam.skipped = goneAt - recap.diedAt < KillcamShortestShown;
            if (killcam.skipped) return;

            // The clip runs this far behind the game, at the game's own rate, so it slows with the game as a round ends.
            // It eases toward where it belongs, so a snapshot that lands a little off never shows as a jolt, jumps
            // there after it couldn't be seen, as with the menu open, and never goes back.
            const double lag = goneAt - end;
            const auto now = Clock::now();
            constexpr double MostAhead = 0.5, SmallestLead = 0.5, JumpWhenBehind = 0.5, EaseSeconds = 0.3;
            const double told = GameNow(s) - lag;
            const double sinceFrame = killcam.clockStarted ? (std::min)(MostAhead, std::chrono::duration<double>(now - killcam.clockAt).count()) : 0;
            const double moved = killcam.clock + sinceFrame * s.timeRate;
            double next = moved + (told - moved) * (1 - std::exp(-sinceFrame / EaseSeconds));
            if (!killcam.clockStarted || told - moved > JumpWhenBehind) next = told;
            killcam.clockStarted = true;
            killcam.clockAt = now;
            killcam.clock = (std::min)((std::max)(killcam.clock, next), s.seconds - SmallestLead);
            constexpr double ShownBeforeSkip = 2;
            if (SkipClicked(killcam.skipHeld) && killcam.pictureShows && killcam.shownFrom >= 0 && killcam.clock - killcam.shownFrom >= ShownBeforeSkip) killcam.cutShort = true;
            if (killcam.cutShort) {
                killcam.presence = 0;
                SoundPlayer::SetGameLevel(1);
                return;
            }
            if (killcam.clock >= end) {
                // Faded out, the game's sound is whole again now. Cut short, it comes back over a moment.
                constexpr float FadedOut = 0.1f;
                if (killcam.presence < FadedOut) SoundPlayer::SetGameLevel(1);
                return;
            }

            const Fight fight = KillcamFight(s, recap.diedAt - lag);
            const auto tracks = FightTracks(s, fight);
            killcam.skipped = !tracks.contains(LocalPlayer(s)->id);
            if (killcam.skipped) return;

            const bool inPlaceOfWorld = KillcamInPlaceOfWorld();
            const ImRect area = KillcamArea();
            const ImVec2 size = area.GetSize(), pixels = inPlaceOfWorld ? KillcamLayer::TargetSize() : size;
            if (!killcam.pictureTaken || FightView::NewPictureDue()) {
                killcam.pictureTaken = true;
                killcam.picture = TakePicture(s, fight, killcam.barFades, {.aspect = pixels.x / (std::max)(pixels.y, 1.0f)}, killcam.clock, KillcamEyes(s, tracks), killcam.pictureShows, 0, 0, true);
            }

            const FightPicture& picture = killcam.picture;
            auto frame = FightView::Draw(s.map, picture.clock, picture.camera, picture.actors, picture.shots, picture.pieces, picture.bubbles, picture.effects, pixels, Palette::WindowBg, picture.hands ? &*picture.hands : nullptr, picture.sights, {}, picture.points, picture.movers);
            frame.loaded = EasedLoaded(frame.loaded);
            killcam.pictureShows = frame.status == FightView::Status::Ready;
            // Each time it comes back into sight, as after the menu, it fades in again.
            const int frameCount = ImGui::GetFrameCount();
            if (!killcam.pictureShows || killcam.shownFrame != frameCount - 1) killcam.inSightFrom = -1;
            if (killcam.pictureShows) {
                if (killcam.inSightFrom < 0) killcam.inSightFrom = killcam.clock;
                if (killcam.shownFrom < 0) killcam.shownFrom = killcam.clock;
                killcam.shownFrame = frameCount;
            }

            killcam.presence = killcam.pictureShows ? KillcamPresence(killcam.clock, killcam.inSightFrom, end) : 0;
            // Its sound plays in place of the game's, crossing over with the picture's fades. A volume of 0 leaves the game's be.
            if (s.streams) {
                SoundPlayer::Play(*s.streams, &killcam, killcam.clock, killcam.pictureShows, ListenerOf(picture.camera), EyesHearing(s, picture), false, killcam.presence);
                if (SoundPlayer::Volume() > 0) SoundPlayer::SetGameLevel(1 - killcam.presence);
            }
            if (frame.status == FightView::Status::Failed) return;
            if (killcam.pictureShows && killcam.presence > 0.0f) worldViewReplaced.store(true, std::memory_order_release);
            if (inPlaceOfWorld) {
                if (killcam.pictureShows) KillcamUnderInterface(s, picture, frame.texture);
                return;
            }

            // Behind every other panel, which stay readable on top of it. With no background, so
            // until there is a picture the game stays in sight around the loading label.
            DrawFullscreenPictureWindow("Killcam###WolperLedgerKillcam", [&] {
                float teamsFoot = area.Min.y;
                if (killcam.pictureShows) {
                    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * killcam.presence);
                    ImGui::GetWindowDrawList()->AddRectFilled({0, 0}, ImGui::GetIO().DisplaySize, UiColor::ScaleAlpha(IM_COL32(0, 0, 0, 0x8c), ImGui::GetStyle().Alpha));
                    ImGui::GetWindowDrawList()->AddImageRounded(frame.texture, area.Min, area.Max, {0, 0}, {1, 1}, UiColor::ScaleAlpha(IM_COL32_WHITE, ImGui::GetStyle().Alpha), Metrics::WindowRounding);
                    const auto screen = ProjectToRect(picture.camera, size, area.Min);
                    FightBars(s, picture, area.Min, size, screen);
                    LockedHeadsOver(picture, screen);
                    TargetMarksOver(picture, screen, HudScale(size));
                    WorldSignsOver(picture, screen, area.Min, size);
                    ObjectiveMarksOver(picture, screen, area.Min, size);
                    FightNumbers(picture.numbers, area.Min, size, screen, NumberKeepOut(picture, area.Min, size, 0, true));
                    FightHudOver(s, picture, area.Min, size);
                    // The death recap, drawn after this, sat above the killcam's ability row last frame.
                    const ImGuiWindow* recapCard = ImGui::FindWindowByName("Death recap###WolperLedgerDeathRecap");
                    KillRewardsOver(s, picture, area.Min, size, 0, recapCard && recapCard->WasActive ? recapCard->Pos.y - ImGui::GetFontSize() * 0.5f : FLT_MAX);
                    DeathScreenOver(s, picture, area.Min, size);
                    ImmersiveRim(area);
                    if (picture.watching && !picture.watchedDead && !picture.binoculars) FightCrosshair({area.Min.x + size.x * 0.5f, area.Min.y + size.y * 0.5f});
                    // The view covers the game's own top bar, and with it the teams, the objective and the respawn timers. Whose
                    // eyes these are is the ringed icon there; the death recap names the killer.
                    teamsFoot = (std::max)(TopOver(s, picture, area, false), KillFeedOver(s, picture, area));
                    EyeOverlays(picture, area.Min, size);
                    ImGui::PopStyleVar();
                }
                LoadingOverPicture({area.Min.x, teamsFoot}, {size.x, area.Max.y - teamsFoot}, frame);
            });
        }

        bool KillcamSkippedFor(double diedAt) {
            return killcam.diedAt == diedAt && killcam.skipped;
        }

    } // namespace Detail

    using namespace Detail;

    void KeepKillcamReady() {
        static const Snapshot* readFor = nullptr;
        static bool switchWas = false, potgWas = false, lastMatchWas = false;
        static const Snapshot* savedWas = nullptr;
        static std::shared_ptr<const Snapshot> upcomingWas;
        const auto live = Runtime::Read();
        const bool switchNow = showKillcam.load(std::memory_order_relaxed);
        const bool potgNow = live && PotgShows(*live);
        const bool killcamNow = live && KillcamShows(*live);
        const bool killcamShowing = killcamNow && killcam.pictureShows && killcam.presence > 0.0f && !killcam.cutShort && !killcam.skipped;
        const PotgStatus potgState = CurrentPotgStatus();
        const bool potgShowing = potgNow && potgState.showing;
        worldViewReplaced.store(killcamShowing || potgShowing, std::memory_order_release);
        const bool matchPlay = potgNow && potgState.matchPlay;
        const bool holding = matchPlay && KillcamLayer::CanHoldPostMatch();
        KillcamLayer::HoldPostMatch(holding);
        KillcamLayer::WatchPostMatch(matchPlay);
        KillcamLayer::HidePlayHud(potgNow);
        KillcamLayer::HidePostMatch(matchPlay && (potgState.hasPlay || (holding && !potgState.decided)));
        const bool keptReady = live && (KillcamKeptReady(*live) || PlaysKeptReady(*live) || potgNow);
        constexpr std::uint64_t ReplayViewGoneMs = 100;
        const bool replayShown = Platform::TickMs() - fightViewDrawnAt < ReplayViewGoneMs;
        // The next match loads from its draft on, champion by champion as they are known, so that little or nothing is left
        // to load while it is played. Only a replay being watched goes first.
        const auto upcoming = !keptReady && !replayShown && (switchNow || PlaysSwitchedOn()) && FightView::Supported() ? Runtime::Upcoming() : nullptr;
        GameFiles::ExpectMatch(upcoming != nullptr);
        if (upcoming) {
            RequestHudArt(*upcoming, 0);
            PreloadMatch(*upcoming, KillcamFight(*upcoming, 0), {}, 0, false);
        }
        // A match kept ready while it was played stays ready once it has ended, with what only its replay reads, until the
        // next one or a saved match is opened, so that looking back at it from the lobby has nothing left to load.
        const bool lastMatch = live && !keptReady && !upcoming && !live->active && readiedSession && live->session == readiedSession && !archived;
        if (lastMatch) {
            static Fight whole;
            if (!lastMatchWas) whole = WholeMatch(*live);
            RequestHudArt(*live, live->seconds);
            PreloadMatch(*live, whole, {}, live->seconds, true);
        }
        // A saved match opened outside a match loads its replay while its other pages are read. Once its movement is in:
        // the summary it opens with has none.
        const bool playing = live && live->active;
        const Snapshot* saved = !keptReady && !upcoming && !playing && archived && !archivedPath.empty() && archived->streams && FightView::Supported() ? archived.get() : nullptr;
        if (saved) {
            static Fight whole;
            if (saved != savedWas) whole = WholeMatch(*saved);
            // The Replay page's view asks for these itself, nearest its camera first.
            if (!replayShown) {
                RequestHudArt(*saved, whole.start);
                PreloadMatch(*saved, whole, {}, whole.start, true);
            }
        }
        if (live.get() == readFor && switchNow == switchWas && potgNow == potgWas && upcoming == upcomingWas && lastMatch == lastMatchWas && saved == savedWas) return;
        readFor = live.get();
        switchWas = switchNow;
        potgWas = potgNow;
        upcomingWas = upcoming;
        lastMatchWas = lastMatch;
        savedWas = saved;
        if (live && (!archived || potgNow) && (potgNow || live->betweenRounds || !live->active || live->winningTeam >= 0)) {
            PlayOfTheGame::Request(live);
        }
        if (killcam.diedAt >= 0 && (!live || !KillcamShows(*live))) {
            killcam = {};
            KillcamLayer::Hide();
        }

        const Snapshot* match = keptReady ? live.get() : upcoming.get();
        if (match && match->session != readiedSession) {
            if (readiedSession) FightView::ReleaseMatch();
            readiedSession = match->session;
        }

        FightView::KeepReady(match ? KillcamReadied(*match, potgNow) : lastMatch ? KillcamReadied(*live, true) : saved ? KillcamReadied(*saved, true) : FightView::Readied{});
        if (!keptReady) return;
        RequestHudArt(*live, live->seconds);
        // The view asks for the champions once the map is up, and the rest waits for them.
        PreloadMatch(*live, KillcamFight(*live, 0), {}, live->seconds, false);
    }

} // namespace MatchLedger::Ui
