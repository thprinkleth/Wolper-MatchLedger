#pragma once

#include <cstddef>
#include <memory>
#include <span>

#include "Model/MatchLedgerModel.h"
#include "Storage/MatchLedgerStreamFile.h"

// A match followed from someone's live stream, as the pages show it: the save's JSON from the stream's newest summary,
// with the recording it brings growing underneath. Wolper and the browser viewer both build it from the bytes the
// server passes through. Not thread-safe; the snapshots it gives may be read from any thread.
namespace MatchLedger::LiveMatch {
    class Match {
    public:
        // The stream's next bytes, cut anywhere. False once they stop reading as a recording.
        bool Add(std::span<const std::byte> bytes) {
            return follower_.Add(bytes);
        }

        // The match as far as it has come, when anything arrived since the last one taken; null otherwise and before the
        // stream's first summary. Every one shares the same recording.
        std::shared_ptr<const Snapshot> Take();

        bool Ended() const {
            return follower_.Ended();
        }

    private:
        bool KeepsWhatIsShown(Snapshot& summary) const;

        StreamFile::Follower follower_;
        Snapshot base_;
        bool hasBase_ = false;
        std::size_t baseSummaries_ = 0;
        float takenClock_ = -1;
        bool takenEnded_ = false;
    };
} // namespace MatchLedger::LiveMatch
