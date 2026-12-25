#pragma once

#include <filesystem>
#include <memory>
#include <utility>
#include "Model/MatchLedgerModel.h"
#ifdef _WIN32
#include "src/Runtime/ProductRuntimeContext.h"
#endif

// In the browser viewer (MatchLedgerRuntimeWeb.cpp) no game runs: nothing is live, and the canvas is the window.
namespace MatchLedger::Runtime {

#ifdef _WIN32
    void Update(const ProductRuntimeContext::Update& update, HWND window);
    void Tick();
#endif
    std::shared_ptr<const Snapshot> Read();

    // Any thread. Counts from the next match on. While off, matches are followed for their stats alone.
    void SetRecording(bool recording);
    bool Recording();

    // Any thread. The game's own heal feed setting as last read: 0 shows each heal, 1 leaves out overhealing, 2 only "+".
    int GameHealFeedMode();

    std::filesystem::path CookedFolder();
    bool GameWindowFocused();

    // Anchors the cursor and returns delta movement on ReturnCursor so free-cam drag never hits screen edges.
    void HoldCursorHere();
    std::pair<int, int> ReturnCursor();

#ifdef _WIN32
    // Presentation thread. Seconds between refreshes of the monitor under the game window.
    double MonitorRefreshSeconds();
#endif
    std::pair<int, int> GameWindowSize();

} // namespace MatchLedger::Runtime
