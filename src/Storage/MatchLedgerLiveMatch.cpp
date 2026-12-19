#include "Storage/MatchLedgerLiveMatch.h"

#include <algorithm>
#include <string>
#include <utility>

#include "Storage/MatchLedgerStorage.h"

namespace MatchLedger::LiveMatch {
    // The pages keep players' ids from one frame to the next and look them up unasked, as they can in a match this
    // game recorded. A stranger's next summary could leave players out, or be another match's: it stays the same
    // match, and players it leaves out stay as they last were. False for one that would make too many.
    bool Match::KeepsWhatIsShown(Snapshot& summary) const {
        if (!hasBase_) return true;
        summary.session = base_.session;
        for (const auto& [id, player] : base_.players)
            summary.players.try_emplace(id, player);
        return summary.players.size() <= MaximumPlayers;
    }

    std::shared_ptr<const Snapshot> Match::Take() {
        bool changed = false;
        if (follower_.Summaries() != baseSummaries_) {
            baseSummaries_ = follower_.Summaries();
            Snapshot summary;
            if (Storage::FromSummary(follower_.Summary(), summary) && KeepsWhatIsShown(summary)) {
                base_ = std::move(summary);
                hasBase_ = true;
                changed = true;
            }
        }
        if (!hasBase_) return nullptr;

        const float clock = follower_.Clock();
        const bool ended = follower_.Ended();
        if (!changed && clock == takenClock_ && ended == takenEnded_) return nullptr;
        takenClock_ = clock;
        takenEnded_ = ended;

        auto match = std::make_shared<Snapshot>(base_);
        match->streams = follower_.Recording();
        match->seconds = (std::max)(match->seconds, static_cast<double>(clock));
        match->wholeMatch = true;
        match->streamsFile.clear();
        match->active = false;
        match->following = !ended;
        match->followed = true;
        return match;
    }
} // namespace MatchLedger::LiveMatch
