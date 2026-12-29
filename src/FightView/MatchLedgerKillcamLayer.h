#pragma once

#include <string>

#include "ext/imgui/imgui.h"

struct ProductPresentFrame;

// The killcam in place of the game's world: drawn into the back buffer when the game's world scene is finished and
// before its HUD and Scaleform interface, so the death screen, death recap, store, chat and menus stay on top of it.
// Direct3D 11 and this game build only; anywhere else Available stays false and the killcam keeps to the overlay.
namespace MatchLedger::KillcamLayer {
    // Each Present, on the presentation thread. Installs the game hooks while wanted is true, trying again every few seconds,
    // and the one that skips the world under a covering picture once worldSkipWanted is true too.
    void OnPresent(const ProductPresentFrame& frame, bool wanted, bool worldSkipWanted);
    // Before the game's buffers are resized or recreated.
    void OnResize();
    // Each frame on the game thread: while the killcam shows, the game's interface pieces for the player it watches while
    // dead (health, abilities, cards, ammo, champion meters) are held hidden; the death screen, recap, store and chat stay.
    // A held post-match move goes on here once no longer asked for.
    void OnGameFrame();
    // Whether the game's interface showed its mouse cursor at the last game frame, as with the store or a menu open,
    // or there was no match, whose screens all have one.
    bool GameCursorShown();
    // While watching, the game thread notes when the game's post-match screen comes up. Whether it has been up that long.
    void WatchPostMatch(bool watch);
    bool PostMatchUpFor(double seconds);
    // Holds the post-match screen's pieces (result, accolades, tabs, header and chat) and the victory banner hidden,
    // restored when let go.
    void HidePostMatch(bool hide);
    // While a play shows, the local player's own panel, crosshair and rounds and the team bars at the top are held hidden too.
    void HidePlayHud(bool hide);
    // While asked each frame, the client's own move from the match's outro to the post-match screen waits, at most 30 s
    // from when the game wanted it; a new map drops it. False where this game build can't be held, as on Direct3D 9.
    bool CanHoldPostMatch();
    void HoldPostMatch(bool hold);
    // Whether the game finished its world scene through the hook in the last few frames, so a picture shown now is seen.
    bool Available();
    // The back buffer's size in pixels, zero until known.
    ImVec2 TargetSize();
    // While the overlay builds: the picture to draw full screen under the game's interface from the next frame on,
    // with over drawn on it in the overlay's coordinates of display size, both at presence's opacity over the game's
    // world. The game's own nameplates and damage numbers fade out while presence is above 0. With coversWorld, at
    // presence 1 the game skips rendering its world under the picture. The picture and a copy of over are held until Hide.
    void Show(ImTextureID picture, float presence, const ImDrawList* over, ImVec2 display, bool coversWorld);
    // Takes effect at the next Present unless Show follows in the same overlay frame.
    void Hide();
    // True while the layer is drawing a killcam or play in place of the game's world.
    bool Showing();
} // namespace MatchLedger::KillcamLayer
