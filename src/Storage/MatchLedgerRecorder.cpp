#include "Storage/MatchLedgerRecorder.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <chrono>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <filesystem>
#include <mutex>
#include <system_error>
#include <utility>

#include "Anticheat/FlashEventLayout.h"
#include "Storage/MatchLedgerLiveUpload.h"
#include "Storage/MatchLedgerStorage.h"
#include "Storage/MatchLedgerStreamFile.h"
#include "Support/MatchLedgerWorker.h"

namespace MatchLedger::Recorder {
    namespace {
        namespace fs = std::filesystem;
        using Clock = std::chrono::steady_clock;

        constexpr auto ChunkInterval = std::chrono::seconds(1);
        constexpr auto KeyInterval = std::chrono::seconds(10);
        constexpr auto SummaryInterval = std::chrono::seconds(30);

        struct Job {
            std::shared_ptr<const Streams> recording;
            std::uint64_t session = 0;
            std::int64_t startedAt = 0;
            std::string fileName;
            const SnapshotSource* source = nullptr;
            std::shared_ptr<const Snapshot> last; // Set when the match has ended.
        };

        class Service {
        public:
            // Never destroyed: its worker thread can outlast static destructors.
            static Service& Instance() {
                static Service& service = *new Service;
                return service;
            }

            void Begin(std::shared_ptr<Job> job) {
                {
                    std::scoped_lock lock(mutex_);
                    jobs_.push_back(std::move(job));
                    LaunchPinnedWorker(running_, [this] { Run(); });
                }
                wake_.notify_all();
            }

            void Finish(std::shared_ptr<const Snapshot> last) {
                {
                    std::scoped_lock lock(mutex_);
                    if (jobs_.empty() || jobs_.back()->last) return;
                    jobs_.back()->last = std::move(last);
                }
                wake_.notify_all();
            }

        private:
            // Gives up the thread once no match is left to write, so the next one starts a new one.
            void Run() {
                while (true) {
                    std::shared_ptr<Job> job;
                    std::shared_ptr<const Snapshot> last;
                    {
                        std::unique_lock lock(mutex_);
                        if (jobs_.empty()) {
                            running_ = false;
                            return;
                        }
                        job = jobs_.front();
                        wake_.wait_for(lock, ChunkInterval, [&job] { return job->last != nullptr; });
                        last = job->last;
                    }

                    Advance(*job, last);
                    if (!last) continue;

                    const bool written = writer_.IsOpen();
                    writer_.Close();
                    LiveUpload::Finish();
                    // The match was recorded from its start but never became one to keep (left at once): no save
                    // names this file, so it goes. Its stream has ended as any other.
                    if (written && !Storage::WorthSaving(*last)) {
                        std::error_code error;
                        fs::remove(Storage::Directory() / fs::path(job->fileName), error);
                    }
                    failed_ = false;
                    std::scoped_lock lock(mutex_);
                    jobs_.pop_front();
                }
            }

            // Nothing is on disk, and nothing streams, until the match is a real one, which leaves no file behind
            // for the Shooting Range or a replay; a match left at once loses its file when it ends (Run). Opened
            // as soon as the players are known, so a live stream starts with the match, not 30 s into it.
            bool Open(const Job& job, const Snapshot& snapshot) {
                if (failed_) return false;
                if (snapshot.session != job.session || !Storage::WorthRecording(snapshot)) return false;

                const auto directory = Storage::Directory();
                std::error_code error;
                if (!directory.empty()) fs::create_directories(directory, error);
                if (directory.empty() || error) {
                    failed_ = true;
                    return false;
                }

                // A stream is started by hand in each match (StartAskedStream); none carries over from the last.
                writer_.SetTap(nullptr);
                LiveUpload::Begin();
                failed_ = !writer_.Create(directory / fs::path(job.fileName), job.session, job.startedAt, LocalAnticheat::FlashEventLayout::kDecoderVersion);
                if (failed_) LiveUpload::Finish();
                return !failed_;
            }

            // Started by hand partway through: the stream is first sent what the file already holds.
            void StartAskedStream(const Job& job, const Snapshot& snapshot) {
                auto tap = LiveUpload::BeginAsked(snapshot, job.startedAt);
                if (tap && !writer_.CatchUp(std::move(tap))) LiveUpload::Finish();
            }

            void Advance(const Job& job, const std::shared_ptr<const Snapshot>& last) {
                const auto now = Clock::now();
                std::shared_ptr<const Snapshot> snapshot = last;

                if (!writer_.IsOpen()) {
                    if (!snapshot) snapshot = LoadNewest(*job.source);
                    if (!snapshot || !Open(job, *snapshot)) return;
                    nextKey_ = now;
                    nextSummary_ = now;
                } else if (LiveUpload::StartAsked()) {
                    if (!snapshot) snapshot = LoadNewest(*job.source);
                    if (snapshot && snapshot->session == job.session) StartAskedStream(job, *snapshot);
                }

                const auto& streams = *job.recording;
                writer_.Data(streams);

                const bool keyDue = last || now >= nextKey_;
                const bool summaryDue = last || now >= nextSummary_;
                if (keyDue || summaryDue) {
                    if (!snapshot) snapshot = LoadNewest(*job.source);
                    if (snapshot && snapshot->session == job.session) {
                        LiveUpload::NoteMatchId(snapshot->matchId);
                        if (keyDue) {
                            writer_.Key(streams, Storage::RosterJson(*snapshot));
                            nextKey_ = now + KeyInterval;
                        }
                        if (summaryDue) {
                            writer_.Summary(Storage::ToJson(*snapshot), static_cast<std::int64_t>(std::time(nullptr)));
                            nextSummary_ = now + SummaryInterval;
                        }
                    }
                }

                if (last) {
                    writer_.End(static_cast<std::int64_t>(std::time(nullptr)));
                    writer_.Flush();
                }
            }

            std::mutex mutex_;
            std::condition_variable wake_;
            std::deque<std::shared_ptr<Job>> jobs_;
            bool running_ = false;

            // Worker only.
            StreamFile::Writer writer_;
            bool failed_ = false;
            Clock::time_point nextKey_{};
            Clock::time_point nextSummary_{};
        };
    } // namespace

    void Begin(std::shared_ptr<const Streams> recording, std::uint64_t session, std::int64_t startedAt, std::string fileName, const SnapshotSource& source) {
        auto job = std::make_shared<Job>();
        job->recording = std::move(recording);
        job->session = session;
        job->startedAt = startedAt;
        job->fileName = std::move(fileName);
        job->source = &source;
        Service::Instance().Begin(std::move(job));
    }

    void Finish(std::shared_ptr<const Snapshot> last) {
        Service::Instance().Finish(std::move(last));
    }

    std::shared_ptr<const Snapshot> LoadNewest(const SnapshotSource& source) {
        const HANDLE thread = GetCurrentThread();
        const int priority = GetThreadPriority(thread);
        SetThreadPriority(thread, THREAD_PRIORITY_TIME_CRITICAL);
        auto snapshot = source.load(std::memory_order_acquire);
        SetThreadPriority(thread, priority);
        return snapshot;
    }
} // namespace MatchLedger::Recorder
