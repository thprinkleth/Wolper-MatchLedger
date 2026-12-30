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
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <deque>
#include <exception>
#include <future>
#include <latch>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include "Product/MatchLedgerRuntime.h"
#include "Support/MatchLedgerFileUtil.h"
#include "Support/MatchLedgerText.h"
#ifdef _WIN32
#include "src/Runtime/ModuleState.h"
#endif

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
                // The pool's threads work for the game too, so each gets its priority back.
                const int priority = GetThreadPriority(GetCurrentThread());
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                (*owned)();
                SetThreadPriority(GetCurrentThread(), priority);
            };
            if (TrySubmitThreadpoolCallback(run, moved, nullptr)) return;
            (*moved)();
            delete moved;
#else
            std::thread(std::move(work)).detach();
#endif
        }

        // How many pieces hundreds of megabytes, as a map's record, are taken in side by side: going through that
        // much memory is what takes the time, and one thread alone is slower at it than a few.
        constexpr std::size_t MostPieces = 4;

        std::size_t PiecesOf(std::size_t bytes) {
            constexpr std::size_t LeastPiece = 16u << 20;
            return std::clamp<std::size_t>(bytes / LeastPiece, 1, MostPieces);
        }

        // work(piece, from, size) for each piece of that many bytes, all but the first in the background, until all are
        // done. While background work gives way, one after another here.
        template<typename Work>
        void InPieces(std::size_t bytes, const Work& work) {
            const std::size_t pieces = PiecesOf(bytes), pieceBytes = bytes / pieces;
            const auto workOn = [&](std::size_t piece) { work(piece, piece * pieceBytes, piece + 1 == pieces ? bytes - piece * pieceBytes : pieceBytes); };
            if (GivesWay()) {
                for (std::size_t piece = 0; piece < pieces; ++piece)
                    workOn(piece);
                return;
            }
            std::latch others(static_cast<std::ptrdiff_t>(pieces - 1));
            for (std::size_t piece = 1; piece < pieces; ++piece) {
                InBackground([&workOn, &others, piece] {
                    workOn(piece);
                    others.count_down();
                });
            }
            workOn(0);
            others.wait();
        }

        std::uint64_t Hash(std::uint64_t hash, const void* data, std::size_t size) {
            for (const auto byte : std::span(static_cast<const std::uint8_t*>(data), size))
                hash = (hash ^ byte) * 0x100000001B3ull;
            return hash;
        }

        // On one of the threads for work aside, once nothing else waits there.
        void RunAsideLast(std::function<void()> work);

        constexpr std::uint64_t HashStart = 0xCBF29CE484222325ull;

        std::uint64_t HashOf(std::string_view text) {
            return Hash(HashStart, text.data(), text.size());
        }

        // Records kept on disk across sessions, each under a number, in two pack files with an index each, not a file per
        // record: a replay reads some fifteen thousand of the tool's answers, and opening that many files took up to a
        // millisecond each once the game had run a while.
        // New records go into the newer pack. Once it is past half the space a new one starts and the older pack goes,
        // a little later (StartNewPack); a record read from an older pack is copied into the newest, so the records in
        // use stay.
        // Never destroyed, as the job threads can outlast every destructor.
        class PackStore {
        public:
            // With no folder it keeps nothing.
            PackStore(fs::path folder, std::uint64_t generationBytes) : folder_(std::move(folder)), generationBytes_(generationBytes) {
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

            // Hands the record under this number to `read`, false when there is none. One `read` refuses, as one cut short
            // when the game closed, is forgotten.
            template<typename Read>
            bool Find(std::uint64_t hash, const Read& read) {
                const auto place = PlaceOf(hash);
                if (!place) return false;
                std::shared_ptr<std::uint8_t[]> record = std::make_shared_for_overwrite<std::uint8_t[]>(static_cast<std::size_t>(place->size));
                const std::span<std::uint8_t> bytes(record.get(), static_cast<std::size_t>(place->size));
                const bool taken = ReadWide(place->pack->data.Get(), place->offset, bytes) && read(std::span<const std::uint8_t>(bytes));
                // Letting go of hundreds of megabytes takes milliseconds the caller needn't wait for.
                if (PiecesOf(bytes.size()) > 1) InBackground([record = std::move(record)] {});
                if (!taken) {
                    Forget(hash, *place);
                    return false;
                }
                if (place->pack->generation != newestGeneration_.load(std::memory_order_relaxed)) Later([this, hash, from = *place] { CopyForward(hash, from); });
                return true;
            }

            // The record is made and written in the background. Until then a read of it finds none.
            void Store(std::uint64_t hash, std::function<std::vector<std::uint8_t>()> record) {
                Later([this, hash, record = std::move(record)] {
                    if (Adds(hash)) Append(hash, record());
                });
            }

            // Lets go of every record. Blocks until the packs are gone; false when another game process adds to them.
            bool Clear() {
                std::promise<bool> cleared;
                Later([this, &cleared] { cleared.set_value(StartOver()); });
                return cleared.get_future().get();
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

            void Forget(std::uint64_t hash, const Place& place) {
                std::unique_lock lock(placesMutex_);
                const auto found = places_.find(hash);
                if (found != places_.end() && found->second.pack == place.pack && found->second.offset == place.offset) places_.erase(found);
            }

            // Adding runs on one pool thread at a time, in turn, so that a burst of records neither holds the pool's
            // threads waiting on each other nor every copied record in memory at once.
            void Later(std::function<void()> work) {
                {
                    std::scoped_lock lock(laterMutex_);
                    later_.push_back(std::move(work));
                    if (std::exchange(adding_, true)) return;
                }
                StartAdding();
            }

            // While background work gives way, a record at a time between the loads' own work, with no thread more.
            void StartAdding() {
                if (GivesWay())
                    return RunAsideLast([this] {
                        if (AddNext()) StartAdding();
                    });
                InBackground([this] {
                    while (AddNext()) {
                    }
                });
            }

            bool AddNext() {
                std::function<void()> next;
                {
                    std::scoped_lock lock(laterMutex_);
                    if (later_.empty()) {
                        adding_ = false;
                        return false;
                    }
                    next = std::move(later_.front());
                    later_.pop_front();
                }
                next();
                return true;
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

            static bool ReadWide(HANDLE file, std::uint64_t offset, std::span<std::uint8_t> into) {
                std::atomic<bool> whole{true};
                InPieces(into.size(), [&](std::size_t, std::size_t from, std::size_t size) {
                    if (!ReadAt(file, offset + from, into.subspan(from, size))) whole.store(false, std::memory_order_relaxed);
                });
                return whole.load(std::memory_order_relaxed);
            }
#else
            static bool ReadWide(int file, std::uint64_t offset, std::span<std::uint8_t> into) {
                return ReadAt(file, offset, into);
            }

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

            bool Adds(std::uint64_t hash) {
                return newest_ && newest_->index && !InNewest(hash);
            }

            void CopyForward(std::uint64_t hash, const Place& from) {
                if (!Adds(hash)) return;
                std::vector<std::uint8_t> record(static_cast<std::size_t>(from.size));
                if (ReadAt(from.pack->data.Get(), from.offset, record)) Append(hash, record);
            }

            // In the browser another page of the site may add to the same pack, as two replays open at once or one
            // loaded ahead beside the one watched, so each adds at the file's own end. Two adds at once can still land
            // on the same bytes: the one overwritten reads as not kept and is made again.
            void FindNewestEnd() {
#ifndef _WIN32
                if (std::uint64_t size = 0; FileUtil::SizeOf(newest_->data.Get(), size)) newestEnd_ = size;
#endif
            }

            void Append(std::uint64_t hash, const std::vector<std::uint8_t>& record) {
                LetGoOfLeavingWhenDue();
                if (!Adds(hash)) return;
                FindNewestEnd();
                if (newestEnd_ && newestEnd_ + record.size() > generationBytes_) {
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

            // The older pack isn't let go at once: the load that filled the newer one may have been copying its records
            // forward out of that pack, and without the rest of them it would ask the tool for all they were made of.
            // Until it goes, the store is over its space by up to half.
            bool StartNewPack() {
                auto next = OpenPack(newest_->generation + 1, true);
                if (!next) return false;
                LetGo(std::move(leaving_));
                leaving_ = std::move(older_);
                leavingSince_ = std::chrono::steady_clock::now();
                older_ = std::move(newest_);
                older_->index.Close();
                newest_ = std::move(next);
                newestEnd_ = 0;
                newestGeneration_ = newest_->generation;
                return true;
            }

            bool StartOver() {
                if (!newest_ || (!newestEnd_ && !older_ && !leaving_)) return true;
                if (!newest_->index || !StartNewPack()) return false;
                LetGo(std::move(leaving_));
                LetGo(std::move(older_));
                return true;
            }

            void LetGoOfLeavingWhenDue() {
                constexpr auto LongerThanALoad = std::chrono::minutes(2);
                if (leaving_ && std::chrono::steady_clock::now() - leavingSince_ > LongerThanALoad) LetGo(std::move(leaving_));
            }

            // The pack goes after any read of it in progress, as its files were opened to allow that.
            void LetGo(const std::shared_ptr<Pack> gone) {
                if (!gone) return;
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
            }

            const fs::path folder_;
            const std::uint64_t generationBytes_;
            // Past the constructor, only while adding.
            std::shared_ptr<Pack> newest_;
            std::shared_ptr<Pack> older_;
            std::shared_ptr<Pack> leaving_;
            std::chrono::steady_clock::time_point leavingSince_;
            std::uint64_t newestEnd_ = 0;
            std::atomic<std::uint32_t> newestGeneration_{0};
            std::shared_mutex placesMutex_;
            std::unordered_map<std::uint64_t, Place> places_;
            std::mutex laterMutex_;
            std::deque<std::function<void()>> later_;
            bool adding_ = false;
        };

#ifdef _WIN32
        std::uint64_t HashStamp(std::uint64_t hash, const WIN32_FIND_DATAW& found) {
            hash = Hash(hash, found.cFileName, std::wcslen(found.cFileName) * sizeof(wchar_t));
            hash = Hash(hash, &found.nFileSizeLow, sizeof(found.nFileSizeLow));
            hash = Hash(hash, &found.nFileSizeHigh, sizeof(found.nFileSizeHigh));
            return Hash(hash, &found.ftLastWriteTime, sizeof(found.ftLastWriteTime));
        }

        // Of every file in the game's folder, of the tool's code, and of how what it is for is kept.
        std::optional<std::uint64_t> GameStamp(std::string_view layout) {
            const auto folder = Runtime::CookedFolder();
            if (folder.empty()) return std::nullopt;
            const std::uint64_t reader = UpkTool::ReaderStamp();
            std::uint64_t hash = Hash(HashStart, &reader, sizeof(reader));
            hash = Hash(hash, layout.data(), layout.size());
            WIN32_FIND_DATAW found{};
            const HANDLE search = FindFirstFileExW((folder / L"*").c_str(), FindExInfoBasic, &found, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
            if (search == INVALID_HANDLE_VALUE) return std::nullopt;
            do {
                if (!(found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) hash = HashStamp(hash, found);
            } while (FindNextFileW(search, &found));
            FindClose(search);
            return hash;
        }

        fs::path CacheRoot(const char* name) {
            wchar_t local[MAX_PATH];
            const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
            if (!length || length >= MAX_PATH) return {};
            return fs::path(local) / L"Wolper" / L"match-ledger" / name;
        }

        // The lowercase names of the game files the launcher keeps an original of, as it does of each one a mod changes:
        // <game>\.tempest\v2\backup holds them under the game's own folders, v1\backup by name alone.
        std::unordered_set<std::string> ReadChangedByMods() {
            std::unordered_set<std::string> names;
            const fs::path cooked = Runtime::CookedFolder();
            if (cooked.empty()) return names;
            const fs::path launcher = cooked.parent_path().parent_path() / L".tempest";
            for (const fs::path& originals : {launcher / L"v2" / L"backup" / L"ChaosGame" / L"CookedPCConsole", launcher / L"v1" / L"backup"}) {
                std::error_code error;
                for (fs::directory_iterator at(originals, error), end; !error && at != end; at.increment(error))
                    names.insert(Text::Lower(UpkTool::Utf8(at->path().filename())));
            }
            return names;
        }
#else
        std::unordered_set<std::string> ReadChangedByMods() {
            return {};
        }

        // The browser's reader stamps its code with the game folder's listing, which only it can see.
        std::optional<std::uint64_t> GameStamp(std::string_view layout) {
            const std::uint64_t reader = UpkTool::ReaderStamp();
            return Hash(Hash(HashStart, &reader, sizeof(reader)), layout.data(), layout.size());
        }

        // The page's own storage (the origin private file system), mounted at /cache.
        fs::path CacheRoot(const char* name) {
            return fs::path("/cache/match-ledger") / name;
        }
#endif

        // Read once: the launcher changes the game's files only before it starts the game.
        const std::unordered_set<std::string>& ChangedByMods() {
            static const std::unordered_set<std::string> names = ReadChangedByMods();
            return names;
        }

        // The folder under root for what is kept under this stamp, made if need be. Every other folder there goes, in the
        // background: one of an older layout holds thousands of files.
        fs::path FolderOfStamp(const fs::path& root, std::optional<std::uint64_t> stamp) {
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

        // The tool's answers to reads that depend only on the game's files, kept on disk across sessions. A folder holds
        // the answers for one set of game files and one reader build, so an update or a different mod set starts a new one.
        class ReplyCache {
        public:
            static bool Keeps(std::string_view method) {
                static constexpr std::string_view Reads[] = {"object.get", "texture.preview", "material.preview", "workspace.search", "map.scene", "mcts.find", "mcts.rowFull", "mcts.rows", "mcts.usages", "swf.bytes", "swf.tree", "swf.info", "swf.timeline", "package.open", "package.names", "wolper.wem"};
                if (std::find(std::begin(Reads), std::end(Reads), method) != std::end(Reads)) return true;
#ifdef _WIN32
                return false;
#else
                // Nearly all the bytes of a load's answers. In game what loads make of them is kept instead (BakedStore).
                static constexpr std::string_view Large[] = {"object.extract", "mesh.preview", "anim.preview", "particle.system"};
                return std::find(std::begin(Large), std::end(Large), method) != std::end(Large);
#endif
            }

            static ReplyCache& Shared() {
                static ReplyCache& cache = *new ReplyCache();
                return cache;
            }

            // One that can't be read back is asked for again and kept anew.
            std::optional<Reply> Find(const std::string& key) {
                std::optional<Reply> reply;
                store_.Find(HashOf(key), [&reply, &key](std::span<const std::uint8_t> record) { return (reply = Decode(record, key)).has_value(); });
                return reply;
            }

            // Until it is written, a read of the same answer asks the tool again.
            void Store(std::string key, Reply reply) {
                const std::uint64_t hash = HashOf(key);
                store_.Store(hash, [key = std::move(key), reply = std::move(reply)] { return Encode(key, reply); });
            }

            bool Clear() {
                return store_.Clear();
            }

        private:
            static constexpr std::uint32_t Magic = 0x32434C57; // "WLC2"
#ifdef _WIN32
            // A champion's clips are the largest answers, about 17 MB: this holds every champion and then some.
            static constexpr std::uint64_t LargestTotal = 3ull << 30;
#else
            // In the browser a later visit is quick only for what is kept, and a match's answers come to about
            // 0.6 GB: room for about eleven matches with nothing in common, each pack still under 4 GB.
            static constexpr std::uint64_t LargestTotal = 7ull << 30;
#endif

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

            PackStore store_{FolderOfStamp(CacheRoot("tool-cache"), GameStamp("packs")), LargestTotal / 2};
        };

        // What loads made of the tool's answers (FindBaked), kept beside them. A folder holds it for one set of game files
        // and one reader, like the answers; the keys tell apart what builds keep differently.
        class BakedStore {
        public:
            static BakedStore& Shared() {
                static BakedStore& store = *new BakedStore();
                return store;
            }

            bool Find(const std::string& key, const std::function<bool(std::span<const std::uint8_t>)>& read) {
                return store_.Find(HashOf(key), [&key, &read](std::span<const std::uint8_t> record) {
                    Header header{};
                    if (record.size() < sizeof(header)) return false;
                    std::memcpy(&header, record.data(), sizeof(header));
                    const std::size_t start = StartOf(key);
                    if (header.magic != Magic || header.keySize != key.size() || record.size() < start || std::memcmp(record.data() + sizeof(header), key.data(), key.size()) != 0) return false;
                    const auto bytes = record.subspan(start);
                    return header.sum == Sum(bytes) && read(bytes);
                });
            }

            void Keep(std::string key, std::function<std::vector<std::uint8_t>(std::size_t ahead)> bytes) {
                const std::uint64_t hash = HashOf(key);
                store_.Store(hash, [key = std::move(key), bytes = std::move(bytes)] {
                    const std::size_t start = StartOf(key);
                    std::vector<std::uint8_t> record = bytes(start);
                    if (record.size() < start) return std::vector<std::uint8_t>();
                    const Header header{Magic, static_cast<std::uint32_t>(key.size()), Sum(std::span(record).subspan(start))};
                    std::memcpy(record.data(), &header, sizeof(header));
                    std::memcpy(record.data() + sizeof(header), key.data(), key.size());
                    return record;
                });
            }

            bool Clear() {
                return store_.Clear();
            }

        private:
            struct Header {
                std::uint32_t magic;
                std::uint32_t keySize;
                std::uint64_t sum;
            };

            static constexpr std::uint32_t Magic = 0x31424C57; // "WLB1"
            // A first match comes to about 0.65 GB, 0.25 of it its map; one after it adds what it has that is new.
            static constexpr std::uint64_t LargestTotal = 4ull << 30;

            // Where the bytes start in a record: on a boundary any of their values can be read at.
            static std::size_t StartOf(const std::string& key) {
                constexpr std::size_t Boundary = 16;
                return (sizeof(Header) + key.size() + Boundary - 1) / Boundary * Boundary;
            }

            // Tells whole bytes from ones that never reached the disk: the sums of their pieces, in order.
            static std::uint64_t Sum(std::span<const std::uint8_t> bytes) {
                std::array<std::uint64_t, MostPieces> sums{};
                InPieces(bytes.size(), [&](std::size_t piece, std::size_t from, std::size_t size) { sums[piece] = SumOfPiece(bytes.subspan(from, size)); });
                return Hash(HashStart, sums.data(), PiecesOf(bytes.size()) * sizeof(sums[0]));
            }

            // Eight bytes at a time in four sums side by side, as one sum alone waits on its own last step.
            static std::uint64_t SumOfPiece(std::span<const std::uint8_t> bytes) {
                constexpr std::size_t Lanes = 4;
                constexpr std::uint64_t Multiplier = 0x9FB21C651E98DF25ull;
                std::array<std::uint64_t, Lanes> sums{1, 2, 3, 4};
                std::size_t at = 0;
                for (; at + sizeof(sums) <= bytes.size(); at += sizeof(sums)) {
                    std::array<std::uint64_t, Lanes> words{};
                    std::memcpy(words.data(), bytes.data() + at, sizeof(words));
                    for (std::size_t lane = 0; lane < Lanes; ++lane) {
                        sums[lane] = (sums[lane] ^ words[lane]) * Multiplier;
                        sums[lane] ^= sums[lane] >> 29;
                    }
                }
                std::uint64_t sum = 0x9E3779B97F4A7C15ull ^ bytes.size();
                for (const std::uint64_t lane : sums)
                    sum = (sum ^ lane) * Multiplier;
                return Hash(sum, bytes.data() + at, bytes.size() - at);
            }

#ifdef _WIN32
            static fs::path Folder() {
                return FolderOfStamp(CacheRoot("baked"), GameStamp("baked"));
            }
#else
            // Not kept in the browser, whose storage holds the tool's answers alone.
            static fs::path Folder() {
                return {};
            }
#endif

            PackStore store_{Folder(), LargestTotal / 2};
        };

#ifdef _WIN32
        std::uint64_t Ticks(const FILETIME& time) {
            return static_cast<std::uint64_t>(time.dwHighDateTime) << 32 | time.dwLowDateTime;
        }

        // How long this thread has run, waits left out.
        std::chrono::nanoseconds ThreadTime() {
            FILETIME made{};
            FILETIME gone{};
            FILETIME kernel{};
            FILETIME user{};
            GetThreadTimes(GetCurrentThread(), &made, &gone, &kernel, &user);
            constexpr std::uint64_t NanosecondsInTick = 100;
            return std::chrono::nanoseconds((Ticks(kernel) + Ticks(user)) * NanosecondsInTick);
        }

        // What a load leaves free of the PC's memory: with less, it takes no more than it must.
        constexpr double MemoryLeftFreeGb = 2.0;

        double FreeMemoryGb() {
            MEMORYSTATUSEX memory{};
            memory.dwLength = sizeof(memory);
            return GlobalMemoryStatusEx(&memory) ? static_cast<double>(memory.ullAvailPhys) / (1024.0 * 1024.0 * 1024.0) : 0.0;
        }

        // How many threads a worker may run now: from the fewest, as many more as logical processors
        // sat idle since the last look, less a few left to the game, and fewer again once those fill up.
        class SpareThreads {
        public:
            unsigned Now(unsigned fewest, unsigned most) {
                constexpr auto BetweenLooks = std::chrono::milliseconds(100);
                std::scoped_lock lock(mutex_);
                const auto now = std::chrono::steady_clock::now();
                if (now - lookedAt_ >= BetweenLooks) {
                    lookedAt_ = now;
                    threads_ += static_cast<int>(IdleProcessors() - LeftToTheGame());
                    if (FreeMemoryGb() < MemoryLeftFreeGb) threads_ = 0;
                }
                threads_ = std::clamp(threads_, static_cast<int>(fewest), static_cast<int>(most));
                return static_cast<unsigned>(threads_);
            }

        private:
            static double LeftToTheGame() {
                return (std::max)(2.0, std::thread::hardware_concurrency() / 8.0);
            }

            // Since the last look. As many as are left to the game, which changes nothing, at the first look and where
            // the system doesn't say.
            double IdleProcessors() {
                FILETIME idle{};
                FILETIME kernel{};
                FILETIME user{};
                if (!GetSystemTimes(&idle, &kernel, &user)) return LeftToTheGame();
                // The kernel's time has the idle time in it.
                const std::uint64_t all = Ticks(kernel) + Ticks(user);
                const std::uint64_t idleBefore = std::exchange(idle_, Ticks(idle));
                const std::uint64_t allBefore = std::exchange(all_, all);
                if (!allBefore || all <= allBefore) return LeftToTheGame();
                return static_cast<double>(idle_ - idleBefore) / static_cast<double>(all - allBefore) * std::thread::hardware_concurrency();
            }

            std::mutex mutex_;
            std::chrono::steady_clock::time_point lookedAt_;
            std::uint64_t idle_ = 0;
            std::uint64_t all_ = 0;
            int threads_ = 0;
        };
#endif

        // Before each call, as a match may have come or gone since the last: a reader's call spreads over every processor
        // on its own, at the game's priority, and its caches of packages hold up to half a gigabyte each.
        void LimitReaders() {
#ifdef _WIN32
            constexpr std::size_t KeptInMatch = 64u << 20;
            GivesWay() ? UpkTool::LimitReaders(1, KeptInMatch) : UpkTool::LimitReaders(UpkTool::NoLimit, UpkTool::NoLimit);
#endif
        }

        // Readers for a tool that opens now: one, and outside a match one more for each four logical processors while
        // the PC has the memory free. A first load of a match takes about 6 GB with one reader and its threads, and
        // about 2 GB more with each further one.
        std::size_t ReadersForNow() {
#ifdef _WIN32
            if (GivesWay()) return 1;
            constexpr double FirstLoadGb = 6.0;
            constexpr double EachMoreGb = 2.0;
            const double spareGb = FreeMemoryGb() - FirstLoadGb - MemoryLeftFreeGb;
            const std::size_t byMemory = spareGb > 0 ? 1 + static_cast<std::size_t>(spareGb / EachMoreGb) : 1;
            const std::size_t byProcessors = std::thread::hardware_concurrency() / 4;
            return (std::max<std::size_t>)(1, (std::min)(byMemory, byProcessors));
#else
            // The browser's readers are the page's.
            return 1;
#endif
        }

        // The one open tool, which the job threads take turns on a call at a time, or where it has several readers call
        // side by side once its first call has opened it (CallsSideBySide). It opens at its first call. One that
        // stopped stays stopped until the next job starts, so a tool that can't open isn't tried at every call.
        class SharedTool {
        public:
            // The answer is parsed after the tool is let go, so the other job threads can use it meanwhile.
            Reply Call(const char* method, const Json& params, bool& stopped) {
                if (std::string_view(method) == "package.close") {
                    Close(params);
                    return {};
                }
                UpkTool::UnparsedReply reply;
                LimitReaders();
                {
                    std::unique_lock lock(mutex_);
                    const bool opens = !tool_;
                    if (opens) tool_ = std::make_shared<Tool>(NoteExportReport, ReadersForNow());
                    // A call under way keeps the tool it was made on, whoever takes this one meanwhile.
                    const std::shared_ptr<Tool> tool = tool_;
                    if (tool->CallsSideBySide() && !opens) lock.unlock();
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

        std::atomic<unsigned> passingRefusals{0};

        // What the jobs call: kept answers first, then the tool. A load that finds its tables' first answers kept
        // starts the tool without them, so a read that needs them opens them and asks again. The tool's own refusals,
        // as a mesh with no such level of detail, are kept too, but not a tool that stopped or wasn't ready.
        Reply CallThrough(SharedTool& tool, const char* method, const Json& params) {
            const bool kept = ReplyCache::Keeps(method);
            std::string key;
            if (kept) {
                key = std::string(method) + "\n" + params.dump();
                if (auto found = ReplyCache::Shared().Find(key)) return std::move(*found);
            }

            RestIfBusy();
            bool stopped = false;
            Reply reply = tool.Call(method, params, stopped);
            const bool passing = stopped || reply.error.find("workspace") != std::string::npos || reply.error.find("mcts.open") != std::string::npos || reply.error.find("no document") != std::string::npos;
            if (passing) ++passingRefusals;
            if (kept && !passing) ReplyCache::Shared().Store(std::move(key), reply);
            return reply;
        }

        // Threads side by side in each worker. The game shares its cores and cache with every one, and four side by side
        // slowed its frames while a killcam loaded, so one while they give way to it; else, as when a saved match loads
        // from the lobby, up to six where the processor has the cores for them, and up to twenty while that many sit
        // idle: on 32 logical processors a load with every answer kept took 3.0 s with six and 1.9 s with twenty.
        unsigned SideBySide() {
            if (GivesWay()) return 1;
            static const unsigned processors = std::thread::hardware_concurrency();
            static const unsigned outside = std::clamp(processors / 4, 2u, 6u);
#ifdef _WIN32
            static const unsigned withSpare = std::clamp(processors * 5 / 8, outside, 20u);
            // Never destroyed, as the job threads ask it past every destructor.
            static SpareThreads& spare = *new SpareThreads;
            return spare.Now(outside, withSpare);
#else
            return outside;
#endif
        }

        class SharedPackages {
        public:
            std::shared_ptr<const GamePackage::Package> Open(const fs::path& path) {
                {
                    std::scoped_lock lock(mutex_);
                    if (const auto known = std::ranges::find(packages_, path, &Shared::first); known != packages_.end()) {
                        std::rotate(known, known + 1, packages_.end());
                        return packages_.back().second;
                    }
                }
                auto package = std::make_shared<GamePackage::Package>();
                if (!package->Open(path)) return nullptr;
                constexpr std::size_t Most = 4;
                std::shared_ptr<const GamePackage::Package> oldest; // Freed past the lock.
                std::scoped_lock lock(mutex_);
                if (packages_.size() == Most) {
                    oldest = std::move(packages_.front().second);
                    packages_.erase(packages_.begin());
                }
                packages_.emplace_back(path, package);
                return package;
            }

            void LetGo() {
                std::vector<Shared> gone;
                std::scoped_lock lock(mutex_);
                gone.swap(packages_);
            }

        private:
            using Shared = std::pair<fs::path, std::shared_ptr<const GamePackage::Package>>;
            std::mutex mutex_;
            std::vector<Shared> packages_; // The last asked for last.
        };

        // Never destroyed, as the job threads can outlast every destructor.
        SharedPackages& Packages() {
            static SharedPackages& packages = *new SharedPackages;
            return packages;
        }

        // What a job of the tool's threads calls, on the thread that runs it.
        thread_local const Call* toolCall = nullptr;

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

            // Baking a champion or reading a map takes a few hundred milliseconds of one core each.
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
            // Null after the wait with no job, and where more threads run than may now: either gives up the thread, so
            // the next job starts a new one.
            std::optional<Keyed> NextJob() {
                RestIfBusy();
                const unsigned width = SideBySide();
                std::unique_lock lock(mutex_);
                if (running_ > width) {
                    --running_;
                    return std::nullopt;
                }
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
                if (this == &WithTool()) toolCall = &call;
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
                {
                    std::scoped_lock lock(mutex_);
                    if (running_) return;
                    closing = tool_.Take();
                }
                Packages().LetGo();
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

        void RunAsideLast(std::function<void()> work) {
            Worker::Aside().Post([work = std::move(work)](const Call&) { work(); }, Priority::Idle, nullptr, {});
        }

        std::atomic<bool> matchExpected{false};
    } // namespace

    bool MatchIsPlayed() {
        const auto live = Runtime::Read();
        return live && live->active;
    }

    void ExpectMatch(bool expected) {
        matchExpected.store(expected, std::memory_order_relaxed);
    }

    bool GivesWay() {
        return matchExpected.load(std::memory_order_relaxed) || MatchIsPlayed();
    }

    void RestIfBusy() {
#ifdef _WIN32
        if (!GivesWay()) return;
        constexpr auto Stretch = std::chrono::milliseconds(30);
        constexpr auto LongestRest = std::chrono::milliseconds(1000);
        thread_local std::chrono::nanoseconds restedAt{0};
        const auto worked = ThreadTime() - restedAt;
        if (worked < Stretch) return;
        // Never destroyed, as the job threads ask it past every destructor.
        static SpareThreads& spare = *new SpareThreads;
        if (!spare.Now(0, 1)) std::this_thread::sleep_for((std::min<std::chrono::nanoseconds>)(worked, LongestRest));
        restedAt = ThreadTime();
#endif
    }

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
        // What a job of the tool's threads read is worked out there while background work gives way: on no thread more, and
        // before the next is read, so that few answers are in memory at once.
        if (toolCall && GivesWay()) {
            try {
                return work();
            } catch (const std::exception&) {
                return;
            }
        }
        Worker::Aside().Post([work = std::move(work)](const Call&) { work(); }, Priority::Normal, nullptr, {});
    }

    void RunAsideFirst(std::function<void()> work) {
        Worker::Aside().Post([work = std::move(work)](const Call&) { work(); }, Priority::Urgent, nullptr, {});
    }

    Call CallFromAside() {
        return [](const char* method, const nlohmann::json& params) {
            // Work aside that RunAside does in the tool's job: its thread is the one that would answer.
            if (toolCall) return (*toolCall)(method, params);
            auto answer = std::make_shared<std::promise<Reply>>();
            auto reply = answer->get_future();
            Run([answer, method = std::string(method), params](const Call& call) { answer->set_value(call(method.c_str(), params)); }, Priority::Urgent);
            return reply.get();
        };
    }

    bool FindBaked(const std::string& key, const std::function<bool(std::span<const std::uint8_t>)>& read) {
        return BakedStore::Shared().Find(key, read);
    }

    void KeepBaked(std::string key, std::function<std::vector<std::uint8_t>(std::size_t ahead)> bytes) {
        BakedStore::Shared().Keep(std::move(key), std::move(bytes));
    }

    std::uint64_t KeptBytes() {
        std::uint64_t total = 0;
        for (const char* name : {"tool-cache", "baked"}) {
            std::error_code error;
            for (fs::recursive_directory_iterator at(CacheRoot(name), error), end; !error && at != end; at.increment(error)) {
                std::error_code gone;
                const std::uintmax_t size = at->file_size(gone);
                if (!gone) total += size;
            }
        }
        return total;
    }

    bool ForgetKept() {
        const bool answers = ReplyCache::Shared().Clear();
        const bool baked = BakedStore::Shared().Clear();
        return answers && baked;
    }

    unsigned PassingRefusals() {
        return passingRefusals.load(std::memory_order_relaxed);
    }

    void ReportExportTo(LoadProgress* progress) {
        exportReportsTo = progress;
    }

    std::string Utf8(const std::filesystem::path& path) {
        return UpkTool::Utf8(path);
    }

    std::shared_ptr<const GamePackage::Package> OpenPackage(const std::filesystem::path& path) {
        return Packages().Open(path);
    }

    std::unordered_map<std::string, GamePackage::Image> ReadTextures(const std::filesystem::path& path, std::span<const std::string> names) {
        const auto package = OpenPackage(path);
        return package ? GamePackage::ReadTextures(*package, names) : std::unordered_map<std::string, GamePackage::Image>{};
    }

    bool AnyChangedByMods() {
        return !ChangedByMods().empty();
    }

    bool ChangedByMod(std::string_view package) {
        return ChangedByMods().contains(Text::Lower(package.substr(package.find_last_of("\\/") + 1)));
    }

    void FreeInBackground(std::shared_ptr<const void> held) {
        if (!held) return;
#ifdef _WIN32
        // A static's destructor as the game exits: Windows takes no more background work and frees the memory by itself.
        if (ModuleState::processEnding.load(std::memory_order_relaxed)) {
            new std::shared_ptr(std::move(held));
            return;
        }
#endif
        InBackground([held = std::move(held)] {});
    }
} // namespace MatchLedger::GameFiles
