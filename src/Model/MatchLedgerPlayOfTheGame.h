#pragma once

#include <memory>
#include <vector>
#include "Model/MatchLedgerModel.h"

// Pure play-of-the-game scoring over a recorded match, computed asynchronously on a background worker.
namespace MatchLedger::PlayOfTheGame {

    struct Play {
        int player = 0;
        double start = 0.0;
        double end = 0.0;
        double score = 0.0;
        int kills = 0;
        int assists = 0;
        int chain = 0;
        int shutdowns = 0;
        int ultimateKills = 0;
        int clutches = 0;
        bool lastStand = false;
        double damage = 0.0;
        double damageOnKilled = 0.0;
        double damageTaken = 0.0;
        bool heldOn = false;
        bool objective = false;
        bool survived = true;
    };

    struct Span {
        double start = 0.0;
        double end = 0.0;
        bool going = false;
    };

    struct Plays {
        std::vector<Span> spans;
        std::vector<Play> match;
        std::vector<std::vector<Play>> rounds;

        const std::vector<Play>& RoundAt(double clock) const;

        // The round's best play that isn't the match's best, which is kept for the play of the game.
        const Play* RoundPlay(const std::vector<Play>& round) const;
    };

    // Any thread. Queues play scoring for a recording; newer requests replace queued ones.
    void Request(std::shared_ptr<const Snapshot> snapshot);

    // Any thread. Returns computed plays keyed by the recording's streams, or null while pending.
    std::shared_ptr<const Plays> Read(const Streams* recording);

} // namespace MatchLedger::PlayOfTheGame
