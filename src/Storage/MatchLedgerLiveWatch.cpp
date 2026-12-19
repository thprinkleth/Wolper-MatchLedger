#include "Storage/MatchLedgerLiveWatch.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "Storage/MatchLedgerLiveHttp.h"
#include "Storage/MatchLedgerLiveMatch.h"
#include "Storage/MatchLedgerLiveUpload.h"
#include "Support/MatchLedgerWorker.h"
#include "ext/json.hpp"

namespace MatchLedger::LiveWatch {
    namespace {
        using Json = nlohmann::json;

        using Clock = std::chrono::steady_clock;

        constexpr int LongPollSeconds = 25;
        constexpr std::uint32_t TimeoutMs = (LongPollSeconds + 15) * 1000;
        constexpr auto LongestBackoff = std::chrono::seconds(30);
        constexpr auto RelistEvery = std::chrono::seconds(10);
        constexpr std::uint32_t ListTimeoutMs = 10000;
        // The listing is strangers' titles: kept to what a page of rows can show.
        constexpr std::size_t MostListed = 50;
        constexpr std::size_t LongestTitle = 64;

        struct Target {
            LiveHttp::Server server;
            std::string apiPath; // /api/live/v1/streams/{id}
            std::string token;
            std::string password;
        };

        std::string Decoded(std::string_view text) {
            std::string out;
            for (std::size_t at = 0; at < text.size(); ++at) {
                if (text[at] == '%' && at + 2 < text.size()) {
                    out += static_cast<char>(std::strtol(std::string(text.substr(at + 1, 2)).c_str(), nullptr, 16));
                    at += 2;
                } else {
                    out += text[at] == '+' ? ' ' : text[at];
                }
            }
            return out;
        }

        bool StreamId(std::string_view id) {
            return !id.empty() && id.size() <= 64 && std::all_of(id.begin(), id.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_'; });
        }

        std::string TextOf(const Json& entry, const char* key) {
            const auto field = entry.find(key);
            return field != entry.end() && field->is_string() ? field->get<std::string>() : std::string();
        }

        // GET /streams: { streams: [{ id, title, map, protected, viewers, ... }] }.
        std::vector<ListedMatch> ParseListing(const std::string& body) {
            std::vector<ListedMatch> matches;
            const Json answer = Json::parse(body, nullptr, false);
            if (!answer.is_object() || !answer.contains("streams") || !answer["streams"].is_array()) return matches;
            for (const Json& entry : answer["streams"]) {
                if (matches.size() == MostListed) break;
                if (!entry.is_object()) continue;
                ListedMatch match;
                match.id = TextOf(entry, "id");
                if (!StreamId(match.id)) continue;
                match.title = TextOf(entry, "title").substr(0, LongestTitle);
                match.map = TextOf(entry, "map").substr(0, LongestTitle);
                const auto locked = entry.find("protected");
                match.needsPassword = locked != entry.end() && locked->is_boolean() && locked->get<bool>();
                const auto viewers = entry.find("viewers");
                if (viewers != entry.end() && viewers->is_number_integer()) match.viewers = static_cast<int>(std::clamp<std::int64_t>(viewers->get<std::int64_t>(), 0, 1000000));
                matches.push_back(std::move(match));
            }
            return matches;
        }

        // https://host[/prefix]/s/{id}[#p=password]; the API lives beside the page.
        std::optional<Target> TargetOf(std::string_view link, std::string& problem) {
            while (!link.empty() && (link.back() == ' ' || link.back() == '/'))
                link.remove_suffix(1);
            while (!link.empty() && link.front() == ' ')
                link.remove_prefix(1);

            std::string password;
            if (const auto hash = link.find('#'); hash != std::string_view::npos) {
                const auto fragment = link.substr(hash + 1);
                if (fragment.starts_with("p=")) password = Decoded(fragment.substr(2));
                link = link.substr(0, hash);
            }

            auto parsed = LiveHttp::Parse(link);
            const auto& path = parsed ? parsed->second : std::string();
            const auto marker = path.rfind("/s/");
            if (!parsed || marker == std::string::npos || !StreamId(std::string_view(path).substr(marker + 3))) {
                problem = "That isn't a watch link. It looks like https://your.server/s/abc123.";
                return std::nullopt;
            }

            const auto settings = LiveUpload::Current();
            if (settings.token.empty()) {
                problem = "Add your personal token on the Streaming page first.";
                return std::nullopt;
            }
            const auto own = LiveHttp::Parse(LiveUpload::ServerAddress);
            if (own->first.host != parsed->first.host || own->first.port != parsed->first.port || own->first.secure != parsed->first.secure) {
                problem = "That link is for another server, and your token only works on Wolper Live.";
                return std::nullopt;
            }

            Target target;
            target.server = std::move(parsed->first);
            target.apiPath = path.substr(0, marker) + "/api/live/v1/streams/" + path.substr(marker + 3);
            target.token = settings.token;
            target.password = std::move(password);
            return target;
        }

        class Service {
        public:
            // Never destroyed: its worker thread can outlast static destructors.
            static Service& Instance() {
                static Service& service = *new Service;
                return service;
            }

            void Start(const std::string& link, const std::string& password) {
                std::string problem;
                auto target = TargetOf(link, problem);
                std::scoped_lock lock(mutex_);
                ++generation_;
                newest_.reset();
                if (!target) {
                    target_.reset();
                    status_ = {State::Failed, std::move(problem)};
                    return;
                }
                if (!password.empty()) target->password = password;
                target_ = std::move(target);
                status_ = {State::Connecting, {}};
                LaunchPinnedWorker(running_, [this] { Run(); });
                wake_.notify_all();
            }

            void Stop() {
                std::scoped_lock lock(mutex_);
                ++generation_;
                target_.reset();
                status_ = {};
                wake_.notify_all();
            }

            Status Read() {
                std::scoped_lock lock(mutex_);
                return status_;
            }

            std::shared_ptr<const Snapshot> TakeNewest() {
                std::scoped_lock lock(mutex_);
                return std::exchange(newest_, nullptr);
            }

            std::shared_ptr<const Listing> Listed() {
                static const auto noToken = std::make_shared<const Listing>(Listing{ListState::NoToken, {}});
                std::string token = LiveUpload::Current().token;
                if (token.empty()) return noToken;

                std::scoped_lock lock(mutex_);
                if (token != listedToken_) {
                    listing_ = std::make_shared<const Listing>();
                    listedToken_ = token;
                    listedAt_ = {};
                }
                const auto now = Clock::now();
                if (!listing_running_ && (listedAt_ == Clock::time_point{} || now - listedAt_ >= RelistEvery)) {
                    listedAt_ = now;
                    LaunchPinnedWorker(listing_running_, [this, token = std::move(token)] { FetchListing(token); });
                }
                return listing_;
            }

        private:
            void FetchListing(const std::string& token) {
                auto listing = std::make_shared<Listing>();
                // A worker's throw would end the game.
                try {
                    const std::pair<std::string_view, std::string> headers[] = {{"Authorization", "Bearer " + token}};
                    const auto server = LiveHttp::Parse(LiveUpload::ServerAddress)->first;
                    const auto response = LiveHttp::Send(server, L"GET", "/api/live/v1/streams", headers, {}, ListTimeoutMs);
                    if (response.status == 200) {
                        listing->state = ListState::Ready;
                        listing->matches = ParseListing(response.body);
                    } else {
                        listing->state = response.status == 401 || response.status == 403 ? ListState::InvalidToken : ListState::Unreachable;
                    }
                } catch (...) {
                    listing->state = ListState::Unreachable;
                }

                std::scoped_lock lock(mutex_);
                listing_running_ = false;
                if (token != listedToken_) return;
                // A list once shown stays through a missed refresh.
                if (listing->state == ListState::Unreachable && listing_->state == ListState::Ready) return;
                listing_ = std::move(listing);
            }

            // False once another link was started or watching stopped.
            bool Current(std::uint64_t generation) {
                std::scoped_lock lock(mutex_);
                return generation == generation_;
            }

            void Tell(std::uint64_t generation, State state, std::string detail = {}) {
                std::scoped_lock lock(mutex_);
                if (generation == generation_) status_ = {state, std::move(detail)};
            }

            void Run() {
                while (true) {
                    std::optional<Target> target;
                    std::uint64_t generation = 0;
                    {
                        std::unique_lock lock(mutex_);
                        if (!target_) {
                            running_ = false;
                            return;
                        }
                        target = target_;
                        generation = generation_;
                    }
                    // What is followed is a stranger's data. Nothing above this thread catches, so a throw from
                    // reading it would end the game.
                    try {
                        Follow(*target, generation);
                    } catch (...) {
                        Tell(generation, State::Failed, "The stream's recording couldn't be read.");
                    }

                    std::scoped_lock lock(mutex_);
                    if (generation == generation_) target_.reset();
                }
            }

            LiveHttp::Response Get(const Target& target, const std::string& path, const std::string& readToken, const wchar_t* method = L"GET", std::span<const std::byte> body = {}) {
                std::vector<std::pair<std::string_view, std::string>> headers;
                headers.emplace_back("Authorization", "Bearer " + target.token);
                if (!readToken.empty()) headers.emplace_back("X-Read-Token", readToken);
                if (!body.empty()) headers.emplace_back("Content-Type", "application/json");
                return LiveHttp::Send(target.server, method, path, headers, body, TimeoutMs);
            }

            // A read token for the stream's password, or empty with the state told.
            std::string Unlock(const Target& target, std::uint64_t generation) {
                if (target.password.empty()) {
                    Tell(generation, State::NeedsPassword);
                    return {};
                }
                // A password from a link's #p= can be any bytes, and dump() throws at ones that aren't UTF-8.
                const std::string body = Json{{"password", target.password}}.dump(-1, ' ', false, Json::error_handler_t::replace);
                const auto response = Get(target, target.apiPath + "/access", {}, L"POST", std::as_bytes(std::span(body)));
                const Json answer = Json::parse(response.body, nullptr, false);
                if (response.status == 200 && answer.is_object() && answer.contains("token") && answer["token"].is_string()) return answer["token"].get<std::string>();
                Tell(generation, State::NeedsPassword, response.status == 429 ? "Too many wrong passwords. Wait a few minutes and try again." : "That password isn't right.");
                return {};
            }

            void Follow(const Target& target, std::uint64_t generation) {
                LiveMatch::Match match;
                std::string readToken;
                std::string after;
                auto backoff = std::chrono::seconds(0);
                bool showing = false;

                while (Current(generation)) {
                    if (backoff.count()) {
                        std::unique_lock lock(mutex_);
                        wake_.wait_for(lock, backoff, [this, generation] { return generation != generation_; });
                        if (generation != generation_) return;
                    }

                    std::string path = target.apiPath + "/file?wait=" + std::to_string(LongPollSeconds);
                    if (!after.empty()) path += "&after=" + after;
                    const auto response = Get(target, path, readToken);
                    if (!Current(generation)) return;

                    if (response.status == 401 && response.body.find("password-required") != std::string::npos) {
                        readToken = Unlock(target, generation);
                        if (readToken.empty()) return;
                        continue;
                    }
                    if (response.status == 401 || response.status == 403) {
                        Tell(generation, State::Failed, "Invalid token.");
                        return;
                    }
                    if (response.status == 404) {
                        Tell(generation, State::Failed, "There is no such stream on the server, or it has been deleted.");
                        return;
                    }
                    if (response.status != 200) {
                        backoff = (std::min)(LongestBackoff, (std::max)(std::chrono::seconds(1), backoff * 2));
                        Tell(generation, State::Connecting, "The server can't be reached. Trying again.");
                        continue;
                    }
                    backoff = {};

                    if (!match.Add(std::as_bytes(std::span(response.body)))) {
                        Tell(generation, State::Failed, "The stream's recording couldn't be read.");
                        return;
                    }
                    if (const std::string next = response.Header("X-Live-Next"); !next.empty()) after = next;

                    if (auto snapshot = match.Take()) {
                        showing = true;
                        std::scoped_lock lock(mutex_);
                        if (generation != generation_) return;
                        newest_ = std::move(snapshot);
                    }

                    const std::string state = response.Header("X-Live-State");
                    if (match.Ended() || state == "finished" || state == "stopped") {
                        Tell(generation, State::Ended, match.Ended() ? std::string() : "The streamer stopped before the match ended.");
                        return;
                    }
                    Tell(generation, showing ? State::Watching : State::Waiting);
                }
            }

            std::mutex mutex_;
            std::condition_variable wake_;
            bool running_ = false;
            std::uint64_t generation_ = 0;
            std::optional<Target> target_;
            Status status_;
            std::shared_ptr<const Snapshot> newest_;
            bool listing_running_ = false;
            std::string listedToken_;
            Clock::time_point listedAt_{};
            std::shared_ptr<const Listing> listing_ = std::make_shared<const Listing>();
        };
    } // namespace

    void Start(const std::string& link, const std::string& password) {
        Service::Instance().Start(link, password);
    }

    void Stop() {
        Service::Instance().Stop();
    }

    Status Read() {
        return Service::Instance().Read();
    }

    std::shared_ptr<const Snapshot> TakeNewest() {
        return Service::Instance().TakeNewest();
    }

    std::shared_ptr<const Listing> Listed() {
        return Service::Instance().Listed();
    }

    std::string LinkOf(const std::string& id) {
        return std::string(LiveUpload::ServerAddress) + "/s/" + id;
    }
} // namespace MatchLedger::LiveWatch
