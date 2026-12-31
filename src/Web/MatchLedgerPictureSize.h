#pragma once

namespace MatchLedger::Web {
    // Draws the replay's 3D picture smaller, the interface staying sharp, on a graphics card that can't hold 45 pictures a
    // second at the canvas's full size. Called every frame once the replay has loaded, with the time since the last one.
    void FollowFrameRate(float frameSeconds);
} // namespace MatchLedger::Web
