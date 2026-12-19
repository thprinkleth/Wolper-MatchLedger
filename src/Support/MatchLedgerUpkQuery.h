#pragma once

#ifdef _WIN32
#include <windows.h>
#endif

#include <filesystem>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include "Assets/MatchLedgerGameFiles.h"
#include "Support/MatchLedgerText.h"

namespace MatchLedger::UpkQuery {

    using Json = nlohmann::json;
    using GameFiles::Call;

    inline Json Ask(const Call& call, const char* method, const Json& params) {
        auto reply = call(method, params);
        if (!reply.error.empty()) throw std::runtime_error(reply.error);
        return std::move(reply.result);
    }

    inline int IntOf(const Json& row, const char* field, int fallback = 0) {
        const auto it = row.find(field);
        return it != row.end() && it->is_number() ? it->get<int>() : fallback;
    }

    inline float FloatOf(const Json& row, const char* field, float fallback = 0.0f) {
        const auto it = row.find(field);
        return it != row.end() && it->is_number() ? it->get<float>() : fallback;
    }

    inline std::string TextOf(const Json& row, const char* field) {
        const auto it = row.find(field);
        return it != row.end() && it->is_string() ? it->get<std::string>() : std::string();
    }

    // Only opens assembly.dat tables when the tool says they are not open yet.
    inline void OpenTables(const Call& call) {
        if (!call("mcts.find", {{"table", "DATA_SET_BOTS"}, {"key", "BOT_ID"}, {"value", 0}}).error.empty()) {
            Ask(call, "mcts.open", Json::object());
        }
    }

    inline Json RowOf(const Call& call, const char* table, const char* key, int value) {
        const Json hits = Ask(call, "mcts.find", {{"table", table}, {"key", key}, {"value", value}});
        if (hits.empty()) return nullptr;
        return Ask(call, "mcts.rowFull", {{"path", Json::array({Json::array({table, hits[0]})})}});
    }

    inline Json RowsOf(const Call& call, const char* table, const char* filter = "") {
        constexpr int Everything = 1000000;
        return Ask(call, "mcts.rows", {{"table", table}, {"filter", filter}, {"limit", Everything}}).at("rows");
    }

    inline Json RowWhere(const Call& call, const char* table, const char* key, int value, const char* doc = nullptr) {
        Json findParams = {{"table", table}, {"key", key}, {"value", value}};
        if (doc) findParams["doc"] = doc;
        const Json hits = Ask(call, "mcts.find", findParams);
        if (hits.empty()) return nullptr;

        Json rowParams = {{"table", table}, {"offset", hits[0].get<int>()}, {"limit", 1}};
        if (doc) rowParams["doc"] = doc;
        const Json rows = Ask(call, "mcts.rows", rowParams).at("rows");
        if (rows.empty()) return nullptr;
        return rows[0].is_array() && rows[0].size() >= 2 ? rows[0][1] : rows[0];
    }

    struct Found {
        std::string package;
        int index = 0;

        auto operator<=>(const Found&) const = default;
    };

    inline std::optional<Found> FindObject(const Call& call, const std::string& name, const char* objectClass) {
        const Json hits = Ask(call, "workspace.search", {{"query", name}, {"class", objectClass}, {"exact", true}}).at("results");
        const std::string wanted = Text::Lower(name);
        for (const auto& hit : hits) {
            if (Text::Lower(hit.at("object").get<std::string>()) == wanted) {
                return Found{hit.at("path").get<std::string>(), hit.at("index").get<int>()};
            }
        }
        return std::nullopt;
    }

    inline std::optional<Found> FindObjectSoft(const Call& call, const std::string& name, const char* objectClass) {
        const auto reply = call("workspace.search", {{"query", name}, {"class", objectClass}, {"exact", true}});
        if (!reply.error.empty() || !reply.result.is_object() || !reply.result.contains("results")) return std::nullopt;
        const std::string wanted = Text::Lower(name);
        for (const auto& hit : reply.result.at("results")) {
            if (Text::Lower(hit.at("object").get<std::string>()) == wanted) {
                return Found{hit.at("path").get<std::string>(), hit.at("index").get<int>()};
            }
        }
        return std::nullopt;
    }

    inline std::optional<Found> FindResource(const Call& call, int resource, const char* objectClass) {
        const Json row = RowOf(call, "DATA_SET_RESOURCES", "RES_ID", resource);
        if (row.is_null()) return std::nullopt;
        return FindObject(call, row.at("NAME").get<std::string>(), objectClass);
    }

    // Extracts an export through UpkTool into a temporary file, calls reader(tempPath), and removes the file.
    template<class Reader>
    auto ExtractExport(const Call& call, const std::string& package, int index, const wchar_t* tag, Reader&& reader) {
        std::error_code ec;
#ifdef _WIN32
        const std::filesystem::path temp = std::filesystem::temp_directory_path(ec) / (std::wstring(tag) + L"_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(GetCurrentThreadId()) + L".bin");
#else
        const std::filesystem::path temp = std::filesystem::temp_directory_path(ec) / (std::wstring(tag) + L"_" + std::to_wstring(std::hash<std::thread::id>{}(std::this_thread::get_id())) + L".bin");
#endif

        struct Cleanup {
            std::filesystem::path path;
            ~Cleanup() {
                std::error_code ignored;
                std::filesystem::remove(path, ignored);
            }
        } cleanup{temp};

        Ask(call, "object.extract", {{"path", package}, {"index", index}, {"output", GameFiles::Utf8(temp)}});
        return reader(temp);
    }

    // UpkTool JSON property list ({name, value: {t, v}}) readers.
    inline const Json* PropField(const Json& list, std::string_view name) {
        if (!list.is_array()) return nullptr;
        for (const auto& entry : list) {
            if (entry.is_object() && entry.contains("name") && entry["name"].is_string() && Text::SameName(entry["name"].get_ref<const std::string&>(), name)) {
                return entry.contains("value") ? &entry["value"] : nullptr;
            }
        }
        return nullptr;
    }

    inline const Json* PropChild(const Json& value, std::string_view name) {
        if (!value.is_object() || !value.contains("v") || !value["v"].is_array()) return nullptr;
        return PropField(value["v"], name);
    }

    inline double PropNumber(const Json* value, double fallback = 0.0) {
        if (!value || !value->is_object() || !value->contains("v") || !(*value)["v"].is_number()) return fallback;
        return (*value)["v"].get<double>();
    }

    inline bool PropFlag(const Json* value, bool fallback = false) {
        if (!value || !value->is_object() || !value->contains("v")) return fallback;
        const auto& v = (*value)["v"];
        if (v.is_boolean()) return v.get<bool>();
        if (v.is_number()) return v.get<int>() != 0;
        return fallback;
    }

    inline std::string PropText(const Json* value) {
        if (!value || !value->is_object() || !value->contains("v") || !(*value)["v"].is_string()) return {};
        return (*value)["v"].get<std::string>();
    }

    inline const Json* PropMembers(const Json* value) {
        if (!value || !value->is_object() || !value->contains("v") || !(*value)["v"].is_array()) return nullptr;
        return &(*value)["v"];
    }

} // namespace MatchLedger::UpkQuery
