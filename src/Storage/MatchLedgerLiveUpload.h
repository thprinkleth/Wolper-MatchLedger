#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "Storage/MatchLedgerStreamFile.h"

namespace MatchLedger {
    struct Snapshot;
}

// Streams the matches Match Ledger records to a Match Ledger Live server while they are played: the recording's own
// header and chunks, as they are written to disk, each sent over HTTPS by a worker of its own (the server's
// docs/Protocol.md). The server holds them for the chosen delay before anyone can watch. Windows only.
namespace MatchLedger::LiveUpload {
    inline constexpr int MostDelaySeconds = 60;
    inline constexpr std::string_view ServerAddress = "https://wolper-live.shirolabs.dev";

    struct Settings {
        // The personal token from the server's account page, wlp_...
        std::string token;
        // Empty for none.
        std::string password;
        int delaySeconds = 30;
        // Listed on the server's front page, or watchable only through its link.
        bool listed = true;
    };

    Settings Current();
    // Takes effect from the next match, Start or Retry.
    void Set(Settings settings);

    // What keeps these settings from streaming, or null when they can.
    const char* Problem(const Settings& settings);

    enum class State {
        Idle,
        Starting,
        Live,
        Retrying,
        Ended,
        Failed
    };

    struct Status {
        State state = State::Idle;
        std::string detail;
        // The link to the match, for others to watch.
        std::string watchUrl;
        // Failed during a match that is still being recorded, or Retrying: Retry can send it again.
        bool canRetry = false;
        // Start was asked for and the recorder hasn't taken it up yet.
        bool startAsked = false;
        // A real match is being recorded, the only kind Start streams: not the Shooting Range, a replay, or the lobby.
        bool inMatch = false;
    };

    Status Read();

    // Streams the match being recorded from its start; does nothing outside one.
    void Start();
    // Ends the stream on the server and sends nothing more of this match; Start can stream it again.
    void Stop();

    enum class TokenCheck {
        Unchecked,
        Checking,
        Works,
        Refused,
        Unreachable
    };

    // Asks the server, on a worker, whether it takes the saved token. Editing the token clears the answer.
    void CheckToken();
    TokenCheck CheckedToken();

    // Tries again now: a failed stream of the match being recorded starts over with the current settings, or picks up
    // where it stopped once the server has it; a stream waiting out its backoff stops waiting.
    void Retry();

    // Recorder worker, as a real match's file is created: Start may stream it from now until Finish.
    void Begin();

    // Recorder worker, cheaply each second while a match's file is open: whether Start waits for it.
    bool StartAsked();
    // Recorder worker, then: the tap for a stream of the open match, for the writer to catch up, or null when it already
    // streams or can't.
    StreamFile::Writer::Tap BeginAsked(const Snapshot& snapshot, std::int64_t startedAt);

    // Recorder worker: whether the open match streams, or failed to and is kept for Retry.
    bool Streaming();

    // Recorder worker, now and then: the match's ID once the game has given it.
    void NoteMatchId(std::uint32_t matchId);

    // Recorder worker, once the match's file is closed or couldn't be made: what is left is sent, then the stream ends.
    void Finish();
} // namespace MatchLedger::LiveUpload
