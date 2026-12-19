#include "Assets/MatchLedgerGameFiles.h"

#ifdef _WIN32
#include <windows.h>

#include <objbase.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <deque>
#include <exception>
#include <fstream>
#include <future>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string_view>
#include <thread>
#include <unordered_map>
#include "Product/MatchLedgerRuntime.h"
#include "Support/MatchLedgerFileUtil.h"

namespace MatchLedger::GameFiles {
    namespace {
        namespace fs = std::filesystem;
        using Json = nlohmann::json;

        thread_local LoadProgress* exportReportsTo = nullptr;

        void NoteExportReport(const Json& line) {
            if (!exportReportsTo) return;
            const auto event = line.find("event"), done = line.find("done"), total = line.find("total");
            if (event == line.end() || *event != "map.progress" || done == line.end() || total == line.end() || !done->is_number() || !total->is_number()) return;
            const auto all = total->get<double>();
            if (all > 0) exportReportsTo->within.store(static_cast<float>(std::clamp(done->get<double>() / all, 0.0, 1.0)));
        }

        using Tool = UpkTool::Session;

        void InBackground(std::function<void()> work) {
#ifdef _WIN32
            auto* moved = new std::function<void()>(std::move(work));
            const auto run = [](PTP_CALLBACK_INSTANCE, void* context) {
                const std::unique_ptr<std::function<void()>> owned(static_cast<std::function<void()>*>(context));
                (*owned)();
            };
            if (TrySubmitThreadpoolCallback(run, moved, nullptr)) return;
            (*moved)();
            delete moved;
#else
            std::thread(std::move(work)).detach();
#endif
        }

        // The tool's answers to reads that depend only on the game's files, kept on disk across sessions. A folder holds
        // the answers for one set of game files and one reader build, so an update or a different mod set starts a new one.
        // They are kept in two pack files with an index each, not a file per answer: a replay reads some fifteen thousand
        // answers, and opening that many files took up to a millisecond each once the game had run a while.
        // New answers go into the newer pack. Once it is past half the space, the older pack goes and a new one starts;
        // an answer read from the older pack is copied into the newer one, so the answers in use stay.
        class ReplyCache {
        public:
            // Also object.extract, whose bytes the tool writes to the file the call names instead of answering with them.
            static bool Keeps(std::string_view method) {
                static constexpr std::string_view Reads[] = {"object.get", "object.extract", "mesh.preview", "anim.preview", "particle.system", "texture.preview", "material.preview", "workspace.search", "map.scene", "mcts.find", "mcts.rowFull", "mcts.rows", "mcts.usages", "swf.bytes", "swf.tree", "swf.info", "swf.timeline", "package.open", "package.names", "wolper.wem"};
                return std::find(std::begin(Reads), std::end(Reads), method) != std::end(Reads);
            }

            // Never destroyed, as the job threads can outlast every destructor.
            static ReplyCache& Shared() {
                static ReplyCache& cache = *new ReplyCache();
                return cache;
            }

            std::optional<Reply> Find(const std::string& key) {
                const std::uint64_t hash = Hash(0xCBF29CE484222325ull, key.data(), key.size());
                const auto place = PlaceOf(hash);
                if (!place) return std::nullopt;
                std::vector<std::uint8_t> record(place->size);
                auto reply = ReadAt(place->pack->data.Get(), place->offset, record) ? Decode(record, key) : std::nullopt;
                if (!reply) {
                    Forget(hash, *place);
                    return std::nullopt;
                }
                if (place->pack->generation != newestGeneration_.load(std::memory_order_relaxed)) Later([this, hash, from = *place] { CopyForward(hash, from); });
                return reply;
            }

            // Until it is written, a read of the same answer asks the tool again.
            void Store(std::string key, Reply reply) {
                Later([this, key = std::move(key), reply = std::move(reply)] { Append(Hash(0xCBF29CE484222325ull, key.data(), key.size()), Encode(key, reply)); });
            }

        private:
            struct Pack {
                FileUtil::FileHandle data;
                FileUtil::FileHandle index; // Only the newer pack's, open to add to.
                std::uint32_t generation = 0;
            };

            struct Place {
                std::shared_ptr<const Pack> pack;
                std::uint64_t offset = 0;
                std::uint64_t size = 0;
            };

            struct IndexEntry {
                std::uint64_t hash;
                std::uint64_t offset;
                std::uint64_t size;
            };

            static constexpr std::uint32_t Magic = 0x32434C57; // "WLC2"
#ifdef _WIN32
            // A champion's clips are the largest answers, about 17 MB: this holds every champion and then some.
            static constexpr std::uint64_t LargestTotal = 3ull << 30;
#else
            // In the browser a later visit is quick only for what is kept, and a match's answers come to about
            // 0.6 GB: room for about eleven matches with nothing in common, each pack still under 4 GB.
            static constexpr std::uint64_t LargestTotal = 7ull << 30;
#endif
            static constexpr std::uint64_t GenerationBytes = LargestTotal / 2;

            ReplyCache() {
                folder_ = FolderOfThisStamp();
                if (folder_.empty()) return;
                std::vector<std::uint32_t> generations;
                std::error_code error;
                for (const auto& entry : fs::directory_iterator(folder_, error)) {
                    if (entry.path().extension() != L".pack") continue;
                    const auto stem = entry.path().stem().wstring();
                    if (!stem.empty() && std::all_of(stem.begin(), stem.end(), [](wchar_t c) { return c >= L'0' && c <= L'9'; })) generations.push_back(static_cast<std::uint32_t>(std::wcstoul(stem.c_str(), nullptr, 10)));
                }
                std::sort(generations.begin(), generations.end());
                const std::uint32_t newest = generations.empty() ? 1 : generations.back();
                for (const auto& entry : fs::directory_iterator(folder_, error)) {
                    const auto stem = entry.path().stem().wstring();
                    if (stem != std::to_wstring(newest) && stem != std::to_wstring(newest - 1)) fs::remove_all(entry.path(), error);
                }

                if (newest > 1) older_ = OpenPack(newest - 1, false);
                newest_ = OpenPack(newest, true);
                // Another game process has it to write: read what it has, add nothing.
                if (!newest_) newest_ = OpenPack(newest, false);
                if (!newest_) return;
                newestGeneration_ = newest;
                std::uint64_t size = 0;
                if (FileUtil::SizeOf(newest_->data.Get(), size)) newestEnd_ = size;
                LoadIndex(older_);
                LoadIndex(newest_);
            }

            static fs::path PackPath(const fs::path& folder, std::uint32_t generation) {
                return folder / (std::to_wstring(generation) + L".pack");
            }

            static fs::path IndexPath(const fs::path& folder, std::uint32_t generation) {
                return folder / (std::to_wstring(generation) + L".index");
            }

            std::shared_ptr<Pack> OpenPack(std::uint32_t generation, bool toAdd) const {
                auto pack = std::make_shared<Pack>();
                pack->generation = generation;
#ifdef _WIN32
                const DWORD access = toAdd ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ;
                const DWORD share = toAdd ? FILE_SHARE_READ | FILE_SHARE_DELETE : FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
                const DWORD disposition = toAdd ? OPEN_ALWAYS : OPEN_EXISTING;
                pack->data = FileUtil::FileHandle(CreateFileW(PackPath(folder_, generation).c_str(), access, share, nullptr, disposition, FILE_FLAG_OVERLAPPED, nullptr));
                if (!pack->data) return nullptr;
                if (!toAdd) return pack;
                pack->index = FileUtil::FileHandle(CreateFileW(IndexPath(folder_, generation).c_str(), GENERIC_READ | FILE_APPEND_DATA, share, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
#else
                pack->data = FileUtil::FileHandle(open(PackPath(folder_, generation).c_str(), toAdd ? O_RDWR | O_CREAT : O_RDONLY, 0644));
                if (!pack->data) return nullptr;
                if (!toAdd) return pack;
                pack->index = FileUtil::FileHandle(open(IndexPath(folder_, generation).c_str(), O_RDWR | O_APPEND | O_CREAT, 0644));
#endif
                return pack->index ? pack : nullptr;
            }

            // An entry past the end of its pack was cut short when it was written, and is left out.
            void LoadIndex(const std::shared_ptr<Pack>& pack) {
                if (!pack) return;
                std::vector<std::uint8_t> bytes;
                if (!FileUtil::ReadWholeFile(IndexPath(folder_, pack->generation), bytes)) return;
                std::uint64_t packSize = 0;
                if (!FileUtil::SizeOf(pack->data.Get(), packSize)) return;
                std::unique_lock lock(placesMutex_);
                for (std::size_t at = 0; at + sizeof(IndexEntry) <= bytes.size(); at += sizeof(IndexEntry)) {
                    IndexEntry entry{};
                    std::memcpy(&entry, bytes.data() + at, sizeof(entry));
                    if (entry.size && entry.offset <= packSize && entry.size <= packSize - entry.offset) places_[entry.hash] = {pack, entry.offset, entry.size};
                }
            }

            std::optional<Place> PlaceOf(std::uint64_t hash) {
                std::shared_lock lock(placesMutex_);
                const auto found = places_.find(hash);
                if (found == places_.end()) return std::nullopt;
                return found->second;
            }

            // One that can't be read back, as one cut short when the game closed, is asked for again and kept anew.
            void Forget(std::uint64_t hash, const Place& place) {
                std::unique_lock lock(placesMutex_);
                const auto found = places_.find(hash);
                if (found != places_.end() && found->second.pack == place.pack && found->second.offset == place.offset) places_.erase(found);
            }

            // Adding runs on one pool thread at a time, in turn, so that a burst of answers neither holds the pool's
            // threads waiting on each other nor every copied answer in memory at once.
            void Later(std::function<void()> work) {
                {
                    std::scoped_lock lock(laterMutex_);
                    later_.push_back(std::move(work));
                    if (std::exchange(adding_, true)) return;
                }
                InBackground([this] { AddInTurn(); });
            }

            void AddInTurn() {
                for (;;) {
                    std::function<void()> next;
                    {
                        std::scoped_lock lock(laterMutex_);
                        if (later_.empty()) {
                            adding_ = false;
                            return;
                        }
                        next = std::move(later_.front());
                        later_.pop_front();
                    }
                    next();
                }
            }

#ifdef _WIN32
            // The packs are opened for overlapped use, so reads on several threads don't queue behind each other on the handle.
            template<typename Start>
            static bool AtOffset(HANDLE file, std::uint64_t offset, std::size_t size, const Start& start) {
                if (size > MAXDWORD) return false;
                OVERLAPPED at{};
                at.Offset = static_cast<DWORD>(offset);
                at.OffsetHigh = static_cast<DWORD>(offset >> 32);
                at.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                if (!at.hEvent) return false;
                DWORD done = 0;
                const bool whole = (start(static_cast<DWORD>(size), &at) || GetLastError() == ERROR_IO_PENDING) && GetOverlappedResult(file, &at, &done, TRUE) && done == size;
                CloseHandle(at.hEvent);
                return whole;
            }

            static bool ReadAt(HANDLE file, std::uint64_t offset, std::span<std::uint8_t> into) {
                return AtOffset(file, offset, into.size(), [&](DWORD size, OVERLAPPED* at) { return ReadFile(file, into.data(), size, nullptr, at); });
            }

            static bool WriteAt(HANDLE file, std::uint64_t offset, std::span<const std::uint8_t> bytes) {
                return AtOffset(file, offset, bytes.size(), [&](DWORD size, OVERLAPPED* at) { return WriteFile(file, bytes.data(), size, nullptr, at); });
            }
#else
            static bool ReadAt(int file, std::uint64_t offset, std::span<std::uint8_t> into) {
                for (std::size_t done = 0; done < into.size();) {
                    const auto got = pread(file, into.data() + done, into.size() - done, static_cast<off_t>(offset + done));
                    if (got <= 0) return false;
                    done += static_cast<std::size_t>(got);
                }
                return true;
            }

            static bool WriteAt(int file, std::uint64_t offset, std::span<const std::uint8_t> bytes) {
                for (std::size_t done = 0; done < bytes.size();) {
                    const auto wrote = pwrite(file, bytes.data() + done, bytes.size() - done, static_cast<off_t>(offset + done));
                    if (wrote <= 0) return false;
                    done += static_cast<std::size_t>(wrote);
                }
                return true;
            }
#endif

            bool InNewest(std::uint64_t hash) {
                const auto place = PlaceOf(hash);
                return place && place->pack == newest_;
            }

            void CopyForward(std::uint64_t hash, const Place& from) {
                if (InNewest(hash)) return;
                std::vector<std::uint8_t> record(from.size);
                if (ReadAt(from.pack->data.Get(), from.offset, record)) Append(hash, record);
            }

            // In the browser another page of the site may add to the same pack, as two replays open at once or one
            // loaded ahead beside the one watched, so each adds at the file's own end. Two adds at once can still land
            // on the same bytes: the one overwritten reads as not kept (Decode) and is asked for again.
            void FindNewestEnd() {
#ifndef _WIN32
                if (std::uint64_t size = 0; FileUtil::SizeOf(newest_->data.Get(), size)) newestEnd_ = size;
#endif
            }

            void Append(std::uint64_t hash, const std::vector<std::uint8_t>& record) {
                if (!newest_ || !newest_->index || InNewest(hash)) return;
                FindNewestEnd();
                if (newestEnd_ && newestEnd_ + record.size() > GenerationBytes) {
                    if (!StartNewPack()) return;
                    FindNewestEnd();
                }
                if (!WriteAt(newest_->data.Get(), newestEnd_, record)) return;
                const IndexEntry entry{hash, newestEnd_, record.size()};
                if (!FileUtil::WriteAll(newest_->index.Get(), &entry, sizeof(entry))) return;
                newestEnd_ += record.size();
                std::unique_lock lock(placesMutex_);
                places_[hash] = {newest_, entry.offset, entry.size};
            }

            // The older pack goes, after any read of it in progress, as its files were opened to allow that.
            bool StartNewPack() {
                auto next = OpenPack(newest_->generation + 1, true);
                if (!next) return false;
                const auto gone = std::move(older_);
                older_ = std::move(newest_);
                older_->index.Close();
                newest_ = std::move(next);
                newestEnd_ = 0;
                newestGeneration_ = newest_->generation;
                if (!gone) return true;
                {
                    std::unique_lock lock(placesMutex_);
                    std::erase_if(places_, [&gone](const auto& each) { return each.second.pack == gone; });
                }
#ifdef _WIN32
                DeleteFileW(PackPath(folder_, gone->generation).c_str());
                DeleteFileW(IndexPath(folder_, gone->generation).c_str());
#else
                unlink(PackPath(folder_, gone->generation).c_str());
                unlink(IndexPath(folder_, gone->generation).c_str());
#endif
                return true;
            }

            static std::vector<std::uint8_t> Encode(const std::string& key, const Reply& reply) {
                const std::string result = reply.result.is_null() ? std::string() : reply.result.dump();
                std::vector<std::uint8_t> record;
                const auto put = [&record](const void* data, std::size_t size) {
                    const auto* bytes = static_cast<const std::uint8_t*>(data);
                    record.insert(record.end(), bytes, bytes + size);
                };
                const auto putNumber = [&put](auto value) { put(&value, sizeof(value)); };
                putNumber(Magic);
                putNumber(static_cast<std::uint32_t>(key.size()));
                put(key.data(), key.size());
                putNumber(static_cast<std::uint32_t>(reply.error.size()));
                putNumber(static_cast<std::uint32_t>(result.size()));
                putNumber(static_cast<std::uint32_t>(reply.payloads.size()));
                for (const auto& payload : reply.payloads)
                    putNumber(static_cast<std::uint64_t>(payload.size()));
                put(reply.error.data(), reply.error.size());
                put(result.data(), result.size());
                for (const auto& payload : reply.payloads)
                    put(payload.data(), payload.size());
                return record;
            }

            static std::optional<Reply> Decode(std::span<const std::uint8_t> rest, const std::string& key) {
                const auto take = [&rest](void* out, std::size_t size) {
                    if (rest.size() < size) return false;
                    std::memcpy(out, rest.data(), size);
                    rest = rest.subspan(size);
                    return true;
                };
                std::uint32_t magic = 0, keyLength = 0, errorLength = 0, resultLength = 0, payloadCount = 0;
                if (!take(&magic, sizeof(magic)) || magic != Magic || !take(&keyLength, sizeof(keyLength)) || keyLength != key.size() || rest.size() < keyLength) return std::nullopt;
                if (std::memcmp(rest.data(), key.data(), keyLength) != 0) return std::nullopt;
                rest = rest.subspan(keyLength);
                if (!take(&errorLength, sizeof(errorLength)) || !take(&resultLength, sizeof(resultLength)) || !take(&payloadCount, sizeof(payloadCount))) return std::nullopt;
                if (payloadCount > rest.size() / sizeof(std::uint64_t)) return std::nullopt;
                std::vector<std::uint64_t> sizes(payloadCount);
                for (auto& size : sizes)
                    take(&size, sizeof(size));
                Reply reply;
                reply.error.resize(errorLength);
                std::string result(resultLength, '\0');
                if (!take(reply.error.data(), errorLength) || !take(result.data(), resultLength)) return std::nullopt;
                if (!result.empty()) {
                    reply.result = Json::parse(result, nullptr, false);
                    if (reply.result.is_discarded()) return std::nullopt;
                }
                for (const auto size : sizes) {
                    if (size > rest.size()) return std::nullopt;
                    reply.payloads.emplace_back(rest.begin(), rest.begin() + static_cast<std::ptrdiff_t>(size));
                    rest = rest.subspan(static_cast<std::size_t>(size));
                }
                return reply;
            }

            static std::uint64_t Hash(std::uint64_t hash, const void* data, std::size_t size) {
                for (const auto byte : std::span(static_cast<const std::uint8_t*>(data), size))
                    hash = (hash ^ byte) * 0x100000001B3ull;
                return hash;
            }

#ifdef _WIN32
            static std::uint64_t HashStamp(std::uint64_t hash, const WIN32_FIND_DATAW& found) {
                hash = Hash(hash, found.cFileName, std::wcslen(found.cFileName) * sizeof(wchar_t));
                hash = Hash(hash, &found.nFileSizeLow, sizeof(found.nFileSizeLow));
                hash = Hash(hash, &found.nFileSizeHigh, sizeof(found.nFileSizeHigh));
                return Hash(hash, &found.ftLastWriteTime, sizeof(found.ftLastWriteTime));
            }

            // Of every file in the game's folder, of the tool's code, and of how answers are kept here.
            static std::optional<std::uint64_t> Stamp() {
                const auto folder = Runtime::CookedFolder();
                if (folder.empty()) return std::nullopt;
                constexpr std::string_view Layout = "packs";
                const std::uint64_t reader = UpkTool::ReaderStamp();
                std::uint64_t hash = Hash(0xCBF29CE484222325ull, &reader, sizeof(reader));
                hash = Hash(hash, Layout.data(), Layout.size());
                WIN32_FIND_DATAW found{};
                const HANDLE search = FindFirstFileExW((folder / L"*").c_str(), FindExInfoBasic, &found, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
                if (search == INVALID_HANDLE_VALUE) return std::nullopt;
                do {
                    if (!(found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) hash = HashStamp(hash, found);
                } while (FindNextFileW(search, &found));
                FindClose(search);
                return hash;
            }

            static fs::path CacheRoot() {
                wchar_t local[MAX_PATH];
                const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
                if (!length || length >= MAX_PATH) return {};
                return fs::path(local) / L"Wolper" / L"match-ledger" / L"tool-cache";
            }
#else
            // The browser's reader stamps its code with the game folder's listing, which only it can see.
            static std::optional<std::uint64_t> Stamp() {
                constexpr std::string_view Layout = "packs";
                const std::uint64_t reader = UpkTool::ReaderStamp();
                return Hash(Hash(0xCBF29CE484222325ull, &reader, sizeof(reader)), Layout.data(), Layout.size());
            }

            // The page's own storage (the origin private file system), mounted at /cache.
            static fs::path CacheRoot() {
                return "/cache/match-ledger/tool-cache";
            }
#endif

            // Other game versions' folders go, in the background: one of an older layout holds thousands of files.
            static fs::path FolderOfThisStamp() {
                const auto root = CacheRoot();
                const auto stamp = Stamp();
                if (root.empty() || !stamp) return {};
                char name[17];
                std::snprintf(name, sizeof(name), "%016llx", static_cast<unsigned long long>(*stamp));
                const auto current = root / name;
                std::error_code error;
                fs::create_directories(current, error);
                if (error) return {};
                InBackground([root, current] {
                    std::error_code ignored;
                    for (const auto& entry : fs::directory_iterator(root, ignored))
                        if (entry.path() != current) fs::remove_all(entry.path(), ignored);
                });
                return current;
            }

            fs::path folder_;
            std::shared_ptr<Pack> newest_, older_; // Past the constructor, only while adding.
            std::uint64_t newestEnd_ = 0;
            std::atomic<std::uint32_t> newestGeneration_{0};
            std::shared_mutex placesMutex_;
            std::unordered_map<std::uint64_t, Place> places_;
            std::mutex laterMutex_;
            std::deque<std::function<void()>> later_;
            bool adding_ = false;
        };

        std::optional<std::vector<std::uint8_t>> ReadWhole(const fs::path& file) {
            std::ifstream in(file, std::ios::binary | std::ios::ate);
            if (!in) return std::nullopt;
            std::vector<std::uint8_t> bytes(static_cast<std::size_t>((std::max<std::streamoff>)(in.tellg(), 0)));
            in.seekg(0);
            if (!in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) return std::nullopt;
            return bytes;
        }

        bool WriteWhole(const fs::path& file, const std::vector<std::uint8_t>& bytes) {
            std::ofstream out(file, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            return static_cast<bool>(out);
        }

        // The one open tool, which the job threads take turns on a call at a time, or in the browser call side by side
        // once its first call has opened it (UpkTool::CallsSideBySide). It opens at its first call. One that stopped
        // stays stopped until the next job starts, so a tool that can't open isn't tried at every call.
        class SharedTool {
        public:
            // The answer is parsed after the tool is let go, so the other job threads can use it meanwhile.
            Reply Call(const char* method, const Json& params, bool& stopped) {
                if (std::string_view(method) == "package.close") {
                    Close(params);
                    return {};
                }
                UpkTool::UnparsedReply reply;
                {
                    std::unique_lock lock(mutex_);
                    const bool opens = !tool_;
                    if (opens) tool_ = std::make_shared<Tool>(NoteExportReport);
                    // A call under way keeps the tool it was made on, whoever takes this one meanwhile.
                    const std::shared_ptr<Tool> tool = tool_;
                    if (UpkTool::CallsSideBySide && !opens) lock.unlock();
                    reply = tool->CallUnparsed(method, params);
                    if (reply.error.find("mcts.open first") != std::string::npos && tool->CallUnparsed("mcts.open", Json::object()).error.empty()) reply = tool->CallUnparsed(method, params);
                    stopped = tool->HasStopped();
                    if (lock) CloseQueued();
                }
                return std::move(reply).Parse();
            }

            void ReplaceIfStopped() {
                std::shared_ptr<Tool> stopped;
                std::scoped_lock lock(mutex_);
                if (tool_ && tool_->HasStopped()) stopped = std::move(tool_);
            }

            // Closing frees everything the tool read, which takes a moment, so the caller lets go of it outside its own locks.
            std::shared_ptr<Tool> Take() {
                std::scoped_lock lock(mutex_);
                return std::move(tool_);
            }

        private:
            // A job closes every package it read, nearly always with every answer kept, so the tool never opened them.
            // One that would wait for another call is left for that call to make on its way out.
            void Close(const Json& params) {
                std::unique_lock lock(mutex_, std::try_to_lock);
                if (!lock) {
                    std::scoped_lock queue(closesMutex_);
                    closes_.push_back(params);
                    return;
                }
                if (tool_ && tool_->Opened()) tool_->CallUnparsed("package.close", params);
                CloseQueued();
            }

            // Under mutex_.
            void CloseQueued() {
                std::vector<Json> closes;
                {
                    std::scoped_lock queue(closesMutex_);
                    closes.swap(closes_);
                }
                if (!tool_ || !tool_->Opened()) return;
                for (const auto& params : closes)
                    tool_->CallUnparsed("package.close", params);
            }

            std::mutex mutex_;
            std::shared_ptr<Tool> tool_;
            std::mutex closesMutex_;
            std::vector<Json> closes_;
        };

        // What the jobs call: kept answers first, then the tool. A load that finds its tables' first answers kept
        // starts the tool without them, so a read that needs them opens them and asks again. The tool's own refusals,
        // as a mesh with no such level of detail, are kept too, but not a tool that stopped or wasn't ready.
        Reply CallThrough(SharedTool& tool, const char* method, const Json& params) {
            const bool kept = ReplyCache::Keeps(method);
            const bool extracts = std::string_view(method) == "object.extract";
            const auto out = extracts ? fs::u8path(params.value("out", std::string())) : fs::path();
            std::string key;
            if (kept) {
                Json keyed = params;
                if (extracts) keyed.erase("out");
                key = std::string(method) + "\n" + keyed.dump();
                if (auto found = ReplyCache::Shared().Find(key)) {
                    if (!extracts || !found->error.empty()) return std::move(*found);
                    if (found->payloads.size() == 1 && WriteWhole(out, found->payloads[0])) return {found->error, std::move(found->result), {}};
                }
            }

            bool stopped = false;
            Reply reply = tool.Call(method, params, stopped);
            if (!kept || stopped || reply.error.find("workspace") != std::string::npos || reply.error.find("mcts.open") != std::string::npos || reply.error.find("no document") != std::string::npos) return reply;
            if (!extracts || !reply.error.empty()) {
                ReplyCache::Shared().Store(std::move(key), reply);
            } else if (auto bytes = ReadWhole(out)) {
                ReplyCache::Shared().Store(std::move(key), {{}, reply.result, {std::move(*bytes)}});
            }
            return reply;
        }

        // Threads side by side in each worker. The game shares its cores and cache with every one, and four side by side
        // slowed its frames while a killcam loaded, so two while a match is played; outside one, as when a saved match
        // loads from the lobby, up to six where the processor has the cores for them.
        unsigned SideBySide() {
            constexpr unsigned InMatch = 2;
            const auto live = Runtime::Read();
            if (live && live->active) return InMatch;
            static const unsigned outside = std::clamp(std::thread::hardware_concurrency() / 4, InMatch, 6u);
            return outside;
        }

        // Nothing ever waits for its threads: static destructors run under the C runtime's exit lock, which a job takes to
        // start a static of its own, and a module's under the loader lock, which a thread takes to exit. So a thread runs
        // only while jobs wait and a moment after, holds the module loaded meanwhile, and stops with the process at an exit.
        class Worker {
        public:
            // Never destroyed, as their threads can outlast every destructor.
            static Worker& WithTool() {
                // Most of a job's time goes to reading kept answers and to parsing what comes back, not to the tool, so the
                // other threads keep the tool busy meanwhile.
                // Long enough to bridge the gaps within a wave of loads (the map, then the champions, then each effect as it's
                // first seen). After a wave the tool holds gigabytes, and starting it again takes well under a second.
                constexpr auto KeepToolOpen = std::chrono::seconds(5);
                static Worker& worker = *new Worker(KeepToolOpen);
                return worker;
            }

            // Baking a champion or reading a map takes a few hundred milliseconds of one core each. At least two, so that a
            // projectile's flight never waits behind a map's reading, which waits on the tool.
            static Worker& Aside() {
                constexpr auto KeepThreadOpen = std::chrono::seconds(3);
                static Worker& worker = *new Worker(KeepThreadOpen);
                return worker;
            }

            void Post(Job job, Priority priority, const char* reading, std::string key) {
                const unsigned width = SideBySide();
                std::scoped_lock lock(mutex_);
                Keyed keyed{std::move(key), std::move(job), reading};
                if (priority == Priority::Idle) {
                    idle_.push_back(std::move(keyed));
                } else if (priority == Priority::Urgent) {
                    jobs_.push_front(std::move(keyed));
                } else {
                    jobs_.push_back(std::move(keyed));
                }
                ++postedCount_;
                posted_.notify_one();
                if (running_ >= width || (running_ && waiting_ >= jobs_.size() + idle_.size())) return;
#ifdef _WIN32
                HMODULE module = nullptr;
                if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&Thread), &module)) return;
                auto* started = new Started{this, module};
                if (HANDLE thread = CreateThread(nullptr, 0, &Thread, started, 0, nullptr)) {
                    // The tool's threads parse and bake what the tool sends, so they give way to the game as the bakers do.
                    SetThreadPriority(thread, THREAD_PRIORITY_BELOW_NORMAL);
                    CloseHandle(thread);
                    ++running_;
                } else {
                    delete started;
                    FreeLibrary(module);
                }
#else
                std::thread([this] {
                    RunWaitingJobs();
                    CloseToolIfIdle();
                }).detach();
                ++running_;
#endif
            }

            void Promote(const std::string& key, Priority priority) {
                if (priority == Priority::Idle) return;
                std::scoped_lock lock(mutex_);
                const auto named = [&key](const Keyed& each) { return each.key == key; };
                // An idle job goes to wait in turn or ahead, one in turn only ahead.
                std::deque<Keyed>* from = &idle_;
                auto waiting = std::find_if(idle_.begin(), idle_.end(), named);
                if (waiting == idle_.end() && priority == Priority::Urgent) {
                    from = &jobs_;
                    waiting = std::find_if(jobs_.begin(), jobs_.end(), named);
                }
                if (waiting == from->end()) return;
                Keyed moved = std::move(*waiting);
                from->erase(waiting);
                if (priority == Priority::Urgent) {
                    jobs_.push_front(std::move(moved));
                } else {
                    jobs_.push_back(std::move(moved));
                }
                posted_.notify_one();
            }
            Backlog Counts() {
                std::scoped_lock lock(mutex_);
                return {postedCount_, finishedCount_, reading_.empty() ? nullptr : reading_.back()};
            }

        private:
#ifdef _WIN32
            struct Started {
                Worker* worker;
                HMODULE module;
            };
#endif

            struct Keyed {
                std::string key;
                Job job;
                const char* reading = nullptr;
            };

            explicit Worker(std::chrono::seconds keepOpen) : keepOpen_(keepOpen) {}
            // Null after the wait with no job, which also gives up the thread, so the next job starts a new one.
            std::optional<Keyed> NextJob() {
                std::unique_lock lock(mutex_);
                ++waiting_;
                const bool posted = posted_.wait_for(lock, keepOpen_, [this] { return !jobs_.empty() || !idle_.empty(); });
                --waiting_;
                if (!posted) {
                    --running_;
                    return std::nullopt;
                }
                auto& from = jobs_.empty() ? idle_ : jobs_;
                Keyed next = std::move(from.front());
                from.pop_front();
                if (next.reading) reading_.push_back(next.reading);
                return next;
            }

            void Finished(const char* reading) {
                std::scoped_lock lock(mutex_);
                ++finishedCount_;
                if (const auto running = std::find(reading_.begin(), reading_.end(), reading); running != reading_.end()) reading_.erase(running);
            }

            void RunWaitingJobs() {
                const GameFiles::Call call = [this](const char* method, const Json& params) { return CallThrough(tool_, method, params); };
                while (auto next = NextJob()) {
                    tool_.ReplaceIfStopped();
                    try {
                        next->job(call);
                    } catch (const std::exception&) {
                    }
                    Finished(next->reading);
                }
            }

            // By the last thread to go.
            void CloseToolIfIdle() {
                std::shared_ptr<Tool> closing;
                std::scoped_lock lock(mutex_);
                if (!running_) closing = tool_.Take();
            }

#ifdef _WIN32
            static DWORD WINAPI Thread(void* context) {
                const Started started = *static_cast<Started*>(context);
                delete static_cast<Started*>(context);
                const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                started.worker->RunWaitingJobs();
                started.worker->CloseToolIfIdle();
                if (SUCCEEDED(com)) CoUninitialize();
                FreeLibraryAndExitThread(started.module, 0);
            }
#endif
            const std::chrono::seconds keepOpen_;
            SharedTool tool_;
            std::mutex mutex_;
            std::condition_variable posted_;
            std::deque<Keyed> jobs_, idle_;
            unsigned running_ = 0;
            std::size_t waiting_ = 0; // Threads waiting for a job.
            std::uint64_t postedCount_ = 0, finishedCount_ = 0;
            std::vector<const char*> reading_; // The running jobs' that named one, latest last.
        };
    } // namespace

    void Run(Job job, Priority priority, const char* reading, std::string key) {
        Worker::WithTool().Post(std::move(job), priority, reading, std::move(key));
    }

    void Promote(const std::string& key, Priority priority) {
        Worker::WithTool().Promote(key, priority);
    }

    Backlog ToolBacklog() {
        return Worker::WithTool().Counts();
    }

    void RunAside(std::function<void()> work) {
        Worker::Aside().Post([work = std::move(work)](const Call&) { work(); }, Priority::Normal, nullptr, {});
    }

    void RunAsideFirst(std::function<void()> work) {
        Worker::Aside().Post([work = std::move(work)](const Call&) { work(); }, Priority::Urgent, nullptr, {});
    }

    Call CallFromAside() {
        return [](const char* method, const nlohmann::json& params) {
            auto answer = std::make_shared<std::promise<Reply>>();
            auto reply = answer->get_future();
            Run([answer, method = std::string(method), params](const Call& call) { answer->set_value(call(method.c_str(), params)); }, Priority::Urgent);
            return reply.get();
        };
    }

    void ReportExportTo(LoadProgress* progress) {
        exportReportsTo = progress;
    }

    std::string Utf8(const std::filesystem::path& path) {
        return UpkTool::Utf8(path);
    }

    void FreeInBackground(std::shared_ptr<const void> held) {
        if (held) InBackground([held = std::move(held)] {});
    }
} // namespace MatchLedger::GameFiles
