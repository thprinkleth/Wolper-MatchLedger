#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "Model/MatchLedgerModel.h"

// Finished matches are kept as one JSON file each, so they can be reopened after the game restarts,
// and its track points and shots in a stream file beside it. Older files hold those as text in the
// JSON. Every function reports failure instead of throwing.
namespace MatchLedger::Storage {
    // A summary is everything but the track points and shots: most of a long match's data, and
    // read only by the fight view. Loading one stops reading as soon as it can.
    enum class Contents {
        Everything,
        Summary
    };

    // A stream file left by a match that never closed it: gives it a saved match of its own unless it
    // has one, from the newest summary inside it.
    enum class Recovery {
        Recovered,
        NothingToShow,
        Failed // Nothing is known about the file, which may do better next time.
    };

    std::filesystem::path Directory();

    // Replay segments, Shooting Range sessions and matches left within seconds are not worth reopening.
    bool WorthSaving(const Snapshot& snapshot);

    // A real match, recorded (and streamed) from its start: what WorthSaving asks but the 30 seconds. Its recording is
    // kept only if the match becomes worth saving.
    bool WorthRecording(const Snapshot& snapshot);

    std::string StreamsFileName(std::uint64_t session, std::int64_t startedAt);
    std::string ToJson(const Snapshot& snapshot);

    // Who is in the match and on what map, for a viewer joining at a stream file's key chunk.
    std::string RosterJson(const Snapshot& snapshot);

    // Writes through a temporary file, so readers never see a partial match.
    bool Save(const Snapshot& snapshot, const std::filesystem::path& directory, std::filesystem::path* written = nullptr);
    bool Load(const std::filesystem::path& path, Snapshot& snapshot, Contents contents = Contents::Everything);

    // Removes a saved match and the stream file it names.
    bool Remove(const std::filesystem::path& path, const std::string& streamsFile);

    Recovery RecoverMatch(const std::filesystem::path& streamsFile);

    // A running match's save so far, as a live recording's summary holds it, without its streams.
    bool FromSummary(std::string json, Snapshot& snapshot);

    // Saved match files, newest first.
    std::vector<std::filesystem::path> List(const std::filesystem::path& directory);

    // Stream files in a folder, and any temporary file left by a compaction that never finished.
    std::vector<std::filesystem::path> ListStreamFiles(const std::filesystem::path& directory);
} // namespace MatchLedger::Storage
