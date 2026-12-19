#include "FightView/MatchLedgerKillcamLayer.h"

// The killcam layer draws over the game's own frame. The browser viewer has no game frame: plays and killcams show
// in the page's 3D view, as they do in the menu.
namespace MatchLedger::KillcamLayer {
    void OnPresent(const ProductPresentFrame&, bool, bool) {}

    void OnResize() {}

    void OnGameFrame() {}

    bool GameCursorShown() {
        return true;
    }

    void WatchPostMatch(bool) {}

    bool PostMatchUpFor(double) {
        return false;
    }

    void HidePostMatch(bool) {}

    void HidePlayHud(bool) {}

    bool CanHoldPostMatch() {
        return false;
    }

    void HoldPostMatch(bool) {}

    bool Available() {
        return false;
    }

    ImVec2 TargetSize() {
        return {0, 0};
    }

    void Show(ImTextureID, float, const ImDrawList*, ImVec2, bool) {}

    void Hide() {}

    bool Showing() {
        return false;
    }
} // namespace MatchLedger::KillcamLayer
