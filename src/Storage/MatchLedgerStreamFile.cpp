#include "Storage/MatchLedgerStreamFile.h"

#include <lzma.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <system_error>
#include <type_traits>
#include <utility>

#include "Assets/MatchLedgerGameFiles.h"
#include "Model/MatchLedgerModel.h"
#include "Support/MatchLedgerFileUtil.h"
#include "Support/MatchLedgerPages.h"

namespace MatchLedger {
    namespace {
        struct DeferredVirtualRelease {
            std::byte* base = nullptr;

            ~DeferredVirtualRelease() {
                if (base) Pages::Release(base);
            }
        };
    } // namespace

    StreamMemory::~StreamMemory() {
        if (!base_) return;

        if (committed_ >= 256 * 1024) {
            auto release = std::make_shared<DeferredVirtualRelease>();
            release->base = std::exchange(base_, nullptr);
            GameFiles::FreeInBackground(std::move(release));
        } else {
            Pages::Release(base_);
        }
    }

    std::byte* StreamMemory::Reserve(std::size_t bytes) {
        if (!bytes) return nullptr;
        base_ = Pages::Reserve(bytes);
        return base_;
    }

    bool StreamMemory::Commit(std::byte* at, std::size_t bytes) {
        if (!bytes) return true;
        if (!Pages::Commit(at, bytes)) return false;
        committed_ += bytes;
        return true;
    }
} // namespace MatchLedger

namespace MatchLedger::StreamFile {
    namespace {
        namespace fs = std::filesystem;

        constexpr char FileMagic[4] = {'W', 'L', 'S', '1'};
        constexpr std::uint32_t ChunkMagic = 0x4b434c57; // "WLCK"
        // 2 compresses with LZMA and compacts a match into one data chunk.
        constexpr std::uint16_t Version = 2;
        constexpr std::uint16_t FlagXpress = 1;
        constexpr std::uint16_t FlagLzma = 2;

        // Far past any match, and keeps a stray huge file from being read at all.
        constexpr std::size_t MaximumFileBytes = std::size_t{512} * 1024 * 1024;
        constexpr std::size_t MaximumChunkBytes = std::size_t{256} * 1024 * 1024;
        // Records shorter than this build's are widened to it, which for one-byte records takes over 200 times the file.
        constexpr std::size_t MaximumStreamBytes = 2 * MaximumFileBytes;
        // No match runs six hours. A clock or a record's time past it is someone's doing, and readers that work
        // through "the match so far" would never finish.
        constexpr float MostMatchSeconds = 6 * 3600;
        // The relay takes chunks of 4 MiB, never compressed.
        constexpr std::size_t MaximumLiveChunkBytes = 8 * 1024 * 1024;

        // About four times the busiest second of any stream in 149 recorded matches, and more for most.
        std::size_t MostASecond(std::size_t room) {
            return (std::max<std::size_t>)(256, room / 40);
        }

        // A recording's records can be a stranger's, followed or opened. Every reader searches them by time and
        // walks a window of them each frame, so times are made finite and never run back, and only so many are
        // taken for one second of the match.
        template<class Record>
        bool Admit(Record& record, Follower::Pace& pace, std::size_t mostASecond) {
            if constexpr (requires { record.at; }) {
                // Also catches NaN.
                if (!(record.at >= pace.at)) record.at = pace.at;
                record.at = std::clamp(record.at, -MostMatchSeconds, MostMatchSeconds);
                pace.at = record.at;
                const auto second = static_cast<std::int32_t>(record.at);
                if (second != pace.second) {
                    pace.second = second;
                    pace.taken = 0;
                }
                return pace.taken++ < mostASecond;
            } else {
                return true;
            }
        }

        struct Chunk {
            ChunkHeader header{};
            std::span<const std::byte> payload;
            std::size_t next = 0; // Where the next chunk starts.
        };

        struct StreamRead {
            std::uint32_t records = 0;
            std::uint16_t recordBytes = 0;
        };

        std::size_t Aligned(std::size_t bytes) {
            return (bytes + 7) & ~std::size_t{7};
        }

        std::uint64_t Checksum(std::span<const std::byte> bytes) {
            constexpr std::uint64_t Multiplier = 0x9E3779B97F4A7C15;
            std::uint64_t hash = bytes.size() * Multiplier;
            std::size_t at = 0;

            for (; at + 8 <= bytes.size(); at += 8) {
                std::uint64_t word = 0;
                std::memcpy(&word, bytes.data() + at, 8);
                hash = std::rotl(hash ^ word, 29) * Multiplier;
            }

            std::uint64_t tail = 0;
            if (at < bytes.size()) std::memcpy(&tail, bytes.data() + at, bytes.size() - at);
            hash = std::rotl(hash ^ tail, 29) * Multiplier;
            return hash ^ (hash >> 32);
        }

        template<class T>
        std::span<const std::byte> BytesBefore(const T& value, const std::uint64_t& checksum) {
            return {reinterpret_cast<const std::byte*>(&value), static_cast<std::size_t>(reinterpret_cast<const std::byte*>(&checksum) - reinterpret_cast<const std::byte*>(&value))};
        }

        // Version 1 compressed with XPRESS, the plain LZ77 of [MS-XCA] 2.4, as ntdll's COMPRESSION_FORMAT_XPRESS
        // wrote it. Decoded here rather than by ntdll, whose Wine build has only LZNT1.
        bool UnpackXpress(std::span<const std::byte> stored, std::size_t rawBytes, std::vector<std::byte>& raw) {
            raw.resize(rawBytes);
            const auto* in = reinterpret_cast<const std::uint8_t*>(stored.data());
            auto* out = reinterpret_cast<std::uint8_t*>(raw.data());
            std::size_t read = 0;
            std::size_t written = 0;
            std::uint32_t flags = 0;
            int flagsLeft = 0;
            // A long match's extra length takes half a byte, and the next long match takes the other half. 0 while none is open.
            std::size_t openHalfByte = 0;

            const auto take = [&](std::size_t bytes, std::uint32_t& value) {
                if (stored.size() - read < bytes) return false;
                value = 0;
                std::memcpy(&value, in + read, bytes);
                read += bytes;
                return true;
            };

            while (written < rawBytes) {
                if (!flagsLeft) {
                    if (!take(4, flags)) return false;
                    flagsLeft = 32;
                }

                --flagsLeft;
                if (!((flags >> flagsLeft) & 1)) {
                    if (read == stored.size()) return false;
                    out[written++] = in[read++];
                    continue;
                }

                std::uint32_t match = 0;
                if (!take(2, match)) return false;
                const std::size_t distance = (match >> 3) + 1;
                std::size_t length = match & 7;

                if (length == 7) {
                    std::uint32_t half = 0;
                    if (openHalfByte) {
                        half = in[openHalfByte] >> 4;
                        openHalfByte = 0;
                    } else {
                        openHalfByte = read;
                        if (!take(1, half)) return false;
                        half &= 15;
                    }
                    length += half;

                    if (half == 15) {
                        std::uint32_t extra = 0;
                        if (!take(1, extra)) return false;
                        if (extra == 255) {
                            // The whole length less 3, in 16 bits, or in 32 after a 16-bit zero.
                            if (!take(2, extra) || (!extra && !take(4, extra)) || extra < 22) return false;
                            length = extra;
                        } else {
                            length += extra;
                        }
                    }
                }
                length += 3;

                if (distance > written || length > rawBytes - written) return false;
                for (const std::size_t end = written + length; written < end; ++written)
                    out[written] = out[written - distance];
            }
            return true;
        }

        bool ValidHeader(const FileHeader& header) {
            return !std::memcmp(header.magic, FileMagic, sizeof(FileMagic)) && Checksum(BytesBefore(header, header.checksum)) == header.checksum;
        }

        std::uint16_t Key(const TableEntry& entry) {
            return static_cast<std::uint16_t>(entry.kind << 8 | entry.slot);
        }

        // Reads a table's entries and checks that they and the roster lie inside the payload. Runs follow one another as
        // the writer lays them out, so no record is read twice and a table never holds more records than bytes.
        bool ReadTable(std::span<const std::byte> payload, std::vector<TableEntry>& entries, std::string_view& roster) {
            TableHeader table{};
            if (payload.size() < sizeof(table)) return false;

            std::memcpy(&table, payload.data(), sizeof(table));
            const auto tableEnd = sizeof(table) + std::size_t{table.entries} * sizeof(TableEntry);
            if (tableEnd + table.rosterBytes > payload.size()) return false;

            entries.resize(table.entries);
            if (table.entries) std::memcpy(entries.data(), payload.data() + sizeof(table), table.entries * sizeof(TableEntry));

            std::uint64_t previousEnd = tableEnd;
            for (const auto& entry : entries) {
                const auto bytes = std::uint64_t{entry.count} * entry.recordBytes;
                if (!entry.recordBytes || entry.offset < previousEnd || entry.offset + bytes > payload.size() - table.rosterBytes) return false;
                previousEnd = entry.offset + bytes;
            }

            roster = {reinterpret_cast<const char*>(payload.data()) + payload.size() - table.rosterBytes, table.rosterBytes};
            return true;
        }

        bool IsTable(ChunkKind kind) {
            return kind == ChunkKind::Data || kind == ChunkKind::Key;
        }

        std::span<std::byte> RecordsOf(std::span<std::byte> payload, const TableEntry& entry) {
            return payload.subspan(entry.offset, std::size_t{entry.count} * entry.recordBytes);
        }

        // Version 2 compresses with LZMA at its slowest and smallest, which a finished match can afford. A table's
        // runs of records may first be rewritten field by field as the change from the record before (or the
        // change of that change), each byte of the field gathered into its own plane, so that steady times and
        // smooth movement repeat where the raw records didn't. Chunk payload: the 32-bit length of how each run
        // was rewritten, then LZMA of that description followed by the rewritten payload.
        constexpr std::uint32_t LzmaSmallest = 9 | LZMA_PRESET_EXTREME;
        // Only compares one way of storing a run against another.
        constexpr std::uint32_t LzmaQuick = 1;
        // The largest matches found nothing more with a larger dictionary, and compressing takes about twelve times its
        // size in memory while the game loads the lobby.
        constexpr std::uint32_t LzmaLargestDictionary = 8u * 1024 * 1024;
        // What earlier builds compressed with.
        constexpr std::uint32_t LzmaLargestReadDictionary = 16u * 1024 * 1024;

        constexpr std::byte RunAsIs{0};
        constexpr std::byte RunPredicted{1};
        constexpr std::uint8_t HighestOrder = 2;
        // A match's streams take a few thousand trials. A file with far more streams or fields than any build writes
        // would otherwise keep compaction going for hours.
        constexpr std::size_t MostPredictionTrials = std::size_t{1} << 16;
        // Trying whole runs took half the time of a compaction and chose no better.
        constexpr std::size_t MostTriedRecords = 2048;

        lzma_options_lzma LzmaOptions(std::uint32_t preset, std::size_t bytes) {
            lzma_options_lzma options{};
            lzma_lzma_preset(&options, preset);
            const auto most = (std::min)(options.dict_size, LzmaLargestDictionary);
            options.dict_size = static_cast<std::uint32_t>(std::clamp<std::size_t>(bytes, LZMA_DICT_SIZE_MIN, most));
            return options;
        }

        // LZMA of `in` written into `out` from `at`, no further than its end. Returns where it ended, or 0 when it didn't fit.
        std::size_t LzmaEncode(std::span<const std::byte> in, std::uint32_t preset, std::span<std::byte> out, std::size_t at) {
            auto options = LzmaOptions(preset, in.size());
            const lzma_filter filters[] = {{LZMA_FILTER_LZMA1, &options}, {LZMA_VLI_UNKNOWN, nullptr}};
            std::size_t end = at;
            const auto status = lzma_raw_buffer_encode(filters, nullptr, reinterpret_cast<const std::uint8_t*>(in.data()), in.size(), reinterpret_cast<std::uint8_t*>(out.data()), &end, out.size());
            return status == LZMA_OK ? end : 0;
        }

        std::size_t LzmaQuickSize(std::span<const std::byte> in) {
            std::vector<std::byte> out(in.size() + in.size() / 4 + 64);
            const auto end = LzmaEncode(in, LzmaQuick, out, 0);
            return end ? end : out.size();
        }

        bool LzmaDecode(std::span<const std::byte> in, std::span<std::byte> out) {
            // The encoder's dictionary is no larger than its input or LzmaLargestReadDictionary, so neither is any distance it used.
            lzma_options_lzma options{};
            lzma_lzma_preset(&options, LzmaQuick);
            options.dict_size = static_cast<std::uint32_t>(std::clamp<std::size_t>(out.size(), LZMA_DICT_SIZE_MIN, LzmaLargestReadDictionary));
            const lzma_filter filters[] = {{LZMA_FILTER_LZMA1, &options}, {LZMA_VLI_UNKNOWN, nullptr}};

            std::size_t read = 0;
            std::size_t written = 0;
            const auto status = lzma_raw_buffer_decode(filters, nullptr, reinterpret_cast<const std::uint8_t*>(in.data()), &read, in.size(), reinterpret_cast<std::uint8_t*>(out.data()), &written, out.size());
            return status == LZMA_OK && written == out.size();
        }

        // Each value less the one before, `order` times over.
        void Difference(std::span<std::uint32_t> values, std::uint8_t order) {
            for (std::uint8_t pass = 0; pass < order; ++pass) {
                for (std::size_t n = values.size(); n-- > 1;)
                    values[n] -= values[n - 1];
            }
        }

        void Sum(std::span<std::uint32_t> values, std::uint8_t order) {
            for (std::uint8_t pass = 0; pass < order; ++pass) {
                for (std::size_t n = 1; n < values.size(); ++n)
                    values[n] += values[n - 1];
            }
        }

        // Every value's lowest byte, then every value's second byte, and so on.
        void PutPlanes(std::span<const std::uint32_t> values, std::byte* out) {
            for (std::size_t plane = 0; plane < 4; ++plane) {
                for (std::size_t n = 0; n < values.size(); ++n)
                    out[plane * values.size() + n] = static_cast<std::byte>(values[n] >> (8 * plane));
            }
        }

        void TakePlanes(const std::byte* in, std::span<std::uint32_t> values) {
            std::fill(values.begin(), values.end(), 0u);
            for (std::size_t plane = 0; plane < 4; ++plane) {
                for (std::size_t n = 0; n < values.size(); ++n)
                    values[n] |= std::to_integer<std::uint32_t>(in[plane * values.size() + n]) << (8 * plane);
            }
        }

        void ReadField(std::span<const std::byte> records, std::size_t recordBytes, std::size_t field, std::span<std::uint32_t> values) {
            for (std::size_t n = 0; n < values.size(); ++n)
                std::memcpy(&values[n], records.data() + n * recordBytes + field * 4, 4);
        }

        void WriteField(std::span<std::byte> records, std::size_t recordBytes, std::size_t field, std::span<const std::uint32_t> values) {
            for (std::size_t n = 0; n < values.size(); ++n)
                std::memcpy(records.data() + n * recordBytes + field * 4, &values[n], 4);
        }

        void PredictField(std::span<const std::byte> records, std::size_t recordBytes, std::size_t field, std::uint8_t order, std::byte* planes) {
            std::vector<std::uint32_t> values(records.size() / recordBytes);
            ReadField(records, recordBytes, field, values);
            Difference(values, order);
            PutPlanes(values, planes);
        }

        std::vector<std::byte> PredictFields(std::span<const std::byte> records, std::size_t recordBytes, std::span<const std::byte> orders) {
            std::vector<std::byte> predicted(records.size());
            const std::size_t fieldBytes = records.size() / recordBytes * 4;
            for (std::size_t field = 0; field < orders.size(); ++field)
                PredictField(records, recordBytes, field, std::to_integer<std::uint8_t>(orders[field]), predicted.data() + field * fieldBytes);
            return predicted;
        }

        // About how many bits a field's planes compress to: a byte that repeats the one before costs next to nothing, the
        // others by how seldom they are. Trial compressions chose no better and took a fifth of a whole compaction.
        double PlaneBits(std::span<const std::byte> planes) {
            const std::size_t count = planes.size() / 4;
            const auto bits = [](double part, double whole) { return part > 0 ? part * std::log2(whole / part) : 0.0; };
            double sum = 0;
            for (std::size_t plane = 0; plane < 4; ++plane) {
                const auto bytes = planes.subspan(plane * count, count);
                std::array<std::uint32_t, 256> changedTo{};
                std::size_t changes = 1;
                ++changedTo[std::to_integer<std::size_t>(bytes[0])];
                for (std::size_t n = 1; n < count; ++n) {
                    const bool changed = bytes[n] != bytes[n - 1];
                    changedTo[std::to_integer<std::size_t>(bytes[n])] += changed;
                    changes += changed;
                }
                const auto all = static_cast<double>(count);
                const auto changing = static_cast<double>(changes);
                sum += bits(changing, all) + bits(all - changing, all);
                for (const auto value : changedTo)
                    sum += bits(value, changing);
            }
            return sum;
        }

        // Rewrites a run of records field by field when that compresses better, and says how in `how`. What it tries comes
        // out of `trials`; a run that needs more than are left stays as it is.
        void Predict(std::span<std::byte> records, std::size_t recordBytes, std::size_t& trials, std::vector<std::byte>& how) {
            const std::size_t count = records.size() / recordBytes;
            const std::size_t fields = recordBytes / 4;
            const std::size_t cost = fields * (HighestOrder + 1) + 2;
            if (recordBytes % 4 || count < 3 || cost > trials) {
                how.push_back(RunAsIs);
                return;
            }
            trials -= cost;

            const std::size_t tried = (std::min)(count, MostTriedRecords);
            const auto sample = records.subspan((count - tried) / 2 * recordBytes, tried * recordBytes);
            std::vector<std::byte> planes(tried * 4);
            std::vector<std::byte> orders(fields);
            for (std::size_t field = 0; field < fields; ++field) {
                double smallest = (std::numeric_limits<double>::max)();
                for (std::uint8_t order = 0; order <= HighestOrder; ++order) {
                    PredictField(sample, recordBytes, field, order, planes.data());
                    const double size = PlaneBits(planes);
                    if (size >= smallest) break;
                    smallest = size;
                    orders[field] = std::byte{order};
                }
            }

            if (LzmaQuickSize(PredictFields(sample, recordBytes, orders)) >= LzmaQuickSize(sample)) {
                how.push_back(RunAsIs);
                return;
            }

            how.push_back(RunPredicted);
            how.insert(how.end(), orders.begin(), orders.end());
            const auto predicted = PredictFields(records, recordBytes, orders);
            std::memcpy(records.data(), predicted.data(), records.size());
        }

        // Undoes Predict, taking its description from the front of `how`.
        bool Unpredict(std::span<std::byte> records, std::size_t recordBytes, std::span<const std::byte>& how) {
            if (how.empty()) return false;

            const auto method = how.front();
            how = how.subspan(1);
            if (method == RunAsIs) return true;

            const std::size_t fields = recordBytes / 4;
            if (method != RunPredicted || recordBytes % 4 || how.size() < fields) return false;

            const std::vector<std::byte> predicted(records.begin(), records.end());
            const std::size_t count = records.size() / recordBytes;
            std::vector<std::uint32_t> values(count);
            for (std::size_t field = 0; field < fields; ++field) {
                const auto order = std::to_integer<std::uint8_t>(how[field]);
                if (order > HighestOrder) return false;

                TakePlanes(predicted.data() + field * count * 4, values);
                Sum(values, order);
                WriteField(records, recordBytes, field, values);
            }
            how = how.subspan(fields);
            return true;
        }

        bool Pack(ChunkKind kind, std::span<const std::byte> raw, std::vector<std::byte>& packed) {
            if (raw.size() > MaximumChunkBytes) return false;

            std::vector<std::byte> how;
            std::vector<std::byte> payload(raw.begin(), raw.end());
            if (IsTable(kind)) {
                std::vector<TableEntry> entries;
                std::string_view roster;
                if (!ReadTable(raw, entries, roster)) return false;
                std::size_t trials = MostPredictionTrials;
                for (const auto& entry : entries)
                    Predict(RecordsOf(payload, entry), entry.recordBytes, trials, how);
            }
            payload.insert(payload.begin(), how.begin(), how.end());

            // Compressing to no less than the raw size isn't worth anything, and LZMA reports running out of room.
            const auto howBytes = static_cast<std::uint32_t>(how.size());
            packed.resize(raw.size());
            std::memcpy(packed.data(), &howBytes, sizeof(howBytes));
            const auto end = LzmaEncode(payload, LzmaSmallest, packed, sizeof(howBytes));
            if (!end) return false;

            packed.resize(end);
            return true;
        }

        bool UnpackLzma(ChunkKind kind, std::span<const std::byte> stored, std::size_t rawBytes, std::vector<std::byte>& raw) {
            std::uint32_t howBytes = 0;
            if (stored.size() < sizeof(howBytes)) return false;
            std::memcpy(&howBytes, stored.data(), sizeof(howBytes));
            // A run is described by a byte for its 28-byte table entry, and a byte per field once it holds three records,
            // so the description is never more than a twelfth of the payload.
            if (howBytes > rawBytes / 8) return false;

            raw.resize(howBytes + rawBytes);
            if (!LzmaDecode(stored.subspan(sizeof(howBytes)), raw)) return false;

            const std::vector<std::byte> described(raw.begin(), raw.begin() + howBytes);
            raw.erase(raw.begin(), raw.begin() + howBytes);
            if (!IsTable(kind)) return described.empty();

            std::vector<TableEntry> entries;
            std::string_view roster;
            if (!ReadTable(raw, entries, roster)) return false;

            std::span<const std::byte> how = described;
            for (const auto& entry : entries) {
                if (!Unpredict(RecordsOf(raw, entry), entry.recordBytes, how)) return false;
            }
            return how.empty();
        }

        // False for one that is damaged, or compressed in a way this build doesn't know.
        bool KnownHeader(const ChunkHeader& header) {
            const bool knownCompression = !header.flags || header.flags == FlagXpress || header.flags == FlagLzma;
            return header.magic == ChunkMagic && Checksum(BytesBefore(header, header.headerChecksum)) == header.headerChecksum && header.rawBytes <= MaximumChunkBytes && knownCompression;
        }

        void ReadSummary(std::span<const std::byte> payload, std::string& json, std::int64_t& writtenAt) {
            if (payload.size() < sizeof(writtenAt)) return;
            std::memcpy(&writtenAt, payload.data(), sizeof(writtenAt));
            json.assign(reinterpret_cast<const char*>(payload.data()) + sizeof(writtenAt), payload.size() - sizeof(writtenAt));
        }

        // The part of a chunk after its header, with compression undone. Null at a torn or damaged chunk, or at one
        // that would unpack past `unpackable`, what is left of the bytes the file's chunks may unpack to in all.
        std::optional<Chunk> ChunkAt(std::span<const std::byte> file, std::size_t offset, std::size_t& unpackable, std::vector<std::byte>& unpacked) {
            if (offset > file.size() || file.size() - offset < sizeof(ChunkHeader)) return std::nullopt;

            Chunk chunk{};
            std::memcpy(&chunk.header, file.data() + offset, sizeof(ChunkHeader));
            const auto& header = chunk.header;
            if (!KnownHeader(header)) return std::nullopt;

            const auto start = offset + sizeof(ChunkHeader);
            if (header.storedBytes > file.size() - start) return std::nullopt;

            const auto stored = file.subspan(start, header.storedBytes);
            if (Checksum(stored) != header.payloadChecksum) return std::nullopt;

            chunk.payload = stored;
            if (header.flags) {
                if (header.rawBytes > unpackable) return std::nullopt;
                unpackable -= header.rawBytes;
                const bool whole = header.flags == FlagXpress ? UnpackXpress(stored, header.rawBytes, unpacked) : UnpackLzma(header.kind, stored, header.rawBytes, unpacked);
                if (!whole) return std::nullopt;
                chunk.payload = unpacked;
            } else if (header.rawBytes != header.storedBytes) {
                return std::nullopt;
            }

            chunk.next = start + Aligned(header.storedBytes);
            return chunk;
        }

        std::vector<std::byte> Joined(const std::vector<const Piece*>& pieces) {
            std::uint64_t bytes = 0;
            for (const auto* piece : pieces)
                bytes += std::uint64_t{piece->entry.count} * piece->entry.recordBytes;

            std::vector<std::byte> joined(static_cast<std::size_t>(bytes));
            std::size_t at = 0;
            for (const auto* piece : pieces) {
                const std::size_t size = std::size_t{piece->entry.count} * piece->entry.recordBytes;
                if (size) std::memcpy(joined.data() + at, piece->records, size);
                at += size;
            }
            return joined;
        }

        std::map<std::uint16_t, std::vector<const Piece*>> ByStream(const Contents& contents) {
            std::map<std::uint16_t, std::vector<const Piece*>> streams;
            for (const auto& piece : contents.pieces)
                streams[Key(piece.entry)].push_back(&piece);
            return streams;
        }

        // Every stream the same, record for record, however it is cut into pieces.
        bool SameRecords(const Contents& a, const Contents& b) {
            const auto first = ByStream(a);
            const auto second = ByStream(b);
            if (first.size() != second.size()) return false;

            for (const auto& [key, pieces] : first) {
                const auto other = second.find(key);
                if (other == second.end() || pieces.front()->entry.recordBytes != other->second.front()->entry.recordBytes || Joined(pieces) != Joined(other->second)) return false;
            }
            return true;
        }
    } // namespace

    struct Writer::Part {
        TableEntry entry{};
        const void* records = nullptr;

        // Lists of effects and deployables have their times in an index beside them.
        template<class Record>
        static Part Of(StreamKind kind, std::size_t slot, const Streams& streams, std::span<const Record> records, std::size_t first, std::size_t total) {
            const auto players = streams.PlayerIds();
            const std::int32_t player = Streams::ForOnePlayer(kind) && slot < players.size() ? players[slot] : 0;
            const auto time = [](const Record& record) {
                if constexpr (requires { record.at; })
                    return record.at;
                else
                    return 0.0f;
            };

            return {{static_cast<std::uint8_t>(kind), static_cast<std::uint8_t>(slot), static_cast<std::uint16_t>(sizeof(Record)), player, static_cast<std::uint32_t>(first), static_cast<std::uint32_t>(total), time(records.front()), time(records.back()), 0}, records.data()};
        }
    };

    Writer::Writer() = default;

    Writer::~Writer() {
        Close();
    }

    bool Writer::Create(const fs::path& path, std::uint64_t session, std::int64_t startedAt, std::uint32_t flashDecoder, Form form) {
        Close();

        // Readers are welcome, and another writer or a compaction is kept out until this is closed.
        FileUtil::FileHandle file = FileUtil::CreateForWriting(path, form == Form::Live);
        if (!file) return false;

        file_ = std::make_unique<FileUtil::FileHandle>(std::move(file));
        path_ = path;
        compress_ = form == Form::Compact;
        written_.clear();
        sequence_ = 0;
        clock_ = 0;

        FileHeader header{};
        std::memcpy(header.magic, FileMagic, sizeof(FileMagic));
        header.version = Version;
        header.form = form;
        header.session = session;
        header.startedAt = startedAt;
        header.flashDecoder = flashDecoder;
        header.checksum = Checksum(BytesBefore(header, header.checksum));

        const auto bytes = std::as_bytes(std::span(&header, 1));
        if (!FileUtil::WriteWhole(file_->Get(), bytes)) {
            Close();
            return false;
        }
        if (tap_) tap_(bytes);
        return true;
    }

    bool Writer::Reopen(const fs::path& path, const Outline& outline) {
        Close();

        bool busy = false;
        FileUtil::FileHandle file = FileUtil::OpenForChanging(path, busy);
        if (!file || !FileUtil::CutTo(file.Get(), outline.readableBytes)) return false;

        file_ = std::make_unique<FileUtil::FileHandle>(std::move(file));
        path_ = path;
        compress_ = outline.header.form == Form::Compact;
        written_.clear();
        sequence_ = outline.chunks;
        clock_ = outline.clock;
        return true;
    }

    bool Writer::CatchUp(Tap tap) {
        if (!file_ || !tap) return false;

        // Every write so far went out whole and in one call, so the file ends on a chunk's edge.
        std::vector<std::uint8_t> bytes;
        if (!FileUtil::ReadWholeFile(path_, bytes) || bytes.size() < sizeof(FileHeader)) return false;
        const auto file = std::as_bytes(std::span<const std::uint8_t>(bytes));
        std::vector<std::span<const std::byte>> pieces{file.first(sizeof(FileHeader))};
        for (std::size_t at = sizeof(FileHeader); at < file.size();) {
            ChunkHeader header{};
            if (file.size() - at < sizeof(header)) return false;
            std::memcpy(&header, file.data() + at, sizeof(header));
            const std::size_t size = sizeof(header) + Aligned(header.storedBytes);
            if (header.magic != ChunkMagic || file.size() - at < size) return false;
            pieces.push_back(file.subspan(at, size));
            at += size;
        }

        for (const auto piece : pieces)
            tap(piece);
        tap_ = std::move(tap);
        return true;
    }

    std::byte* Writer::PreparePayload(std::size_t rawBytes) {
        if (compress_) {
            payload_.resize(rawBytes);
            return payload_.data();
        }

        buffer_.resize(sizeof(ChunkHeader) + Aligned(rawBytes));
        return buffer_.data() + sizeof(ChunkHeader);
    }

    bool Writer::CommitPayload(ChunkKind kind, std::size_t rawBytes) {
        if (compress_) return Write(kind, payload_);
        return WriteChunk(kind, rawBytes, rawBytes, 0);
    }

    bool Writer::WriteChunk(ChunkKind kind, std::size_t storedBytes, std::size_t rawBytes, std::uint16_t flags) {
        if (!file_) return false;

        const std::size_t aligned = Aligned(storedBytes);
        const std::size_t totalBytes = sizeof(ChunkHeader) + aligned;
        std::fill(buffer_.data() + sizeof(ChunkHeader) + storedBytes, buffer_.data() + totalBytes, std::byte{0});

        const std::span<const std::byte> stored(buffer_.data() + sizeof(ChunkHeader), storedBytes);
        ChunkHeader header{};
        header.magic = ChunkMagic;
        header.kind = kind;
        header.flags = flags;
        header.storedBytes = static_cast<std::uint32_t>(storedBytes);
        header.rawBytes = static_cast<std::uint32_t>(rawBytes);
        header.sequence = sequence_++;
        header.clock = clock_;
        header.payloadChecksum = Checksum(stored);
        header.headerChecksum = Checksum(BytesBefore(header, header.headerChecksum));
        std::memcpy(buffer_.data(), &header, sizeof(header));

        const std::span<const std::byte> chunk(buffer_.data(), totalBytes);
        if (!FileUtil::WriteWhole(file_->Get(), chunk)) {
            Close();
            return false;
        }
        if (tap_) tap_(chunk);
        return true;
    }

    bool Writer::Write(ChunkKind kind, std::span<const std::byte> payload) {
        if (!file_) return false;

        const bool packed = compress_ && Pack(kind, payload, packed_);
        const std::span<const std::byte> stored = packed ? std::span<const std::byte>(packed_) : payload;
        buffer_.resize(sizeof(ChunkHeader) + Aligned(stored.size()));
        if (!stored.empty()) std::memcpy(buffer_.data() + sizeof(ChunkHeader), stored.data(), stored.size());
        return WriteChunk(kind, stored.size(), payload.size(), packed ? FlagLzma : 0);
    }

    bool Writer::Table(ChunkKind kind, const std::vector<Part>& parts, std::string_view roster) {
        if (!file_) return false;

        const TableHeader table{static_cast<std::uint32_t>(parts.size()), static_cast<std::uint32_t>(roster.size())};
        std::size_t at = Aligned(sizeof(table) + parts.size() * sizeof(TableEntry));
        const auto recordsStart = at;
        for (const auto& part : parts)
            at = Aligned(at + std::size_t{part.entry.count} * part.entry.recordBytes);

        const std::size_t rawBytes = at + roster.size();
        std::byte* dst = PreparePayload(rawBytes);

        std::memcpy(dst, &table, sizeof(table));
        std::fill(dst + sizeof(table) + parts.size() * sizeof(TableEntry), dst + recordsStart, std::byte{0});

        at = recordsStart;
        auto* entries = dst + sizeof(table);
        for (const auto& part : parts) {
            auto entry = part.entry;
            entry.offset = static_cast<std::uint32_t>(at);
            std::memcpy(entries, &entry, sizeof(entry));
            entries += sizeof(entry);

            const std::size_t bytes = std::size_t{entry.count} * entry.recordBytes;
            std::memcpy(dst + at, part.records, bytes);
            std::fill(dst + at + bytes, dst + Aligned(at + bytes), std::byte{0});
            at = Aligned(at + bytes);
            clock_ = (std::max)(clock_, entry.lastAt);
        }

        if (!roster.empty()) std::memcpy(dst + at, roster.data(), roster.size());
        return CommitPayload(kind, rawBytes);
    }

    void Writer::WriteCompact(const Contents& contents) {
        Table(ChunkKind::Key, {}, contents.roster);
        if (!contents.summary.empty()) Summary(contents.summary, contents.summaryWrittenAt);

        // One chunk for all streams, so that LZMA also finds what one player's records share with another's.
        const auto streams = ByStream(contents);
        std::vector<std::vector<std::byte>> joined;
        std::vector<Part> parts;
        joined.reserve(streams.size());
        for (const auto& [key, pieces] : streams) {
            TableEntry entry = pieces.front()->entry;
            entry.first = 0;
            entry.count = 0;
            for (const auto* piece : pieces)
                entry.count += piece->entry.count;
            entry.lastAt = pieces.back()->entry.lastAt;

            joined.push_back(Joined(pieces));
            parts.push_back({entry, joined.back().data()});
        }
        if (!parts.empty()) Table(ChunkKind::Data, parts, {});

        if (contents.ended) End(contents.endedAt);
    }

    bool Writer::Data(const Streams& streams) {
        partsScratch_.clear();
        std::size_t index = 0;
        streams.ForEach([&](StreamKind kind, std::size_t slot, const auto& stream) {
            const auto view = stream.View();
            if (written_.size() <= index) written_.push_back(0);
            const auto from = written_[index];
            if (view.size() > from) {
                partsScratch_.push_back(Part::Of(kind, slot, streams, view.subspan(from), from, view.size() - from));
                written_[index] = view.size();
            }
            ++index;
        });
        return partsScratch_.empty() || Table(ChunkKind::Data, partsScratch_, {});
    }

    bool Writer::Key(const Streams& streams, std::string_view roster) {
        partsScratch_.clear();
        // A list's one newest entry would say nothing, so its newest list goes whole.
        const auto newestFrom = [](std::span<const ListIndexRecord> index, std::size_t entries) { return index.empty() ? entries : (std::min<std::size_t>)(index.back().offset, entries); };
        streams.ForEach([&](StreamKind kind, std::size_t slot, const auto& stream) {
            const auto view = stream.View();
            std::size_t first = view.empty() ? 0 : view.size() - 1;
            if (kind == StreamKind::Effects) first = newestFrom(streams.Of(static_cast<int>(slot)).effectIndex.View(), view.size());
            if (kind == StreamKind::Deployables) first = newestFrom(streams.DeployableIndex().View(), view.size());
            if (kind == StreamKind::Pieces && !view.empty()) {
                const auto pieces = streams.Pieces().View();
                first = static_cast<std::size_t>(PieceFrameAt(pieces, pieces.back().at).data() - pieces.data());
            }
            if (first < view.size()) partsScratch_.push_back(Part::Of(kind, slot, streams, view.subspan(first), first, view.size() - first));
        });
        return Table(ChunkKind::Key, partsScratch_, roster);
    }

    bool Writer::Summary(std::string_view json, std::int64_t writtenAt) {
        if (!file_) return false;

        const std::size_t rawBytes = sizeof(writtenAt) + json.size();
        std::byte* dst = PreparePayload(rawBytes);
        std::memcpy(dst, &writtenAt, sizeof(writtenAt));
        if (!json.empty()) std::memcpy(dst + sizeof(writtenAt), json.data(), json.size());
        return CommitPayload(ChunkKind::Summary, rawBytes);
    }

    bool Writer::End(std::int64_t writtenAt) {
        return Write(ChunkKind::End, std::as_bytes(std::span(&writtenAt, 1)));
    }

    bool Writer::Flush() {
        return file_ && FileUtil::Flush(file_->Get());
    }

    void Writer::Close() {
        file_.reset();
    }

    void Parse(std::vector<std::uint8_t> bytes, Contents& contents) {
        contents = {};
        contents.file = std::move(bytes);

        const auto file = std::as_bytes(std::span<const std::uint8_t>(contents.file));
        if (file.size() < sizeof(FileHeader)) return;

        std::memcpy(&contents.header, file.data(), sizeof(FileHeader));
        if (!ValidHeader(contents.header) || contents.header.version > Version) return;

        contents.valid = true;
        contents.readableBytes = sizeof(FileHeader);

        std::map<std::uint16_t, StreamRead> read;
        std::map<std::uint16_t, StreamRead> continued;
        std::vector<TableEntry> entries;
        std::vector<std::byte> unpacked;
        // A compressed file unpacks to no more than a live one may hold, however many chunks each claim the most.
        std::size_t unpackable = MaximumFileBytes;
        auto offset = sizeof(FileHeader);

        for (std::uint32_t sequence = 0;; ++sequence) {
            const auto chunk = ChunkAt(file, offset, unpackable, unpacked);
            if (!chunk || chunk->header.sequence != sequence) return;

            const auto payload = chunk->payload;
            std::string_view roster;
            const auto kind = chunk->header.kind;

            if (kind == ChunkKind::Data || kind == ChunkKind::Key) {
                if (!ReadTable(payload, entries, roster)) return;
            } else if ((kind == ChunkKind::Summary || kind == ChunkKind::End) && payload.size() < sizeof(std::int64_t)) {
                return;
            }

            if (kind == ChunkKind::Data) {
                // A run that doesn't carry on from the one before means something between them is gone, and one of another
                // record size isn't of the same stream. Only the streams this chunk continues are copied, so many small
                // chunks cost no more than one large one.
                continued.clear();
                for (const auto& entry : entries) {
                    const auto key = Key(entry);
                    auto stream = continued.find(key);
                    if (stream == continued.end()) {
                        const auto known = read.find(key);
                        stream = continued.emplace(key, known == read.end() ? StreamRead{0, entry.recordBytes} : known->second).first;
                    }
                    if (entry.first != stream->second.records || entry.recordBytes != stream->second.recordBytes) return;
                    stream->second.records += entry.count;
                }
                for (const auto& [key, stream] : continued)
                    read[key] = stream;

                for (const auto& entry : entries) {
                    if (entry.count) contents.pieces.push_back({entry, payload.data() + entry.offset});
                }
                // Moving a vector leaves its bytes where they are.
                if (chunk->header.flags) contents.unpacked.push_back(std::exchange(unpacked, {}));
            } else if (kind == ChunkKind::Key) {
                contents.roster = roster;
            } else if (kind == ChunkKind::Summary) {
                ReadSummary(payload, contents.summary, contents.summaryWrittenAt);
            } else if (kind == ChunkKind::End) {
                contents.ended = true;
                std::memcpy(&contents.endedAt, payload.data(), sizeof(contents.endedAt));
            }

            if (std::isfinite(chunk->header.clock)) contents.clock = std::clamp(chunk->header.clock, contents.clock, MostMatchSeconds);
            ++contents.chunks;
            contents.readableBytes = (std::min)(chunk->next, file.size());
            offset = chunk->next;
        }
    }

    bool Read(const fs::path& path, Contents& contents) {
        contents = {};
        try {
            std::vector<std::uint8_t> bytes;
            if (!FileUtil::ReadWholeFile(path, bytes, MaximumFileBytes)) return false;
            Parse(std::move(bytes), contents);
            return true;
        } catch (...) {
            contents = {};
            return false;
        }
    }

    bool ReadOutline(const fs::path& path, Outline& outline) {
        outline = {};
        FileUtil::FileHandle file = FileUtil::OpenForReading(path);
        std::uint64_t size = 0;
        if (!file || !FileUtil::SizeOf(file.Get(), size)) return false;

        const auto read = [&file](void* into, std::size_t bytes) {
            std::size_t got = 0;
            return FileUtil::ReadSome(file.Get(), into, bytes, got) && got == bytes;
        };
        if (!read(&outline.header, sizeof(FileHeader)) || !ValidHeader(outline.header) || outline.header.version > Version) return false;
        outline.readableBytes = sizeof(FileHeader);

        struct Found {
            std::uint64_t at = 0;
            std::size_t bytes = 0;
        };
        std::vector<Found> summaries;
        while (size - outline.readableBytes >= sizeof(ChunkHeader)) {
            ChunkHeader header{};
            if (!FileUtil::SeekTo(file.Get(), outline.readableBytes) || !read(&header, sizeof(header))) break;
            if (!KnownHeader(header) || header.sequence != outline.chunks) break;

            const std::uint64_t chunkBytes = sizeof(ChunkHeader) + Aligned(header.storedBytes);
            if (chunkBytes > size - outline.readableBytes) break;

            if (header.kind == ChunkKind::Summary) summaries.push_back({outline.readableBytes, static_cast<std::size_t>(chunkBytes)});
            if (header.kind == ChunkKind::Data) outline.recordBytes += chunkBytes;
            if (header.kind == ChunkKind::End) outline.ended = true;
            if (std::isfinite(header.clock)) outline.clock = std::clamp(header.clock, outline.clock, MostMatchSeconds);
            outline.readableBytes += chunkBytes;
            ++outline.chunks;
        }

        std::vector<std::byte> bytes;
        std::vector<std::byte> unpacked;
        while (!summaries.empty() && outline.summary.empty()) {
            const Found found = summaries.back();
            summaries.pop_back();
            bytes.resize(found.bytes);
            if (!FileUtil::SeekTo(file.Get(), found.at) || !read(bytes.data(), bytes.size())) continue;

            std::size_t unpackable = MaximumChunkBytes;
            const auto chunk = ChunkAt(bytes, 0, unpackable, unpacked);
            if (chunk) ReadSummary(chunk->payload, outline.summary, outline.summaryWrittenAt);
        }
        return true;
    }

    std::unique_ptr<Streams> ToStreams(const Contents& contents) {
        const auto pieces = ByStream(contents);
        const auto piecesOf = [&pieces](StreamKind kind, std::size_t slot) -> const std::vector<const Piece*>* {
            const auto found = pieces.find(static_cast<std::uint16_t>(static_cast<unsigned>(kind) << 8 | slot));
            return found == pieces.end() ? nullptr : &found->second;
        };

        const auto countOf = [&piecesOf](StreamKind kind, std::size_t slot) {
            std::size_t count = 0;
            if (const auto* list = piecesOf(kind, slot)) {
                for (const auto* piece : *list)
                    count += piece->entry.count;
            }
            return count;
        };

        auto streams = std::make_unique<Streams>();
        std::size_t streamBytes = 0;
        streams->ForEach([&](StreamKind kind, std::size_t slot, const auto& stream) { streamBytes += countOf(kind, slot) * sizeof(typename decltype(stream.View())::value_type); });
        if (streamBytes > MaximumStreamBytes) return streams;
        streams->Reserve(countOf);

        for (const auto& piece : contents.pieces) {
            if (piece.entry.slot < StreamPlayers && piece.entry.player) streams->PlaceSlot(piece.entry.slot, piece.entry.player);
        }

        streams->ForEach([&](StreamKind kind, std::size_t slot, auto& stream) {
            const auto* list = piecesOf(kind, slot);
            if (!list) return;

            using Record = typename decltype(stream.View())::value_type;
            for (const auto* piece : *list) {
                const auto& entry = piece->entry;
                if (entry.recordBytes == sizeof(Record)) {
                    stream.Append({reinterpret_cast<const Record*>(piece->records), entry.count});
                    continue;
                }
                // A build with a longer or shorter record: its fields come first, the rest stay zero.
                for (std::uint32_t i = 0; i < entry.count; ++i) {
                    Record record{};
                    std::memcpy(&record, piece->records + std::size_t{i} * entry.recordBytes, (std::min<std::size_t>)(entry.recordBytes, sizeof(Record)));
                    stream.Push(record);
                }
            }
        });

        streams->ForEach([](StreamKind kind, std::size_t, auto& stream) {
            Follower::Pace pace;
            const std::size_t mostASecond = MostASecond(LiveStreamRoom(kind));
            const auto records = stream.Records();
            std::size_t kept = 0;
            for (auto& record : records)
                if (Admit(record, pace, mostASecond)) records[kept++] = record;
            stream.Cut(kept);
        });

        streams->FillTravelled();
        streams->FillOwnFlash();
        return streams;
    }

    FileState Peek(const fs::path& path) {
        bool busy = false;
        FileUtil::FileHandle file = FileUtil::OpenUnlessWritten(path, busy);
        if (!file) return busy ? FileState::Busy : FileState::Missing;

        FileHeader header{};
        std::size_t got = 0;
        if (!FileUtil::ReadSome(file.Get(), &header, sizeof(header), got)) return FileState::Missing;
        if (got != sizeof(header) || !ValidHeader(header)) return FileState::Unreadable;
        if (header.version > Version) return FileState::Newer;
        return header.form == Form::Compact ? FileState::Compact : FileState::Live;
    }

    bool WriteCompactFile(const fs::path& path, const Contents& contents, bool onlyIfThere) {
        const auto temporary = FileUtil::TemporaryPath(path);
        std::error_code error;
        {
            Writer writer;
            if (!writer.Create(temporary, contents.header.session, contents.header.startedAt, contents.header.flashDecoder, Form::Compact)) return false;
            writer.WriteCompact(contents);
            const bool whole = writer.IsOpen() && writer.Flush();
            writer.Close();
            if (!whole) {
                fs::remove(temporary, error);
                return false;
            }
        }

        // Read back before the only copy goes: a fault here costs a bigger file, never the match.
        Contents written;
        const bool same = Read(temporary, written) && written.valid && SameRecords(contents, written) && written.summary == contents.summary && written.roster == contents.roster && written.ended == contents.ended;
        if (same && (!onlyIfThere || fs::exists(path, error)) && FileUtil::ReplaceFile(temporary, path)) return true;
        fs::remove(temporary, error);
        return false;
    }

    namespace {
        // Held from reading a finished file to replacing it: the archive's worker and the settings both do.
        std::mutex changing;
    } // namespace

    FileState Compact(const fs::path& path) {
        std::scoped_lock lock(changing);
        const auto state = Peek(path);
        if (state != FileState::Live) return state;

        Contents contents;
        if (!Read(path, contents) || !contents.valid) return FileState::Live;
        return WriteCompactFile(path, contents, true) ? FileState::Compact : Peek(path);
    }

    FileState PutSummary(const fs::path& path, std::string_view json, std::int64_t writtenAt) {
        std::scoped_lock lock(changing);
        const auto state = Peek(path);
        if (state != FileState::Live && state != FileState::Compact) return state;

        Outline outline;
        if (!ReadOutline(path, outline)) return FileState::Unreadable;
        if (outline.summary == json) return state;

        Writer writer;
        if (!writer.Reopen(path, outline)) return FileState::Busy;
        return writer.Summary(json, writtenAt) && writer.Flush() ? state : FileState::Busy;
    }

    bool DropRecords(const fs::path& path) {
        std::scoped_lock lock(changing);
        const auto state = Peek(path);
        if (state != FileState::Live && state != FileState::Compact) return false;

        Contents contents;
        if (!Read(path, contents) || !contents.valid || contents.summary.empty()) return false;
        contents.pieces.clear();
        return WriteCompactFile(path, contents, true);
    }

    Follower::Follower() : streams_(NewLiveStreams()) {}

    bool Follower::Add(std::span<const std::byte> bytes) try {
        if (broken_) return false;
        pending_.insert(pending_.end(), bytes.begin(), bytes.end());

        std::size_t offset = 0;
        if (!started_) {
            if (pending_.size() < sizeof(FileHeader)) return true;
            std::memcpy(&header_, pending_.data(), sizeof(FileHeader));
            // A finished file is compacted on the streamer's disk, never on the wire.
            broken_ = !ValidHeader(header_) || header_.version > Version || header_.form != Form::Live;
            if (broken_) return false;
            started_ = true;
            offset = sizeof(FileHeader);
        }

        const std::span<const std::byte> buffer(pending_);
        while (!ended_ && buffer.size() - offset >= sizeof(ChunkHeader)) {
            ChunkHeader header{};
            std::memcpy(&header, buffer.data() + offset, sizeof(header));
            // Not compressed on the wire: a chunk that says it is could name any size to unpack to.
            broken_ = header.magic != ChunkMagic || Checksum(BytesBefore(header, header.headerChecksum)) != header.headerChecksum || header.storedBytes > MaximumLiveChunkBytes || header.flags;
            if (broken_) return false;
            if (buffer.size() - offset < sizeof(ChunkHeader) + Aligned(header.storedBytes)) break;

            std::size_t unpackable = MaximumLiveChunkBytes;
            const auto chunk = ChunkAt(buffer, offset, unpackable, unpacked_);
            broken_ = !chunk || chunk->header.sequence != sequence_ || !TakeChunk(chunk->header, chunk->payload);
            if (broken_) return false;
            ++sequence_;
            offset = chunk->next;
        }

        pending_.erase(pending_.begin(), pending_.begin() + static_cast<std::ptrdiff_t>(offset));
        return true;
    } catch (...) {
        // Out of memory, most likely. The match stops being followed; uncaught, it would end the game.
        broken_ = true;
        return false;
    }

    bool Follower::TakeChunk(const ChunkHeader& header, std::span<const std::byte> payload) {
        if (header.kind == ChunkKind::Data && !TakeData(payload)) return false;
        if (header.kind == ChunkKind::Summary) {
            if (payload.size() < sizeof(std::int64_t)) return false;
            summary_.assign(reinterpret_cast<const char*>(payload.data()) + sizeof(std::int64_t), payload.size() - sizeof(std::int64_t));
            ++summaries_;
        }
        // A key chunk repeats records the data chunks before it already brought, as a viewer always starts at chunk 0.
        if (header.kind == ChunkKind::End) ended_ = true;
        if (std::isfinite(header.clock)) clock_ = std::clamp(header.clock, clock_, MostMatchSeconds);
        return true;
    }

    bool Follower::TakeData(std::span<const std::byte> payload) {
        std::string_view roster;
        if (!ReadTable(payload, entries_, roster)) return false;

        // As the file reader: a run that doesn't carry on from the one before means something between them is gone.
        std::map<std::uint16_t, std::vector<const TableEntry*>> byStream;
        for (const auto& entry : entries_) {
            auto& run = runs_.try_emplace(Key(entry), StreamRun{0, entry.recordBytes}).first->second;
            if (entry.first != run.records || entry.recordBytes != run.recordBytes) return false;
            run.records += entry.count;
            if (!entry.count) continue;
            byStream[Key(entry)].push_back(&entry);
            if (entry.slot < StreamPlayers && Streams::ForOnePlayer(static_cast<StreamKind>(entry.kind))) streams_->OpenSlot(entry.slot, entry.player);
        }

        // Lists before their indexes, so a reader never finds an index entry whose list isn't there yet.
        const auto isIndex = [](StreamKind kind) { return kind == StreamKind::EffectIndex || kind == StreamKind::DeployableIndex; };
        for (const bool indexes : {false, true}) {
            streams_->ForEach([&](StreamKind kind, std::size_t slot, auto& stream) {
                if (isIndex(kind) != indexes) return;
                const auto found = byStream.find(static_cast<std::uint16_t>(static_cast<unsigned>(kind) << 8 | slot));
                if (found == byStream.end()) return;

                using Record = typename decltype(stream.View())::value_type;
                auto& pace = paces_[found->first];
                const std::size_t mostASecond = MostASecond(LiveStreamRoom(kind));
                for (const auto* entry : found->second) {
                    const std::byte* records = payload.data() + entry->offset;
                    // A build with a longer or shorter record: its fields come first, the rest stay zero.
                    for (std::uint32_t i = 0; i < entry->count; ++i) {
                        Record record{};
                        std::memcpy(&record, records + std::size_t{i} * entry->recordBytes, (std::min<std::size_t>)(entry->recordBytes, sizeof(Record)));
                        if (!Admit(record, pace, mostASecond)) continue;
                        if constexpr (std::is_same_v<Record, TrackRecord>)
                            streams_->PushTrack(static_cast<int>(slot), record);
                        else if constexpr (std::is_same_v<Record, FlashRecord>)
                            streams_->PushFlash(record);
                        else
                            stream.Push(record);
                    }
                }
            });
        }
        return true;
    }
} // namespace MatchLedger::StreamFile
