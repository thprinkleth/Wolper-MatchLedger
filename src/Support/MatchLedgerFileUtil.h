#pragma once

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace MatchLedger::FileUtil {

#ifdef _WIN32
    using NativeFile = HANDLE;
    inline const NativeFile NoFile = INVALID_HANDLE_VALUE;
#else
    using NativeFile = int;
    inline constexpr NativeFile NoFile = -1;
#endif

    class FileHandle {
    public:
        FileHandle() = default;
        explicit FileHandle(NativeFile handle) : handle_(handle) {}

        ~FileHandle() {
            Close();
        }

        FileHandle(const FileHandle&) = delete;
        FileHandle& operator=(const FileHandle&) = delete;

        FileHandle(FileHandle&& other) noexcept : handle_(other.handle_) {
            other.handle_ = NoFile;
        }

        FileHandle& operator=(FileHandle&& other) noexcept {
            if (this != &other) {
                Close();
                handle_ = other.handle_;
                other.handle_ = NoFile;
            }
            return *this;
        }

        void Close() {
            if (handle_ != NoFile) {
#ifdef _WIN32
                CloseHandle(handle_);
#else
                close(handle_);
#endif
                handle_ = NoFile;
            }
        }

        NativeFile Get() const {
            return handle_;
        }
        explicit operator bool() const {
            return handle_ != NoFile;
        }

    private:
        NativeFile handle_ = NoFile;
    };

#ifdef _WIN32
    inline FileHandle OpenForReading(const std::filesystem::path& path) {
        return FileHandle(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    }

    // For ReadAt alone, whose reads of it on several threads don't queue behind each other on the handle.
    inline FileHandle OpenForReadingAt(const std::filesystem::path& path) {
        return FileHandle(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
    }

    // Starts a read or a write of an overlapped handle at `offset` and waits for it. False unless all of it was done.
    template<typename Start>
    bool AtOffset(NativeFile file, std::uint64_t offset, std::size_t size, const Start& start) {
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

    inline bool ReadAt(NativeFile file, std::uint64_t offset, std::span<std::uint8_t> into) {
        return AtOffset(file, offset, into.size(), [&](DWORD size, OVERLAPPED* at) { return ReadFile(file, into.data(), size, nullptr, at); });
    }

    inline bool WriteAt(NativeFile file, std::uint64_t offset, std::span<const std::uint8_t> bytes) {
        return AtOffset(file, offset, bytes.size(), [&](DWORD size, OVERLAPPED* at) { return WriteFile(file, bytes.data(), size, nullptr, at); });
    }

    // Kept from a file another handle is writing: busy is then true.
    inline FileHandle OpenUnlessWritten(const std::filesystem::path& path, bool& busy) {
        FileHandle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        busy = !file && GetLastError() == ERROR_SHARING_VIOLATION;
        return file;
    }

    // Readers are welcome; another writer is kept out until it is closed. newOnly fails on an existing file.
    inline FileHandle CreateForWriting(const std::filesystem::path& path, bool newOnly) {
        return FileHandle(CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, newOnly ? CREATE_NEW : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    }

    // An existing file to add to, under the same terms. busy as in OpenUnlessWritten.
    inline FileHandle OpenForChanging(const std::filesystem::path& path, bool& busy) {
        FileHandle file(CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        busy = !file && GetLastError() == ERROR_SHARING_VIOLATION;
        return file;
    }

    inline bool SeekTo(NativeFile file, std::uint64_t at) {
        LARGE_INTEGER to{};
        to.QuadPart = static_cast<LONGLONG>(at);
        return SetFilePointerEx(file, to, nullptr, FILE_BEGIN);
    }

    // Leaves the file ending, and the next write starting, at `size`.
    inline bool CutTo(NativeFile file, std::uint64_t size) {
        return SeekTo(file, size) && SetEndOfFile(file);
    }

    inline bool SizeOf(NativeFile file, std::uint64_t& size) {
        LARGE_INTEGER value{};
        if (!GetFileSizeEx(file, &value) || value.QuadPart < 0) return false;
        size = static_cast<std::uint64_t>(value.QuadPart);
        return true;
    }

    // At most `size` bytes; got is 0 at the end.
    inline bool ReadSome(NativeFile file, void* data, std::size_t size, std::size_t& got) {
        DWORD read = 0;
        const bool ok = ReadFile(file, data, static_cast<DWORD>((std::min<std::size_t>)(size, 1u << 24)), &read, nullptr);
        got = read;
        return ok;
    }

    // One write, so that it only tears where the disk tears it.
    inline bool WriteWhole(NativeFile file, std::span<const std::byte> bytes) {
        DWORD wrote = 0;
        return WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &wrote, nullptr) && wrote == bytes.size();
    }

    inline bool WriteAll(NativeFile file, const void* data, std::size_t size) {
        const auto* bytes = static_cast<const std::uint8_t*>(data);
        std::size_t written = 0;
        while (written < size) {
            const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(size - written, 1u << 24));
            DWORD got = 0;
            if (!WriteFile(file, bytes + written, chunk, &got, nullptr) || got == 0) return false;
            written += got;
        }
        return true;
    }

    inline bool Flush(NativeFile file) {
        return FlushFileBuffers(file);
    }

    inline bool ReplaceFile(const std::filesystem::path& from, const std::filesystem::path& to) {
        return MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    }

    inline FileHandle CreateTemporary(const std::filesystem::path& path) {
        return FileHandle(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    }

    inline std::filesystem::path TemporaryPath(const std::filesystem::path& target) {
        std::filesystem::path temp = target;
        temp += L".tmp." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetCurrentThreadId());
        return temp;
    }
#else
    inline FileHandle OpenForReading(const std::filesystem::path& path) {
        return FileHandle(open(path.c_str(), O_RDONLY));
    }

    inline FileHandle OpenForReadingAt(const std::filesystem::path& path) {
        return OpenForReading(path);
    }

    inline bool ReadAt(NativeFile file, std::uint64_t offset, std::span<std::uint8_t> into) {
        for (std::size_t done = 0; done < into.size();) {
            const auto got = pread(file, into.data() + done, into.size() - done, static_cast<off_t>(offset + done));
            if (got <= 0) return false;
            done += static_cast<std::size_t>(got);
        }
        return true;
    }

    // Nothing here writes a file another reader must wait for.
    inline FileHandle OpenUnlessWritten(const std::filesystem::path& path, bool& busy) {
        busy = false;
        return OpenForReading(path);
    }

    inline FileHandle CreateForWriting(const std::filesystem::path& path, bool newOnly) {
        return FileHandle(open(path.c_str(), O_WRONLY | O_CREAT | (newOnly ? O_EXCL : O_TRUNC), 0644));
    }

    inline FileHandle OpenForChanging(const std::filesystem::path& path, bool& busy) {
        busy = false;
        return FileHandle(open(path.c_str(), O_WRONLY));
    }

    inline bool SeekTo(NativeFile file, std::uint64_t at) {
        return lseek(file, static_cast<off_t>(at), SEEK_SET) >= 0;
    }

    inline bool CutTo(NativeFile file, std::uint64_t size) {
        return ftruncate(file, static_cast<off_t>(size)) == 0 && SeekTo(file, size);
    }

    inline bool SizeOf(NativeFile file, std::uint64_t& size) {
        struct stat info{};
        if (fstat(file, &info) != 0 || info.st_size < 0) return false;
        size = static_cast<std::uint64_t>(info.st_size);
        return true;
    }

    inline bool ReadSome(NativeFile file, void* data, std::size_t size, std::size_t& got) {
        const auto read = ::read(file, data, (std::min<std::size_t>)(size, 1u << 24));
        got = read < 0 ? 0 : static_cast<std::size_t>(read);
        return read >= 0;
    }

    inline bool WriteAll(NativeFile file, const void* data, std::size_t size) {
        const auto* bytes = static_cast<const std::uint8_t*>(data);
        std::size_t written = 0;
        while (written < size) {
            const auto got = write(file, bytes + written, size - written);
            if (got <= 0) return false;
            written += static_cast<std::size_t>(got);
        }
        return true;
    }

    inline bool WriteWhole(NativeFile file, std::span<const std::byte> bytes) {
        return WriteAll(file, bytes.data(), bytes.size());
    }

    inline bool Flush(NativeFile file) {
        return fsync(file) == 0;
    }

    inline bool ReplaceFile(const std::filesystem::path& from, const std::filesystem::path& to) {
        return std::rename(from.c_str(), to.c_str()) == 0;
    }

    inline FileHandle CreateTemporary(const std::filesystem::path& path) {
        return CreateForWriting(path, false);
    }

    inline std::filesystem::path TemporaryPath(const std::filesystem::path& target) {
        std::filesystem::path temp = target;
        temp += ".tmp." + std::to_string(getpid()) + "." + std::to_string(std::hash<pthread_t>{}(pthread_self()));
        return temp;
    }
#endif

    inline bool ReadWholeFile(const std::filesystem::path& path, std::vector<std::uint8_t>& out, std::uint64_t maxBytes = 0) {
        out.clear();
        FileHandle file = OpenForReading(path);
        std::uint64_t total = 0;
        if (!file || !SizeOf(file.Get(), total)) return false;
        if (maxBytes > 0 && total > maxBytes) return false;

        out.resize(static_cast<std::size_t>(total));
        std::size_t offset = 0;
        while (offset < out.size()) {
            std::size_t got = 0;
            if (!ReadSome(file.Get(), out.data() + offset, out.size() - offset, got) || got == 0) {
                out.clear();
                return false;
            }
            offset += got;
        }
        return true;
    }

    inline bool ReadWholeText(const std::filesystem::path& path, std::string& out, std::uint64_t maxBytes = 0) {
        out.clear();
        FileHandle file = OpenForReading(path);
        std::uint64_t total = 0;
        if (!file || !SizeOf(file.Get(), total)) return false;
        if (maxBytes > 0 && total > maxBytes) return false;

        out.resize(static_cast<std::size_t>(total));
        std::size_t offset = 0;
        while (offset < out.size()) {
            std::size_t got = 0;
            if (!ReadSome(file.Get(), out.data() + offset, out.size() - offset, got) || got == 0) {
                out.clear();
                return false;
            }
            offset += got;
        }
        return true;
    }

    inline bool WriteAtomically(const std::filesystem::path& target, std::string_view content) {
        std::error_code ec;
        if (target.has_parent_path()) std::filesystem::create_directories(target.parent_path(), ec);

        const std::filesystem::path temp = TemporaryPath(target);
        {
            FileHandle file = CreateTemporary(temp);
            if (!file) {
                // The browser's storage can create the file and then refuse to open it when it is full.
                std::filesystem::remove(temp, ec);
                return false;
            }
            if (!WriteAll(file.Get(), content.data(), content.size())) {
                file.Close();
                std::filesystem::remove(temp, ec);
                return false;
            }
        }

        if (!ReplaceFile(temp, target)) {
            std::filesystem::remove(temp, ec);
            return false;
        }
        return true;
    }

} // namespace MatchLedger::FileUtil
