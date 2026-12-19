#pragma once

#include <memory>
#include <string>
#include <vector>

namespace MatchLedger {
    struct Snapshot;
}

// Follows a match someone streams to Wolper Live, from the listing or the watch link its page gives: a worker
// long-polls the server for the recording's chunks as they are released and builds the match from them
// (LiveMatch). Signed in with the personal token from the settings, which only goes to the server it was made on.
// Windows only.
namespace MatchLedger::LiveWatch {
    enum class State {
        Idle,
        Connecting,
        // The stream has a viewing password, and none (no detail) or a wrong one was given.
        NeedsPassword,
        // Signed in; nothing has reached viewers yet.
        Waiting,
        Watching,
        Ended,
        Failed
    };

    struct Status {
        State state = State::Idle;
        std::string detail;
    };

    struct ListedMatch {
        std::string id;
        // The streamer's name.
        std::string title;
        // The game's name for the map; empty until viewers reach the match, and for a match with a password.
        std::string map;
        bool needsPassword = false;
        int viewers = 0;
    };

    enum class ListState {
        NoToken,
        Loading,
        Ready,
        InvalidToken,
        Unreachable
    };

    struct Listing {
        ListState state = ListState::Loading;
        std::vector<ListedMatch> matches;
    };

    // The matches listed on Wolper Live, asked for again every 10 seconds while this is called. Call it only while they
    // are shown.
    std::shared_ptr<const Listing> Listed();
    // The watch link of a listed match, for Start.
    std::string LinkOf(const std::string& id);

    // Stops whatever was followed before. A password in the link (#p=...) is taken when none is given.
    void Start(const std::string& link, const std::string& password);
    void Stop();
    Status Read();

    // The match as far as it has come, when newer than the one taken last. Any thread.
    std::shared_ptr<const Snapshot> TakeNewest();
} // namespace MatchLedger::LiveWatch
