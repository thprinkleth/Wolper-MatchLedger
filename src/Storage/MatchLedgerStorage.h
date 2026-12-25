#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "Model/MatchLedgerModel.h"

// A match is kept as one stream file (.wls), so it can be reopened after the game restarts: its stats as the
// newest summary in there, and its recording where it has one. Older builds kept the stats as a JSON file and the
// recording in a stream file beside it, and before that as text in the JSON. Those stay as they are and open like
// any other. Every function reports failure instead of throwing.
namespace MatchLedger::Storage {
    // A summary is everything but the track points and shots: most of a long match's data, and
    // read only by the fight view. Loading one stops reading as soon as it can.
    enum class Contents {
        Everything,
        Summary
    };

    enum class Saved {
        Done,
        Later, // The recorder has yet to make or close the file, which takes it a moment.
        Failed
    };

    // What the matches folder holds, but for a match still being recorded.
    struct Kept {
        std::size_t matches = 0;
        std::uint64_t statsBytes = 0;
        std::size_t recordings = 0;
        std::uint64_t recordingBytes = 0;
    };

    std::filesystem::path Directory();

    // Replay segments, Shooting Range sessions and matches left within seconds are not worth reopening.
    bool WorthSaving(const Snapshot& snapshot);

    // A real match, recorded (and streamed) from its start: what WorthSaving asks but the 30 seconds. Its recording is
    // kept only if the match becomes worth saving.
    bool WorthRecording(const Snapshot& snapshot);

    std::string SaveFileName(std::uint64_t session, std::int64_t startedAt);
    std::string ToJson(const Snapshot& snapshot);

    // Who is in the match and on what map, for a viewer joining at a stream file's key chunk.
    std::string RosterJson(const Snapshot& snapshot);

    // Brings a finished match's file up to date with it. On the last try, a match whose recording never came to be is
    // saved without one. Never leaves a partial match for readers to see.
    Saved Save(const Snapshot& snapshot, const std::filesystem::path& directory, bool lastTry = false);

    bool Load(const std::filesystem::path& path, Snapshot& snapshot, Contents contents = Contents::Everything);

    // Removes a saved match and the stream file it names.
    bool Remove(const std::filesystem::path& path, const std::string& streamsFile);

    // A running match's save so far, as a live recording's summary holds it, without its streams.
    bool FromSummary(std::string json, Snapshot& snapshot);

    // Saved match files, newest first. One still being recorded is among them.
    std::vector<std::filesystem::path> List(const std::filesystem::path& directory);

    // Stream files in a folder, and any temporary file left by a compaction that never finished.
    std::vector<std::filesystem::path> ListStreamFiles(const std::filesystem::path& directory);

    Kept Measure(const std::filesystem::path& directory);

    // Both leave a match still being recorded alone, and return how many files they could not change.
    std::size_t RemoveRecordings(const std::filesystem::path& directory);
    std::size_t RemoveMatches(const std::filesystem::path& directory);
} // namespace MatchLedger::Storage
