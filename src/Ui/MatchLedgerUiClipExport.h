#pragma once

#include <optional>

#include "Ui/MatchLedgerUiCommon.h"

// Clip export: a stretch of a finished match's replay written as an .mp4 into the Videos folder. Each picture is drawn
// for its own moment, a frame apart, however fast the game runs meanwhile, and encoded on a thread of its own. Windows
// only; in the browser nothing is offered.
//
// The stretch is chosen beside the replay, which plays, seeks and moves its camera as it does without the menu. Its clip has
// one view from its first picture to its last: the one the replay has as it is exported, the free camera where it stands or
// a player's eyes. A play's clip is the play of the game's whole show instead (PlayShow).
namespace MatchLedger::Ui::Detail::ClipExport {

    // The stretch the menu is open on, and the section of the match around it that its range bar shows.
    struct Stretch {
        double from = 0;
        double to = 0;
        double seenFrom = 0;
        double seenTo = 0;
    };

    // That section and the clip in it as a timeline of the whole match shows them: across from its left edge to its right,
    // the timeline's edge towards the menu, and how far lines from there run straight before they may turn.
    struct Section {
        float left = 0;
        float right = 0;
        float clipLeft = 0;
        float clipRight = 0;
        float edge = 0;
        float bend = 0;
    };

    // Which side of the menu that timeline is on. The range bar is on the same one.
    enum class TimelineSide {
        Above,
        Below
    };

#ifdef _WIN32
    // This renderer can draw the view.
    bool Offered();
    // Why no clip of this match can be saved now, for a tooltip. Null when one can.
    const char* Unavailable(const Snapshot& s);
    // A play or killcam opened on Replay: the menu starts on its stretch while the clock is still inside it.
    void Suggest(const Snapshot& s, double from, double to);
    // That one ran to its end and its eyes were left with it: the menu goes back to them unless the camera was moved.
    void SuggestEyes(int watching);
    // Opens the menu on the suggested stretch, else one around the clock. While a clip is made it shows that one.
    void Open(const Snapshot& s);
    // Opens it on this stretch. False where it can't.
    bool Open(const Snapshot& s, double from, double to);
    // Opens the sheet that asks what a play is saved as: all of it, as the play of the game shows one.
    void AskPlay(const Snapshot& s, const PlayOfTheGame::Play& play, const std::string& title);
    bool Choosing(const Snapshot& s);
    void StopChoosing();
    // Playing stops at its end.
    std::optional<Stretch> Chosen(const Snapshot& s);
    // The menu was opened on the fullscreen view, which has stayed up since.
    bool OpenedFullscreen();
    // Widens or narrows the section around the clip.
    void ZoomSection(float steps);
    // Moves the section's start or its end, as far as the clip in it allows.
    void MoveSectionEnd(bool start, double time);
    // The menu is open on a clip without the game's interface, so the replay shows none either.
    bool PictureAlone(const Snapshot& s);
    // The menu itself, this tall at any width: the stretch on a range bar, and what the clip is saved as.
    float ControlsHeight();
    void Controls(const Snapshot& s, ImVec2 at, float width, TimelineSide timeline);
    // The section fanning out from the timeline to the range bar of the menu at `at`.
    void JoinTimeline(ImDrawList* draw, const Section& section, ImVec2 at, float width, TimelineSide timeline);
    // The sheet of a clip being made, saved or failed, after the page.
    void Sheet();
    // A clip's pictures have the 3D view.
    bool HasView();
    // In place of the replay's picture while HasView.
    void Panel(ImVec2 at, ImVec2 size);
    // A clip is being made. What the button that opens the sheet says meanwhile, as "Exporting 40%".
    bool Working();
    const char* WorkingLabel();
    // The overlay has to draw for the clip alone: one is being made and no match played holds it up, or the player is
    // told what became of it.
    bool WantsFrames();
    // Each frame the overlay draws: the clip's next pictures, or the notice that it was saved.
    void Step();
#else
    inline bool Offered() {
        return false;
    }

    inline const char* Unavailable(const Snapshot&) {
        return nullptr;
    }

    inline void Suggest(const Snapshot&, double, double) {}
    inline void SuggestEyes(int) {}
    inline void Open(const Snapshot&) {}
    inline bool Open(const Snapshot&, double, double) {
        return false;
    }

    inline void AskPlay(const Snapshot&, const PlayOfTheGame::Play&, const std::string&) {}
    inline bool Choosing(const Snapshot&) {
        return false;
    }

    inline void StopChoosing() {}
    inline std::optional<Stretch> Chosen(const Snapshot&) {
        return std::nullopt;
    }

    inline bool OpenedFullscreen() {
        return false;
    }

    inline void ZoomSection(float) {}
    inline void MoveSectionEnd(bool, double) {}
    inline bool PictureAlone(const Snapshot&) {
        return false;
    }

    inline float ControlsHeight() {
        return 0;
    }

    inline void Controls(const Snapshot&, ImVec2, float, TimelineSide) {}
    inline void JoinTimeline(ImDrawList*, const Section&, ImVec2, float, TimelineSide) {}
    inline void Sheet() {}
    inline bool HasView() {
        return false;
    }

    inline void Panel(ImVec2, ImVec2) {}
    inline bool Working() {
        return false;
    }

    inline const char* WorkingLabel() {
        return "";
    }

    inline bool WantsFrames() {
        return false;
    }

    inline void Step() {}
#endif

} // namespace MatchLedger::Ui::Detail::ClipExport
