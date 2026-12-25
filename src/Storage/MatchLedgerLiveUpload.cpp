#include "Storage/MatchLedgerLiveUpload.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "Model/MatchLedgerModel.h"
#include "Storage/MatchLedgerClientId.h"
#include "Storage/MatchLedgerLiveHttp.h"
#include "Support/MatchLedgerWorker.h"
#include "ext/json.hpp"
#include "src/Runtime/BuildConfig.h"

namespace MatchLedger::LiveUpload {
    namespace {
        using Json = nlohmann::json;
        using Clock = std::chrono::steady_clock;

        constexpr auto LongestBackoff = std::chrono::seconds(30);
        // Past this without getting through after the match ended, what is left is given up.
        constexpr auto GiveUpAfterEnd = std::chrono::minutes(5);
        constexpr std::uint32_t TimeoutMs = 20000;
        constexpr std::string_view Api = "/api/live/v1/streams";

        const LiveHttp::Server& LiveServer() {
            static const LiveHttp::Server server = LiveHttp::Parse(ServerAddress)->first;
            return server;
        }

        struct Upload {
            Settings settings;
            // The create request's fields that come from the match; those from the settings are added when it is sent.
            Json match;
            // The file's header, then its chunks in order. Each is let go once the server has it; a deque, so the
            // worker reads one while the recorder adds the next.
            std::deque<std::vector<std::byte>> pieces;
            std::size_t sent = 0;
            std::string id;
            std::string secret;
            std::uint32_t matchId = 0;
            std::uint32_t matchIdSent = 0;
            bool finished = false;
            // Stop was pressed: the server is told once, and nothing more is kept.
            bool stopped = false;
            Clock::time_point finishedAt{};
        };

        enum class Outcome {
            Progress,
            Retry,
            Done,
            Fail
        };

        class Service {
        public:
            // Never destroyed: its worker thread can outlast static destructors.
            static Service& Instance() {
                static Service& service = *new Service;
                return service;
            }

            Settings Current() {
                std::scoped_lock lock(mutex_);
                return settings_;
            }

            void Set(Settings settings) {
                settings.delaySeconds = std::clamp(settings.delaySeconds, 0, MostDelaySeconds);
                std::scoped_lock lock(mutex_);
                const bool tokenChanged = settings.token != settings_.token;
                settings_ = std::move(settings);
                if (!tokenChanged) return;
                tokenCheck_ = TokenCheck::Unchecked;
                if (status_.state != State::Failed) return;

                // A failure the new token may have fixed stops being shown as it was.
                if (!failed_)
                    status_ = {State::Idle, {}, status_.watchUrl};
                else if (failed_->id.empty())
                    status_.detail = "Retry to stream this match with the new token.";
            }

            void CheckToken() {
                std::scoped_lock lock(mutex_);
                if (settings_.token.empty()) return;
                tokenCheck_ = TokenCheck::Checking;
                if (!LaunchPinnedWorker(checking_, [this] { RunTokenCheck(); })) tokenCheck_ = TokenCheck::Unreachable;
            }

            TokenCheck CheckedToken() {
                std::scoped_lock lock(mutex_);
                return tokenCheck_;
            }

            Status Read() {
                std::scoped_lock lock(mutex_);
                Status status = status_;
                status.canRetry = failed_ != nullptr || waitingToRetry_;
                status.startAsked = startAsked_.load(std::memory_order_relaxed);
                status.inMatch = inMatch_;
                return status;
            }

            void Start() {
                std::scoped_lock lock(mutex_);
                if (inMatch_ && !Problem(settings_)) startAsked_.store(true, std::memory_order_relaxed);
            }

            void Stop() {
                {
                    std::scoped_lock lock(mutex_);
                    startAsked_.store(false, std::memory_order_relaxed);
                    failed_.reset();
                    status_ = {};
                    if (!upload_) return;
                    // The worker may be sending one of its pieces, so it lets them go itself (Step).
                    upload_->stopped = true;
                }
                wake_.notify_all();
            }

            bool StartAsked() const {
                return startAsked_.load(std::memory_order_relaxed);
            }

            void Retry() {
                {
                    std::scoped_lock lock(mutex_);
                    if (waitingToRetry_) {
                        retryNow_ = true;
                        retryBackoff_ = {};
                    } else if (!Restart()) {
                        return;
                    }
                }
                wake_.notify_all();
            }

            void Begin() {
                std::scoped_lock lock(mutex_);
                failed_.reset();
                inMatch_ = true;
            }

            StreamFile::Writer::Tap BeginAsked(const Snapshot& snapshot, std::int64_t startedAt) {
                {
                    std::scoped_lock lock(mutex_);
                    // A Start just after Stop waits, asked, until the server has been told of the stop.
                    if (upload_ && upload_->stopped) return nullptr;
                    if (!startAsked_.exchange(false, std::memory_order_relaxed)) return nullptr;
                    if (upload_ && !upload_->finished) return nullptr;
                    // The match's failed stream already has its recording: Start does what Retry would.
                    if (!failed_) return Open(snapshot, startedAt);
                    if (!Restart()) return nullptr;
                }
                wake_.notify_all();
                return nullptr;
            }

            bool Streaming() {
                std::scoped_lock lock(mutex_);
                return failed_ || (upload_ && !upload_->stopped && !upload_->finished);
            }

            void NoteMatchId(std::uint32_t matchId) {
                {
                    std::scoped_lock lock(mutex_);
                    if (!upload_ || !matchId || upload_->matchId == matchId) return;
                    upload_->matchId = matchId;
                }
                wake_.notify_all();
            }

            void Finish() {
                {
                    std::scoped_lock lock(mutex_);
                    inMatch_ = false;
                    startAsked_.store(false, std::memory_order_relaxed);
                    // A failed stream's recording is let go with the match.
                    failed_.reset();
                    if (!upload_ || upload_->finished) return;
                    upload_->finished = true;
                    upload_->finishedAt = Clock::now();
                }
                wake_.notify_all();
            }

        private:
            // Any route answers 401 to a token the server doesn't take; the listing is the lightest that needs one.
            // Checks again while a token edited during a check is asked about.
            void RunTokenCheck() {
                std::unique_lock lock(mutex_);
                while (tokenCheck_ == TokenCheck::Checking) {
                    const std::string token = settings_.token;
                    lock.unlock();
                    const std::pair<std::string_view, std::string> headers[] = {{"Authorization", "Bearer " + token}};
                    const int status = LiveHttp::Send(LiveServer(), L"GET", Api, headers, {}, TimeoutMs).status;
                    lock.lock();
                    if (settings_.token != token || tokenCheck_ != TokenCheck::Checking) continue;
                    tokenCheck_ = status == 200 ? TokenCheck::Works : status == 401 || status == 403 ? TokenCheck::Refused : TokenCheck::Unreachable;
                }
                checking_ = false;
            }

            // Under mutex_.
            StreamFile::Writer::Tap Open(const Snapshot& snapshot, std::int64_t startedAt) {
                if (settings_.token.empty()) return nullptr;

                auto upload = std::make_shared<Upload>();
                upload->settings = settings_;
                upload->match = MatchFields(snapshot, startedAt);
                upload->matchId = snapshot.matchId;
                upload->matchIdSent = snapshot.matchId;
                upload_ = upload;
                status_ = {State::Starting, {}, {}};
                LaunchPinnedWorker(running_, [this] { Run(); });
                wake_.notify_all();

                return [this, upload = std::move(upload)](std::span<const std::byte> bytes) {
                    {
                        std::scoped_lock hold(mutex_);
                        if (upload->stopped) return;
                        upload->pieces.emplace_back(bytes.begin(), bytes.end());
                    }
                    wake_.notify_all();
                };
            }

            static Json MatchFields(const Snapshot& snapshot, std::int64_t startedAt) {
                std::string title = "Match";
                for (const auto& [id, player] : snapshot.players) {
                    if (player.local && !player.name.empty()) title = player.name;
                }
                return {
                    {"protocol", 1}, {"session", std::to_string(snapshot.session)}, {"startedAt", startedAt}, {"map", snapshot.map}, {"matchId", snapshot.matchId}, {"title", title}, {"build", BuildConfig::ProductVersion},
                };
            }

            static std::string CreateBody(const Upload& upload) {
                Json body = upload.match;
                body["delaySeconds"] = upload.settings.delaySeconds;
                body["visibility"] = upload.settings.listed ? "listed" : "unlisted";
                if (!upload.settings.password.empty()) body["password"] = upload.settings.password;
                return body.dump(-1, ' ', false, Json::error_handler_t::replace);
            }

            // Under mutex_. A stream the server never created starts over with the current settings; one it has picks up
            // where it stopped.
            bool Restart() {
                if (!failed_) return false;
                if (failed_->id.empty()) {
                    if (Problem(settings_)) return false;
                    failed_->settings = settings_;
                }
                upload_ = std::move(failed_);
                status_ = {upload_->id.empty() ? State::Starting : State::Retrying, {}, status_.watchUrl};
                retryBackoff_ = {};
                LaunchPinnedWorker(running_, [this] { Run(); });
                return true;
            }

            // Nothing is created on the server before the file's header is written, so a match whose file never opens leaves no stream.
            static bool HasWork(const Upload& upload) {
                if (upload.stopped) return true;
                if (upload.id.empty()) return !upload.pieces.empty() || upload.finished;
                return upload.matchId != upload.matchIdSent || upload.sent < upload.pieces.size() || upload.finished;
            }

            void Run() {
                auto backoff = std::chrono::seconds(0);
                std::shared_ptr<Upload> upload;
                while (true) {
                    {
                        std::unique_lock lock(mutex_);
                        // A retry waits out its backoff, unless a newer match takes over or Retry asks for it now.
                        if (backoff.count()) {
                            waitingToRetry_ = true;
                            wake_.wait_for(lock, backoff, [this, &upload] { return upload_ != upload || retryNow_ || upload->stopped; });
                            waitingToRetry_ = false;
                            retryNow_ = false;
                        } else {
                            wake_.wait(lock, [this] { return !upload_ || HasWork(*upload_); });
                        }
                        if (!upload_) {
                            running_ = false;
                            return;
                        }
                        upload = upload_;
                    }

                    const Outcome outcome = Step(*upload);
                    std::scoped_lock lock(mutex_);
                    backoff = {};
                    // A newer match took over while this one was being sent.
                    if (upload_ != upload) continue;
                    // Stopped while a request was out: the next step tells the server.
                    if (upload->stopped && outcome != Outcome::Done) continue;

                    switch (outcome) {
                        case Outcome::Progress:
                            status_.state = State::Live;
                            status_.detail.clear();
                            break;
                        case Outcome::Retry:
                            if (upload->finished && Clock::now() - upload->finishedAt > GiveUpAfterEnd) {
                                status_.state = State::Failed;
                                status_.detail = "The server couldn't be reached to send the rest of the match.";
                                upload_.reset();
                                break;
                            }
                            retryBackoff_ = (std::min)(LongestBackoff, (std::max)(std::chrono::seconds(1), retryBackoff_ * 2));
                            backoff = retryBackoff_;
                            status_.state = upload->id.empty() ? State::Starting : State::Retrying;
                            status_.detail = "The server can't be reached. Trying again.";
                            break;
                        case Outcome::Done:
                            if (upload->stopped)
                                status_ = {};
                            else
                                status_ = {upload->id.empty() ? State::Idle : State::Ended, {}, status_.watchUrl};
                            upload_.reset();
                            break;
                        case Outcome::Fail:
                            upload_.reset();
                            if (!upload->finished) failed_ = upload;
                            break;
                    }
                    if (outcome != Outcome::Retry) retryBackoff_ = {};
                }
            }

            LiveHttp::Response Send(const Upload& upload, const wchar_t* method, const std::string& path, std::string_view type, std::span<const std::byte> body) {
                std::vector<std::pair<std::string_view, std::string>> headers;
                if (upload.id.empty()) {
                    headers.emplace_back("Authorization", "Bearer " + upload.settings.token);
                    headers.emplace_back("X-Tempest-Client", TempestClientId());
                } else {
                    headers.emplace_back("X-Upload-Secret", upload.secret);
                }
                if (!type.empty()) headers.emplace_back("Content-Type", std::string(type));
                return LiveHttp::Send(LiveServer(), method, path, headers, body, TimeoutMs);
            }

            // Retried with backoff, unless the server says the request itself is at fault.
            Outcome Refused(int status, const char* what) {
                if (status == 0 || status == 408 || status == 429 || status >= 500) return Outcome::Retry;

                std::string detail;
                if (status == 401 || status == 403)
                    detail = "Invalid token.";
                else if (status == 404)
                    detail = "The server has stopped this stream.";
                else
                    detail = std::string("The server refused ") + what + " (" + std::to_string(status) + ").";

                std::scoped_lock lock(mutex_);
                status_.state = State::Failed;
                status_.detail = std::move(detail);
                return Outcome::Fail;
            }

            Outcome Create(Upload& upload) {
                const std::string body = CreateBody(upload);
                const auto response = Send(upload, L"POST", std::string(Api), "application/json", std::as_bytes(std::span(body)));
                if (response.status != 201) return Refused(response.status, "the stream");

                const Json answer = Json::parse(response.body, nullptr, false);
                const bool understood = answer.is_object() && answer.contains("id") && answer["id"].is_string() && answer.contains("uploadSecret") && answer["uploadSecret"].is_string();
                if (!understood) return Refused(400, "the stream: its answer wasn't understood");

                std::scoped_lock lock(mutex_);
                upload.id = answer["id"].get<std::string>();
                upload.secret = answer["uploadSecret"].get<std::string>();
                const auto watchUrl = answer.find("watchUrl");
                status_.watchUrl = watchUrl != answer.end() && watchUrl->is_string() ? watchUrl->get<std::string>() : std::string();
                return Outcome::Progress;
            }

            Outcome SendMatchId(Upload& upload, std::uint32_t matchId) {
                const std::string body = Json{{"matchId", matchId}}.dump();
                const auto response = Send(upload, L"PATCH", std::string(Api) + "/" + upload.id, "application/json", std::as_bytes(std::span(body)));
                if (response.status != 200) return Refused(response.status, "the match's ID");

                std::scoped_lock lock(mutex_);
                upload.matchIdSent = matchId;
                return Outcome::Progress;
            }

            Outcome SendPiece(Upload& upload, std::size_t index, std::span<const std::byte> bytes) {
                const std::string path = std::string(Api) + "/" + upload.id + (index == 0 ? std::string("/header") : "/chunks/" + std::to_string(index - 1));
                const auto response = Send(upload, L"PUT", path, "application/octet-stream", bytes);
                if (response.status != 204 && response.status != 409) return Refused(response.status, "a chunk");

                // The server wants another chunk first. Those it has are let go here, so only a later one can be sent.
                std::size_t next = index + 1;
                if (response.status == 409) {
                    const std::string expected = response.Header("X-Live-Expected");
                    next = expected.empty() ? 0 : static_cast<std::size_t>(std::strtoull(expected.c_str(), nullptr, 10)) + 1;
                }

                std::scoped_lock lock(mutex_);
                if (next <= upload.sent || next > upload.pieces.size()) {
                    status_.state = State::Failed;
                    status_.detail = "The server and this match's recording no longer agree.";
                    return Outcome::Fail;
                }
                // Kept until the server has them: a match's recording can run to tens of megabytes.
                for (; upload.sent < next; ++upload.sent)
                    std::vector<std::byte>().swap(upload.pieces[upload.sent]);
                return Outcome::Progress;
            }

            // Once, whatever the answer: a stream the server never hears from again shows as stopped there in 10 minutes.
            Outcome Abort(const Upload& upload) {
                if (!upload.id.empty()) Send(upload, L"POST", std::string(Api) + "/" + upload.id + "/abort", {}, {});
                return Outcome::Done;
            }

            Outcome Step(Upload& upload) {
                std::uint32_t matchId = 0;
                std::size_t index = 0;
                std::span<const std::byte> piece;
                bool hasPiece = false;
                bool finished = false;
                bool stopped = false;
                {
                    std::scoped_lock lock(mutex_);
                    stopped = upload.stopped;
                    if (stopped) {
                        std::deque<std::vector<std::byte>>().swap(upload.pieces);
                        upload.sent = 0;
                    }
                    matchId = upload.matchId != upload.matchIdSent ? upload.matchId : 0;
                    index = upload.sent;
                    hasPiece = index < upload.pieces.size();
                    if (hasPiece) piece = upload.pieces[index];
                    finished = upload.finished;
                }

                if (stopped) return Abort(upload);
                if (upload.id.empty()) return hasPiece ? Create(upload) : Outcome::Done;
                if (matchId) return SendMatchId(upload, matchId);
                if (hasPiece) return SendPiece(upload, index, piece);
                return finished ? Outcome::Done : Outcome::Progress;
            }

            std::mutex mutex_;
            std::condition_variable wake_;
            bool running_ = false;
            bool checking_ = false;
            TokenCheck tokenCheck_ = TokenCheck::Unchecked;
            bool waitingToRetry_ = false;
            bool retryNow_ = false;
            bool inMatch_ = false;
            // Read by the recorder every second without the lock.
            std::atomic<bool> startAsked_{false};
            std::chrono::seconds retryBackoff_{0};
            Settings settings_;
            Status status_;
            std::shared_ptr<Upload> upload_;
            // The match being recorded, once its stream failed; its tap still adds to it.
            std::shared_ptr<Upload> failed_;
        };
    } // namespace

    Settings Current() {
        return Service::Instance().Current();
    }

    void Set(Settings settings) {
        Service::Instance().Set(std::move(settings));
    }

    const char* Problem(const Settings& settings) {
        if (settings.token.empty()) return "Add your personal token below.";
        return nullptr;
    }

    Status Read() {
        return Service::Instance().Read();
    }

    void CheckToken() {
        Service::Instance().CheckToken();
    }

    TokenCheck CheckedToken() {
        return Service::Instance().CheckedToken();
    }

    void Retry() {
        Service::Instance().Retry();
    }

    void Start() {
        Service::Instance().Start();
    }

    void Stop() {
        Service::Instance().Stop();
    }

    void Begin() {
        Service::Instance().Begin();
    }

    bool StartAsked() {
        return Service::Instance().StartAsked();
    }

    StreamFile::Writer::Tap BeginAsked(const Snapshot& snapshot, std::int64_t startedAt) {
        return Service::Instance().BeginAsked(snapshot, startedAt);
    }

    bool Streaming() {
        return Service::Instance().Streaming();
    }

    void NoteMatchId(std::uint32_t matchId) {
        Service::Instance().NoteMatchId(matchId);
    }

    void Finish() {
        Service::Instance().Finish();
    }
} // namespace MatchLedger::LiveUpload
