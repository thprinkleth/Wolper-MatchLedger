#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

#include "Model/MatchLedgerModel.h"
#include "Storage/MatchLedgerRecorder.h"

// Reports to the report server, sent on a background thread. They are sent by the private cheat check
// (cheatcheck/); MatchLedgerReportsPlaceholder.cpp stands in without it.
namespace MatchLedger::Reports {
    enum class State {
        None,
        Sending,
        Sent,
        Failed, // Worth another try.
        Limited // DailyLimit reports were sent in the last 24 hours.
    };

    inline constexpr int DailyLimit = 25;

    // A player the cheat check did not flag is reported by hand, only once the reporter has watched this much of
    // the match's replay.
    inline constexpr double WatchBeforeReporting = 60;

    // What a reporter saw, as the report server names it. "other" may come with a note.
    inline constexpr std::string_view SeenReasons[] = {"aim", "walls", "movement", "respawn", "shields", "healing", "abilities", "other"};
    inline constexpr std::size_t MaximumNoteBytes = 200;

    // Only a match with a public ID can be reported: no replay, and not the Shooting Range.
    bool Reportable(const Snapshot& match);

    // Any thread. Sends a player of that match with the stats of everyone in it, the reporter
    // included, and its recording. Nothing is sent twice: asking again only tries again after a
    // failure. `seen` (indices into SeenReasons) makes it a report by hand, with the reporter's `note`.
    void ReportPlayer(std::shared_ptr<const Snapshot> match, int player, std::span<const int> seen = {}, std::string_view note = {});

    // UI thread: seconds of a match's replay seen playing.
    void NoteReplayWatched(std::uint32_t matchId, double seconds);
    bool ReplayWatched(std::uint32_t matchId);

    // Game thread, when a match the game ended has been published to the source. Every report sent while it
    // ran is sent again with the whole match, once the late result and findings have had time to arrive.
    void MatchFinished(const Recorder::SnapshotSource& source);

    State StateOf(const Snapshot& match, int player);
} // namespace MatchLedger::Reports
