#pragma once

#include <optional>

#include "Ui/MatchLedgerUiCommon.h"

// Clip export: a stretch of a finished match's replay written as an .mp4 into the Videos folder. Each picture is drawn
// for its own moment, a frame apart, however fast the game runs meanwhile, and encoded on a thread of its own. Windows
// only; in the browser nothing is offered.
namespace MatchLedger::Ui::Detail::ClipExport {

    // Where a clip starts and ends, as marked on the timeline with I and O. Either may be missing.
    struct Marks {
        std::optional<double> start;
        std::optional<double> end;
    };

#ifdef _WIN32
    // The setting is on and this renderer can draw the view.
    bool Offered();
    // Why no clip of this match can be saved now, for a tooltip. Null when one can.
    const char* Unavailable(const Snapshot& s);
    Marks Marked(const Snapshot& s);
    void MarkStart(const Snapshot& s, double clock);
    void MarkEnd(const Snapshot& s, double clock);
    // A play or killcam opened on Replay: the sheet starts on its stretch and eyes while the clock is still inside it.
    void Suggest(const Snapshot& s, double from, double to, int watching);
    // Opens the sheet on the marked stretch, else the suggested one, else one around the clock.
    void Open(const Snapshot& s);
    // Opens it on this stretch, through this player's eyes.
    void Open(const Snapshot& s, double from, double to, int watching);
    // The sheet, after the page.
    void Sheet();
    // The sheet's picture or a clip's has the 3D view, which draws one picture a frame.
    bool HasView();
    // In place of the replay's picture while HasView.
    void Panel(ImVec2 at, ImVec2 size);
    // A clip is being made. What the button that opens the sheet says meanwhile, as "Exporting 40%".
    bool Working();
    const char* WorkingLabel();
    // The overlay has to draw for the clip alone: one is being made and no match played holds it up.
    bool WantsFrames();
    // Each frame the overlay draws while Working: the clip's next picture.
    void Step();
#else
    inline bool Offered() {
        return false;
    }

    inline const char* Unavailable(const Snapshot&) {
        return nullptr;
    }

    inline Marks Marked(const Snapshot&) {
        return {};
    }

    inline void MarkStart(const Snapshot&, double) {}
    inline void MarkEnd(const Snapshot&, double) {}
    inline void Suggest(const Snapshot&, double, double, int) {}
    inline void Open(const Snapshot&) {}
    inline void Open(const Snapshot&, double, double, int) {}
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
