#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Model/MatchLedgerStreams.h"

namespace MatchLedger::FileUtil {
    class FileHandle;
}

// A match on disk: a header, then self-describing chunks, each checked on its own. The newest summary chunk
// holds its stats and the data chunks its recording, which a match played without one doesn't have. A match
// appends them as it goes, uncompressed, and they are also what a live viewer would be sent, so a file cut off
// anywhere reads up to its last whole chunk. Finished, the records are written once more, merged into
// one compressed data chunk, and the result replaces the file by rename. One reader takes both.
namespace MatchLedger::StreamFile {
    enum class Form : std::uint16_t {
        Live = 0,
        Compact = 1
    };

    enum class ChunkKind : std::uint16_t {
        // New records, each stream's in one run.
        Data = 1,
        // Every stream's newest record and the roster, where a viewer can join with no history.
        Key = 2,
        // The match's stats so far as JSON, with the wall clock. The newest one counts.
        Summary = 3,
        // The writer closed the file itself.
        End = 4
    };

    struct FileHeader {
        char magic[4];
        std::uint16_t version;
        Form form;
        std::uint64_t session;
        std::int64_t startedAt;     // UTC Unix seconds.
        std::uint32_t flashDecoder; // FlashEventLayout::kDecoderVersion that the flash stream's fields were read with, 0 in older files.
        std::uint32_t reservedWord;
        std::uint64_t reserved[2];
        std::uint64_t checksum;
    };

    struct ChunkHeader {
        std::uint32_t magic;
        ChunkKind kind;
        std::uint16_t flags;
        std::uint32_t storedBytes;
        std::uint32_t rawBytes;
        std::uint32_t sequence;
        float clock; // The newest record's time so far.
        std::uint64_t payloadChecksum;
        std::uint64_t headerChecksum;
    };

    // Data and Key payloads: a table of these, the records, then the roster's text.
    struct TableHeader {
        std::uint32_t entries;
        std::uint32_t rosterBytes;
    };

    struct TableEntry {
        std::uint8_t kind;
        std::uint8_t slot;
        std::uint16_t recordBytes;
        std::int32_t player;
        std::uint32_t first; // Which of the stream's records these are, counted from its start.
        std::uint32_t count;
        float firstAt;
        float lastAt;
        std::uint32_t offset; // Where they start in the payload.
    };

    static_assert(sizeof(FileHeader) == 56 && sizeof(ChunkHeader) == 40 && sizeof(TableHeader) == 8 && sizeof(TableEntry) == 28);

    struct Piece {
        TableEntry entry;
        const std::byte* records = nullptr;
    };

    // All of a file that could be read, and the memory it lies in.
    struct Contents {
        bool valid = false; // The header was whole.
        FileHeader header{};
        std::vector<Piece> pieces;
        std::string roster;  // The newest roster chunk.
        std::string summary; // The newest summary chunk.
        std::int64_t summaryWrittenAt = 0;
        bool ended = false;
        std::int64_t endedAt = 0;
        float clock = 0;
        std::size_t chunks = 0;
        std::size_t readableBytes = 0;
        std::vector<std::uint8_t> file;
        std::vector<std::vector<std::byte>> unpacked;
    };

    // What a file says about its match without its records being read.
    struct Outline {
        FileHeader header{};
        std::string summary; // The newest readable one.
        std::int64_t summaryWrittenAt = 0;
        float clock = 0;
        bool ended = false;
        std::uint64_t recordBytes = 0;   // What the data chunks take up, 0 without a recording.
        std::uint64_t readableBytes = 0; // Where the last whole chunk ends.
        std::uint32_t chunks = 0;
    };

    enum class FileState {
        Missing,
        // A writer has it open: its match is still going, or still being finished.
        Busy,
        // No whole header: nothing can ever be read from it.
        Unreadable,
        // Written by a later build, so left as it is.
        Newer,
        Live,
        Compact
    };

    // Append-only and not thread-safe. After a failed write it stops, since a torn chunk ends what can be read.
    class Writer {
    public:
        Writer();
        ~Writer();

        Writer(const Writer&) = delete;
        Writer& operator=(const Writer&) = delete;

        bool Create(const std::filesystem::path& path, std::uint64_t session, std::int64_t startedAt, std::uint32_t flashDecoder, Form form = Form::Live);

        // Goes on after the last whole chunk of a finished file, for another Summary.
        bool Reopen(const std::filesystem::path& path, const Outline& outline);

        // Set before Create, and kept until set again: hands over the file header and each chunk once written, exactly
        // as written. For the live stream, which sends the file's own bytes.
        using Tap = std::function<void(std::span<const std::byte>)>;
        void SetTap(Tap tap) {
            tap_ = std::move(tap);
        }

        // While open: hands the tap what the file holds so far, header and whole chunks, then keeps it as SetTap does.
        // False, and the tap not kept, when the file can't be read back.
        bool CatchUp(Tap tap);

        bool IsOpen() const {
            return file_ != nullptr;
        }

        // Whatever each stream has published since the last call. Nothing new writes nothing.
        bool Data(const Streams& streams);
        bool Key(const Streams& streams, std::string_view roster);
        bool Summary(std::string_view json, std::int64_t writtenAt);
        bool End(std::int64_t writtenAt);

        // Flushed chunks survive a crash of the PC. Written ones already survive a crash of the game.
        bool Flush();
        void Close();

    private:
        struct Part;

        friend bool WriteCompactFile(const std::filesystem::path& path, const Contents& contents, bool onlyIfThere);

        std::byte* PreparePayload(std::size_t rawBytes);
        bool CommitPayload(ChunkKind kind, std::size_t rawBytes);
        bool WriteChunk(ChunkKind kind, std::size_t storedBytes, std::size_t rawBytes, std::uint16_t flags);
        bool Write(ChunkKind kind, std::span<const std::byte> payload);
        bool Table(ChunkKind kind, const std::vector<Part>& parts, std::string_view roster);
        void WriteCompact(const Contents& contents);

        std::unique_ptr<FileUtil::FileHandle> file_;
        std::filesystem::path path_;
        Tap tap_;
        bool compress_ = false;
        std::vector<std::size_t> written_;
        std::vector<Part> partsScratch_;
        std::vector<std::byte> payload_;
        std::vector<std::byte> buffer_;
        std::vector<std::byte> packed_;
        std::uint32_t sequence_ = 0;
        float clock_ = 0;
    };

    // Any file, whichever form, while or after it is written. False only if the file can't be opened or is out of all proportion.
    bool Read(const std::filesystem::path& path, Contents& contents);

    // Passes over the data chunks without checking them. False for a file that is no recording this build reads.
    bool ReadOutline(const std::filesystem::path& path, Outline& outline);

    // The same as Read over bytes already in memory, which it takes over.
    void Parse(std::vector<std::uint8_t> bytes, Contents& contents);

    // The records that were readable, ready to search.
    std::unique_ptr<Streams> ToStreams(const Contents& contents);

    FileState Peek(const std::filesystem::path& path);

    // Builds a live recording as its bytes arrive, for a match followed from someone's stream. Its streams grow in
    // place, so whatever reads them keeps reading the same object while it is fed. Not thread-safe; its streams may be
    // read from any thread.
    class Follower {
    public:
        Follower();

        // The file's next bytes, cut anywhere. False once they stop reading as a recording, after which nothing more is taken.
        bool Add(std::span<const std::byte> bytes);

        bool Started() const {
            return started_;
        }

        const FileHeader& Header() const {
            return header_;
        }

        const std::shared_ptr<Streams>& Recording() const {
            return streams_;
        }

        // The newest summary, the save's JSON so far, and how many have come.
        const std::string& Summary() const {
            return summary_;
        }

        std::size_t Summaries() const {
            return summaries_;
        }

        float Clock() const {
            return clock_;
        }

        bool Ended() const {
            return ended_;
        }

        // Where one stream's records have got to: their newest time, and how many came for that second.
        struct Pace {
            float at = std::numeric_limits<float>::lowest();
            std::int32_t second = 0;
            std::uint32_t taken = 0;
        };

    private:
        struct StreamRun {
            std::uint32_t records = 0;
            std::uint16_t recordBytes = 0;
        };

        bool TakeChunk(const ChunkHeader& header, std::span<const std::byte> payload);
        bool TakeData(std::span<const std::byte> payload);

        std::vector<std::byte> pending_;
        std::vector<std::byte> unpacked_;
        std::vector<TableEntry> entries_;
        std::map<std::uint16_t, StreamRun> runs_;
        std::map<std::uint16_t, Pace> paces_;
        std::shared_ptr<Streams> streams_;
        FileHeader header_{};
        std::string summary_;
        std::size_t summaries_ = 0;
        std::uint32_t sequence_ = 0;
        float clock_ = 0;
        bool started_ = false;
        bool ended_ = false;
        bool broken_ = false;
    };

    // Writes a whole Compact file in place of whatever is there, through a temporary file: a crash at any point leaves
    // a whole file. Reads it back first, and leaves the old one where anything differs. With `onlyIfThere` one deleted
    // in the meantime, which can take seconds, doesn't come back.
    bool WriteCompactFile(const std::filesystem::path& path, const Contents& contents, bool onlyIfThere);

    // Replaces a finished Live file with its Compact form. Returns the state the file is in afterwards. Busy and
    // Missing can be tried again.
    FileState Compact(const std::filesystem::path& path);

    // Gives a finished file newer stats, by a chunk at its end. Only a file that is then Live or Compact has them;
    // Busy, also after a failed write, and Missing can be tried again.
    FileState PutSummary(const std::filesystem::path& path, std::string_view json, std::int64_t writtenAt);

    // Rewrites a finished file without its records, so that only the stats are left.
    bool DropRecords(const std::filesystem::path& path);
} // namespace MatchLedger::StreamFile
