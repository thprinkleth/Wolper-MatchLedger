#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "Model/MatchLedgerModel.h"

// What the saved matches add up to, read on a background thread so that no
// frame of a match ever waits on a file.
namespace MatchLedger::Archive {
    enum class Result {
        Unknown,
        Win,
        Loss
    };

    // Only a match the game ended has a result: the winner replicated, or the
    // game flagged it over and the team with fewer points remaining won.
    Result MatchResult(const Snapshot& s);

    // The local team's points and the other team's, where the match has a score.
    std::optional<std::pair<int, int>> Points(const Snapshot& s);

    // Another player of a saved match, as History lists and searches them.
    struct RowPlayer {
        int id = 0; // Negative for bots and players without an account.
        std::string name;
        // The name in lower case, then the account's ID where they have one.
        std::string search;
        std::string champion;
        bool together = false;                   // On the local player's team, or the first team without one.
        Detection flag = Detection::Unavailable; // What the cheat check found, where it flagged them.
        int teamPlace = 0;                       // Player::teamPlace.
    };

    // One saved match as History lists it.
    struct MatchRow {
        std::filesystem::path path;
        std::string streamsFile;
        // The game's ID for the match, or 0 for one saved without it.
        std::uint32_t matchId = 0;
        std::string map;
        std::string champion; // The local player's, or empty without one.
        int localId = 0;
        // The local player's, where the save holds them; ItemsFromReplay reads those of older saves.
        ShopSlots items;
        std::int64_t finishedAt = 0;
        double seconds = 0;
        Result result = Result::Unknown;
        // The local team's points and the other team's, or -1 without a score.
        int points = -1;
        int otherPoints = -1;
        int kills = 0;
        int deaths = 0;
        int assists = 0;
        std::int64_t damage = 0;
        std::int64_t damageTaken = 0;
        std::int64_t healing = 0;
        std::int64_t shielding = 0;
        int objective = 0;
        // Players the cheat check flagged, and the worst of their findings.
        int flagged = 0;
        Detection worstFlag = Detection::Unavailable;
        std::vector<RowPlayer> players;
    };

    struct ChampionRecord {
        std::string champion;
        int profile = 0; // Player::profile, or 0 where no match has it.
        int games = 0;
        int wins = 0;
        int losses = 0;
        std::int64_t kills = 0;
        std::int64_t deaths = 0;
        std::int64_t assists = 0;
        std::int64_t damage = 0;
        std::int64_t healing = 0;
        std::int64_t shielding = 0;
        std::uint64_t hits = 0;
        std::uint64_t shots = 0;
        double seconds = 0;
        double bestDamagePerMinute = 0;
        std::array<double, EquipSlots> damageByAbility{};
    };

    struct MetPlayer {
        int id = 0;
        std::string name;
        std::string champion; // The one they played last.
        int games = 0;
        int winsWith = 0;
        int lossesWith = 0;
        int winsAgainst = 0;
        int lossesAgainst = 0;
        std::uint64_t killsOn = 0;
        std::uint64_t deathsTo = 0;
        int flagged = 0; // Matches where the cheat check flagged them.
    };

    struct TrendBar {
        double damagePerMinute = 0;
        std::size_t match = 0; // In the summary's matches.
        int after = -1;        // Which of the summary's afterResults it counts in, or -1 for the first match.
    };

    struct WinRecord {
        std::string name;
        int wins = 0;
        int losses = 0;
    };

    // Where the local player killed and died on one map, and where anyone walked.
    struct MapSpots {
        std::vector<Position> deaths;
        std::vector<Position> kills;
        std::vector<WalkedCell> walked;
    };

    struct Summary {
        bool loaded = false;
        // False while older matches are still being read for the first time; the summary then covers what is read.
        bool complete = false;
        std::vector<MatchRow> matches; // Every saved match, newest first.
        std::size_t unreadable = 0;
        int wins = 0;
        int losses = 0;
        int run = 0;                           // The newest matches won in a row, or lost in a row as a negative number.
        std::vector<TrendBar> trend;           // Every match with a result you played in, oldest first.
        std::vector<ChampionRecord> champions; // Most played first.
        std::map<int, MetPlayer> met;          // By player ID, in matches with a result.
        std::size_t metRepeatedly = 0;
        std::vector<WinRecord> maps;
        std::vector<WinRecord> afterResults;   // After a win, one loss, two or more losses.
        std::map<std::string, MapSpots> spots; // From the most recent matches only.
    };

    struct Opened {
        std::filesystem::path path;
        std::shared_ptr<const Snapshot> snapshot;
    };

    // Any thread. Asks for a new summary; the first call starts the worker.
    void Refresh();

    // Any thread. Brings a match's file up to date on the worker once its recorder is done with it, then refreshes:
    // a long match's text takes tens of milliseconds, which the game thread must not spend.
    void Save(std::shared_ptr<const Snapshot> snapshot);

    // Any thread. Never null.
    std::shared_ptr<const Summary> Read();

    // Any thread. Reads a saved match whole on the worker, with its movement and shots. A newer
    // request replaces one not yet started.
    void Open(std::filesystem::path path);

    // Any thread. The match that request read, once, or null. The snapshot is null if it can't be read.
    std::shared_ptr<const Opened> TakeOpened();

    // Any thread. The local player's items in a saved match whose summary predates them, read once from its recording on
    // a worker of their own: those of the latest `batch` first (the rows on screen now), each batch in the order asked.
    // Null until read; empty where the recording has none.
    std::shared_ptr<const ShopSlots> ItemsFromReplay(const MatchRow& row, int batch);
} // namespace MatchLedger::Archive
