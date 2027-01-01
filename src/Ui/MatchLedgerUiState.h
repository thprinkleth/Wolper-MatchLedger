#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "Model/MatchLedgerModel.h"
#include "Model/MatchLedgerPlayDirector.h"
#include "Storage/MatchLedgerArchive.h"
#include "Ui/MatchLedgerUi.h"
#include "ext/imgui/imgui.h"
#include "src/Platform/Ticks.h"

namespace MatchLedger::Ui::Detail {

    namespace fs = std::filesystem;
    using Archive::MatchResult;
    using Archive::Result;

    // The match's views first, through Replay, then those about every match and the product.
    enum Page {
        Scoreboard,
        Players,
        AllStats,
        Plays,
        CheatCheck,
        Replay,
        History,
        Record,
        // Windows only: the browser viewer has no live streams.
        Streaming,
        Options,
        PageCount,
        // Only the legacy style has this page.
        LegacyRankings = PageCount
    };

    struct MouseDragAnchor {
        bool holding = false;
        ImGuiMouseButton button = ImGuiMouseButton_Left;
        double pressedAt = 0;
        float travel = 0;
    };

    // A live match is played back this far behind it, so nothing it shows can be used as it happens. The Shooting
    // Range has nothing to hide and runs only as far behind as playback needs.
    inline constexpr double LiveDelaySeconds = 60.0;
    inline constexpr double RangeLiveDelaySeconds = 1.0;
    // A followed stream is already behind its match by the streamer's delay. It arrives a second at a time, so playback
    // stays this far behind its newest moment to never run out.
    inline constexpr double FollowedLeadSeconds = 3.0;
    inline constexpr std::uint64_t FlyingLapseMs = 500;
    inline constexpr std::uint64_t PreviewCaptureLapseMs = 200;
    inline constexpr std::uint64_t ResumeFlyingMs = 10000;
    // The playback runs at one of these, the middle one at first.
    inline constexpr std::array<double, 5> PlaybackSpeeds{0.25, 0.5, 1.0, 2.0, 4.0};

    // Menu, history & match selection state
    inline std::shared_ptr<const Archive::Summary> archive = std::make_shared<const Archive::Summary>();
    inline int selected = 0;
    inline int page = Scoreboard;
    // The live snapshot is replaced on every publish, so the live view is
    // keyed by session and an opened file by its immutable snapshot.
    inline std::pair<bool, std::uintptr_t> shownView{false, 0};
    inline std::shared_ptr<const Snapshot> archived;
    inline fs::path archivedPath;
    inline bool showUnfinished = false;
    inline const Snapshot* shownMatch = nullptr; // The match on screen, for values that compare a player with their team.

    // Shooting Range trip counter: horizontal distance since the last reset.
    inline double tripBase = 0;
    inline std::uint64_t tripSession = 0;
    inline int flowMetric = 0;
    inline int statsGroup = 0;
    // The Stats column the rows are sorted by, as an index into Categories(), or -1 for team order.
    inline int statsSort = -1;
    inline int feedFilter = 0;
    // Your record: the column each list (champions, players, maps) is sorted by, and which way.
    inline std::array<int, 3> recordSort{1, 1, 1};
    inline std::array<bool, 3> recordAscending{};
    // History: the column its matches are sorted by (0 the date, 1 the first figure and so on), and which way.
    inline int historySort = 0;
    inline bool historyAscending = false;
    // The match being played, or the last one, for the pages that can go back to it.
    inline std::shared_ptr<const Snapshot> liveMatch;
    // The next match followed from a live stream opens on Replay as it arrives.
    inline bool openFollowed = false;
    // History's search, kept while the menu is open.
    inline char matchSearch[64] = {};

    // Replay transport & spectator input state
    // The shown match the Replay page last opened on its whole match, keyed as shownView.
    inline std::optional<std::pair<bool, std::uintptr_t>> wholeMatchOpenedFor;
    inline double fightClock = 0;
    inline double fightClockDrawnAt = 0; // Seconds, as ReplayFrameSeconds.
    inline bool fightPlaying = false;
    // The page a play or a death was opened fullscreen from, or -1: it shows again as the fullscreen view closes.
    inline int watchReturnPage = -1;
    // The stretch of the match it was opened on: the view closes by itself as the clock plays to its end. Without an end
    // (-1), which seeking away from it leaves, only the viewer closes it.
    inline double watchReturnFrom = 0;
    inline double watchReturnTo = -1;
    inline std::pair<std::int64_t, double> fightCameraFor{-1, 0};
    // Flying holds fullscreen spectator mode. It lapses by itself once the view stops being
    // drawn, so a closed menu can never keep swallowing the player's keys.
    inline std::atomic<bool> fightFlying{false};
    inline std::atomic<std::uint64_t> fightFlyingSeen{0};
    // Small preview also captures WASD/Q/E while hovered or dragged so moving the preview doesn't move in-game.
    inline std::atomic<bool> previewCapturingKeys{false};
    inline std::atomic<std::uint64_t> previewCapturingSeen{0};
    // Minimized Replay transport shortcuts (Space, Left/Right, +/-) stay captured away from the game while Replay is open.
    inline std::atomic<bool> replayTransportKeys{false};
    inline std::atomic<std::uint64_t> replayTransportSeen{0};
    inline MouseDragAnchor previewDrag;
    inline MouseDragAnchor flyDrag;
    // The player a click would look through, lit in the view.
    inline int fightPointedAt = 0;
    inline float fightFlySpeed = 350.0f;
    inline int fightSpeed = 2;
    // The player whose eyes the view looks through, or 0, fullscreen or not.
    inline int fightWatching = 0;
    // Closing the menu lets go of the fullscreen view, which opens again with the menu unless it stayed closed longer than
    // ResumeFlyingMs.
    inline bool fightResumeFlying = false;
    inline std::uint64_t fightLeftFlyingAt = 0;
    // How far the floating view has faded in, and the last frame it was worked out.
    inline float fightFloating = 0;
    inline int fightFloatingFrame = -2;
    // The fullscreen view over the whole screen with nothing marked and no HUD, for taking pictures. Its controls show
    // until a moment, in ImGui's time, that moving the pointer puts off.
    inline bool photoMode = false;
    inline bool photoFromSmallView = false;
    inline float photoFieldOfView = 0;
    // What photo mode makes of the picture, kept until the game closes. As it stands it changes nothing.
    struct PhotoLook {
        float blur = 0; // How soon the blur sets in away from what is sharp, 0 to 1.
        float blurRadius = 0.5f;
        float focus = 0; // Engine units to what is sharp, or 0 for whatever the middle of the picture shows.
        float exposure = 0;
        // These three from -1 to 1.
        float contrast = 0;
        float saturation = 0;
        float warmth = 0;
        float vignette = 0;
        bool operator==(const PhotoLook&) const = default;
    };

    inline PhotoLook photoLook;
    // How far off what the middle of the picture shows is, in engine units.
    inline float photoAutoFocus = 0;
    inline float photoControlsShown = 0;
    inline double photoControlsUntil = 0;

    // Overlay & play settings
    inline std::atomic<bool> showDeathRecap{true};
    inline std::atomic<bool> showRoundCard{true};
    inline std::atomic<bool> showRivals{true};
    inline std::atomic<bool> showReport{true};
    inline std::atomic<bool> showKillcam{true};
    inline std::atomic<bool> showPotg{true};
    inline std::atomic<bool> showPotr{true};
    inline std::atomic<bool> enemiesThroughWalls{false};
    inline std::atomic<bool> showRings{false};
    // Degrees across the free camera's view. Photo mode starts at it and zooms in further on its own.
    inline constexpr float WidestFreeFieldOfView = 120, NarrowestFreeFieldOfView = 60, NarrowestPhotoFieldOfView = 15;
    inline std::atomic<float> freeFieldOfView{WidestFreeFieldOfView};
    // Experimental: through another player's eyes, everyone else where that player's game had them.
    inline std::atomic<bool> asTheySawIt{false};
    // A clip's stretch is being chosen on Replay, where Esc closes its menu.
    inline std::atomic<bool> clipChoosing{false};
    // What the clip menu was last set to (ClipSettings).
    inline std::atomic<int> clipSize{1};
    inline std::atomic<int> clipRate{1};
    inline std::atomic<int> clipLimit{0};
    inline std::atomic<bool> clipHud{true};
    // Play camera style: 0 classic (first-person), 1 balanced, 2 cinematic, 3 random per play.
    inline std::atomic<int> playCamera{0};
    // Intro of the play of the game as a match ends: 0 stage, 1 rewind, 2 random per match.
    inline std::atomic<int> playIntro{1};
    inline std::atomic<bool> worldViewReplaced{false};
    // The first-open sheet that asks how much to show during a match was answered.
    inline std::atomic<bool> legacyStyle{false};
    inline std::atomic<bool> setupDone{false};
    // The interface's size as the overlay last drew at it, which a module that doesn't own the
    // overlay can't read otherwise. Until then, as saved.
    inline float killcamInterfaceScale = 0;

    inline std::string SpeedText(int step) {
        const double speed = PlaybackSpeeds[static_cast<std::size_t>(step)];
        char buffer[16];
        std::snprintf(buffer, sizeof(buffer), speed < 1 ? "%.2gx" : "%.0fx", speed);
        return buffer;
    }

    inline bool ResumesFlying() {
        if (fightResumeFlying && Platform::TickMs() - fightLeftFlyingAt > ResumeFlyingMs) fightResumeFlying = photoMode = false;
        return fightResumeFlying;
    }

    inline bool Flying() {
        return fightFlying.load(std::memory_order_relaxed) && Platform::TickMs() - fightFlyingSeen.load(std::memory_order_relaxed) <= FlyingLapseMs;
    }

    inline bool PreviewCaptureActive() {
        return !Flying() && previewCapturingKeys.load(std::memory_order_relaxed) && Platform::TickMs() - previewCapturingSeen.load(std::memory_order_relaxed) <= PreviewCaptureLapseMs;
    }

    inline bool ReplayTransportCaptureActive() {
        return replayTransportKeys.load(std::memory_order_relaxed) && Platform::TickMs() - replayTransportSeen.load(std::memory_order_relaxed) <= PreviewCaptureLapseMs;
    }

    inline bool PointerFree() {
        return Flying();
    }

    inline int RandomChoice(int count) {
        static std::mt19937 generator(std::random_device{}());
        return std::uniform_int_distribution<int>(0, count - 1)(generator);
    }

    inline std::optional<PlayDirector::Pace> PickPlayPace() {
        int camera = playCamera.load(std::memory_order_relaxed);
        if (camera == 3) camera = RandomChoice(3);
        if (camera <= 0) return std::nullopt;
        return camera == 1 ? PlayDirector::Pace::Calm : PlayDirector::Pace::Energetic;
    }

    inline bool PickRewindIntro() {
        const int intro = playIntro.load(std::memory_order_relaxed);
        if (intro == 2) return RandomChoice(2) == 1;
        return intro == 1;
    }

} // namespace MatchLedger::Ui::Detail
