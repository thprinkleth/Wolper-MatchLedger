#include "Ui/MatchLedgerUiCommon.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <system_error>

#include "Assets/MatchLedgerGameFiles.h"
#include "Product/MatchLedgerRuntime.h"
#include "Storage/MatchLedgerArchive.h"
#include "Storage/MatchLedgerStorage.h"
#include "Support/MatchLedgerFightProbe.h"
#include "src/Overlay/SavedData.h"

namespace MatchLedger::Ui::Detail {

    namespace {
        namespace fs = std::filesystem;

        SavedData::Amount MeasureRecordings() {
            const auto kept = Storage::Measure(Storage::Directory());
            return {kept.recordings, kept.recordingBytes};
        }

        std::size_t RemoveRecordings() {
            const std::size_t left = Storage::RemoveRecordings(Storage::Directory());
            Archive::Refresh();
            return left;
        }

        SavedData::Amount MeasureMatches() {
            const auto kept = Storage::Measure(Storage::Directory());
            return {kept.matches, kept.statsBytes};
        }

        std::size_t RemoveMatches() {
            const std::size_t left = Storage::RemoveMatches(Storage::Directory());
            Archive::Refresh();
            return left;
        }

        SavedData::Amount MeasureLoads() {
            return {0, GameFiles::KeptBytes()};
        }

        std::size_t RemoveLoads() {
            return GameFiles::ForgetKept() ? 0 : 1;
        }

        SavedData::Amount MeasureTimings() {
            const fs::path file = FightProbe::LogPath();
            return {0, SavedData::SizeOf({&file, 1})};
        }

        // Emptied rather than deleted: the log stays open for as long as the game runs.
        std::size_t RemoveTimings() {
            std::error_code error;
            fs::resize_file(FightProbe::LogPath(), 0, error);
            return error ? 1 : 0;
        }

        enum Kind {
            RecordingFiles,
            MatchStats,
            KeptLoads,
            Timings,
        };

        constexpr SavedData::Kind Kinds[] = {
            {"Recordings", "recording", "recordings", "What the replays and plays of your saved matches are shown from.", "The matches keep their stats. This can't be undone.", MeasureRecordings, RemoveRecordings},
            {"Match stats", "match", "matches", "Everything in History and Your record.", "Their recordings go too. This can't be undone.", MeasureMatches, RemoveMatches},
            {"Loaded game files", nullptr, nullptr, "Maps, champions and effects of replays you watched, kept so they load faster.", "The next replays load slower.", MeasureLoads, RemoveLoads},
            {"Timing log", nullptr, nullptr, "Internal builds only: how long replays take to draw.", nullptr, MeasureTimings, RemoveTimings},
        };
    } // namespace

    void SavedDataSection() {
        const std::span<const SavedData::Kind> kinds(Kinds);
        const int deleted = SavedData::Section(FightProbe::Enabled ? kinds : kinds.first(Timings));
        if (deleted == MatchStats && archived) ShowLive(liveMatch);
    }

} // namespace MatchLedger::Ui::Detail
