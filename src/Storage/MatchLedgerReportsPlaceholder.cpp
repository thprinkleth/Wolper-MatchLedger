#include "Storage/MatchLedgerReports.h"

// Nothing is reportable here. The browser viewer watches matches already reported or saved, as reports are sent
// from the game by the player who saw the match, and a game build without the private cheat check sends none.
namespace MatchLedger::Reports {
    bool Reportable(const Snapshot&) {
        return false;
    }

    void ReportPlayer(std::shared_ptr<const Snapshot>, int, std::span<const int>, std::string_view) {}

    void NoteReplayWatched(std::uint32_t, double) {}

    bool ReplayWatched(std::uint32_t) {
        return false;
    }

    void MatchFinished(const Recorder::SnapshotSource&) {}

    State StateOf(const Snapshot&, int) {
        return State::None;
    }
} // namespace MatchLedger::Reports
