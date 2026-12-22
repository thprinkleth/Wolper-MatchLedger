#pragma once

#include <memory>
#ifndef _WIN32
#include <filesystem>
#endif

namespace MatchLedger {
    struct Snapshot;
}

namespace MatchLedger::Ui {
    // True when the menu should close.
    bool Render();
    // A match followed from someone's live stream, as it arrives. A newer one of the match on show replaces it in place;
    // any other is opened on Replay only when `open`. Menu thread.
    void ShowFollowed(std::shared_ptr<const Snapshot> match, bool open);
#ifndef _WIN32
    // The browser viewer opens a match the page brought in, as History would, from the summary loaded on a worker
    // (Storage::Contents::Summary). Browser main thread.
    void OpenSavedMatch(const std::filesystem::path& path, std::shared_ptr<Snapshot> summary);
    // The browser's player: the opened match's replay alone over the whole page, through `watch`'s eyes (0 for the
    // recorder's). False until a match is open.
    bool RenderPlayer(int watch);
    bool PlayerPictureShows();
    bool PlayerFullyLoaded();
#endif
    // The panels over the game, each with a switch on the Settings view.
    bool OverlaysWanted();
    // True while a killcam, play of the round, or play of the game is covering the live world view.
    bool ReplacesWorldView();
    // While the fight view is active, keys move the camera instead of the
    // player while the pointer stays free. True when the game should not see this window message. Any thread.
    bool FlyingCaptureInput();
    bool ConsumeFlyingInput(unsigned message, unsigned long long wParam, long long lParam, void* window);
    // Once a frame, from one thread, so the pointer hides and returns without the mouse moving.
    void RefreshCursorWhenHidingChanges(void* window);
    // Each presented frame, on the presentation thread, so the killcam has nothing left to load at a death.
    void KeepKillcamReady();
    void RenderOverlays();
    bool ShowDeathRecap();
    bool ShowRoundCard();
    void SetShowDeathRecap(bool show);
    void SetShowRoundCard(bool show);
    bool ShowRivals();
    bool ShowReport();
    bool ShowKillcam();
    void SetShowRivals(bool show);
    void SetShowReport(bool show);
    void SetShowKillcam(bool show);
    bool ShowPlayOfTheGame();
    void SetShowPlayOfTheGame(bool show);
    bool ShowPlayOfTheRound();
    void SetShowPlayOfTheRound(bool show);
    // Whether the first-open sheet that asks how much to show was answered.
    bool SetupDone();
    void SetSetupDone(bool done);
    // Play camera style: 0 classic (first-person), 1 balanced, 2 cinematic, 3 random per play.
    int PlayCamera();
    void SetPlayCamera(int camera);
    // The play of the game and of the round intro: 0 stage, 1 rewind, 2 random per play.
    int PlayIntro();
    void SetPlayIntro(int intro);
    // Whether the 3D view outlines opponents behind walls, or only where they can be seen. Teammates always show.
    bool EnemiesThroughWalls();
    void SetEnemiesThroughWalls(bool on);
    // Whether the 3D view draws a circle in the team's colour on the ground under each player.
    bool ShowRings();
    void SetShowRings(bool show);
    // The free camera's field of view in degrees across. Through a player's eyes it stays the game's.
    float FreeFieldOfView();
    void SetFreeFieldOfView(float degrees);
    // Whether team cards and health bars in the 3D view mark kill streaks.
    bool ShowStreaks();
    void SetShowStreaks(bool show);
    // Experimental: through another player's eyes, the 3D view shows everyone else where that player's game had them.
    bool AsTheySawIt();
    void SetAsTheySawIt(bool on);
    // Whether a saved match's replay loads while its other pages are open, outside a match.
    bool LoadReplaysAhead();
    void SetLoadReplaysAhead(bool on);
    // Clip export (Windows): a stretch of a replay saved as a video file.
    struct ClipSettings {
        bool offered = true;
        int size = 1;            // 0 for 720p, then 1080p, 1440p and 4K.
        int rate = 1;            // 0 for 30 frames a second, then 60 and 120.
        bool underLimit = false; // Kept below `limit`.
        int limit = 10;          // MiB.
        bool hud = true;         // With the game's interface over the picture.
    };

    ClipSettings ClipExportSettings();
    void SetClipExportSettings(const ClipSettings& settings);
} // namespace MatchLedger::Ui
