#include "Storage/MatchLedgerLiveHttp.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <winhttp.h>

#include <algorithm>
#include <memory>

#include "Support/MatchLedgerText.h"
#include "src/Runtime/BuildConfig.h"

namespace MatchLedger::LiveHttp {
    namespace {
        struct InternetCloser {
            void operator()(void* handle) const {
                WinHttpCloseHandle(handle);
            }
        };

        using Internet = std::unique_ptr<void, InternetCloser>;

        std::wstring Wide(std::string_view text) {
            const int count = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
            std::wstring wide(static_cast<std::size_t>((std::max)(count, 0)), L'\0');
            if (count > 0) MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), count);
            return wide;
        }

        bool ReadBody(HINTERNET request, std::string& body) {
            constexpr std::size_t MostBytes = 64 * 1024 * 1024;
            while (true) {
                DWORD available = 0;
                if (!WinHttpQueryDataAvailable(request, &available)) return false;
                if (!available) return true;
                if (body.size() + available > MostBytes) return false;

                const auto had = body.size();
                body.resize(had + available);
                DWORD read = 0;
                if (!WinHttpReadData(request, body.data() + had, available, &read)) return false;
                body.resize(had + read);
            }
        }
    } // namespace

    std::optional<std::pair<Server, std::string>> Parse(std::string_view address) {
        Server server;
        if (address.starts_with("https://")) {
            address.remove_prefix(8);
        } else if (address.starts_with("http://")) {
            address.remove_prefix(7);
            server.secure = false;
            server.port = 80;
        } else {
            return std::nullopt;
        }

        const auto pathAt = address.find_first_of("/?#");
        std::string_view authority = address.substr(0, pathAt);
        std::string path(pathAt == std::string_view::npos ? std::string_view("/") : address.substr(pathAt));
        if (authority.empty() || authority.find('@') != std::string_view::npos) return std::nullopt;

        if (const auto colon = authority.rfind(':'); colon != std::string_view::npos && authority.find(']') == std::string_view::npos) {
            int port = 0;
            for (const char c : authority.substr(colon + 1)) {
                if (c < '0' || c > '9' || port > 65535) return std::nullopt;
                port = port * 10 + (c - '0');
            }
            if (port <= 0 || port > 65535) return std::nullopt;
            server.port = static_cast<std::uint16_t>(port);
            authority = authority.substr(0, colon);
        }

        const std::string host = Text::Lower(std::string(authority));
        const bool local = host == "localhost" || host == "127.0.0.1" || host == "[::1]";
        if (!server.secure && !local) return std::nullopt;
        server.host = Wide(host);
        return std::pair{std::move(server), std::move(path)};
    }

    std::string Response::Header(std::string_view name) const {
        const std::string wanted = "\r\n" + Text::Lower(std::string(name)) + ":";
        const std::string lower = Text::Lower(headers);
        const auto at = lower.find(wanted);
        if (at == std::string::npos) return {};

        auto start = at + wanted.size();
        const auto end = headers.find("\r\n", start);
        while (start < end && headers[start] == ' ')
            ++start;
        return headers.substr(start, end == std::string::npos ? std::string::npos : end - start);
    }

    Response Send(const Server& server, const wchar_t* method, std::string_view path, Headers headers, std::span<const std::byte> body, std::uint32_t timeoutMs) {
        Response response;
        if (body.size() > MAXDWORD) return response;

        const std::wstring agent = L"WolperMatchLedger/" + Wide(BuildConfig::ProductVersion);
        const Internet session(WinHttpOpen(agent.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
        if (!session) return response;

        const int timeout = static_cast<int>(timeoutMs);
        WinHttpSetTimeouts(session.get(), 5000, 10000, timeout, timeout);
        const Internet connection(WinHttpConnect(session.get(), server.host.c_str(), server.port, 0));
        if (!connection) return response;

        const std::wstring widePath = Wide(path);
        const Internet request(WinHttpOpenRequest(connection.get(), method, widePath.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, server.secure ? WINHTTP_FLAG_SECURE : 0));
        if (!request) return response;

        // As the report upload: a reused connection fails under Wine.
        DWORD disabled = WINHTTP_DISABLE_KEEP_ALIVE | WINHTTP_DISABLE_REDIRECTS;
        WinHttpSetOption(request.get(), WINHTTP_OPTION_DISABLE_FEATURE, &disabled, sizeof(disabled));
        // Where WinHTTP can't unpack (before Windows 8.1, or Wine), it doesn't ask for packed bodies either.
        DWORD decompression = WINHTTP_DECOMPRESSION_FLAG_GZIP;
        WinHttpSetOption(request.get(), WINHTTP_OPTION_DECOMPRESSION, &decompression, sizeof(decompression));

        std::wstring headerText;
        for (const auto& [name, value] : headers)
            headerText += Wide(name) + L": " + Wide(value) + L"\r\n";

        const auto size = static_cast<DWORD>(body.size());
        void* data = size ? const_cast<std::byte*>(body.data()) : WINHTTP_NO_REQUEST_DATA;
        const wchar_t* headerData = headerText.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headerText.c_str();
        if (!WinHttpSendRequest(request.get(), headerData, static_cast<DWORD>(headerText.size()), data, size, size, 0) || !WinHttpReceiveResponse(request.get(), nullptr)) return response;

        DWORD status = 0;
        DWORD statusBytes = sizeof(status);
        if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusBytes, WINHTTP_NO_HEADER_INDEX)) return response;

        DWORD headerBytes = 0;
        WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, WINHTTP_NO_OUTPUT_BUFFER, &headerBytes, WINHTTP_NO_HEADER_INDEX);
        if (headerBytes) {
            std::wstring raw(headerBytes / sizeof(wchar_t), L'\0');
            if (WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, raw.data(), &headerBytes, WINHTTP_NO_HEADER_INDEX)) {
                raw.resize(headerBytes / sizeof(wchar_t));
                response.headers = Text::Utf8FromWide(std::wstring_view(raw));
            }
        }

        if (!ReadBody(request.get(), response.body)) return response;
        response.status = static_cast<int>(status);
        return response;
    }
} // namespace MatchLedger::LiveHttp
