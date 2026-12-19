#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

// HTTPS for live streams: the uploader and the watcher talk to the stream server's /api/live/v1. Windows only. Every call
// blocks and may run on any thread.
namespace MatchLedger::LiveHttp {
    struct Server {
        std::wstring host;
        std::uint16_t port = 443;
        bool secure = true;
    };

    // The server of an https:// address (http:// only for this computer, for testing), and the path after it.
    std::optional<std::pair<Server, std::string>> Parse(std::string_view address);

    struct Response {
        int status = 0; // 0 when the server gave no answer.
        std::string body;
        std::string headers;

        std::string Header(std::string_view name) const;
    };

    using Headers = std::span<const std::pair<std::string_view, std::string>>;

    // Never follows a redirect, so a token never reaches another host. A gzip body arrives unpacked.
    Response Send(const Server& server, const wchar_t* method, std::string_view path, Headers headers, std::span<const std::byte> body, std::uint32_t timeoutMs);
} // namespace MatchLedger::LiveHttp
