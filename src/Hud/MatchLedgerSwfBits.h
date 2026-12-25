#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

// Shared MSB-first bit reader, tag splitter, and SHAPERECORD decoder for uncompressed SWF / Scaleform GFX movies.
namespace MatchLedger::SwfBits {

    constexpr float Twips = 20.0f;

    struct Rect {
        float minX = 0;
        float minY = 0;
        float maxX = 0;
        float maxY = 0;
    };

    // Flash 2D affine transform: x' = a*x + c*y + tx, y' = b*x + d*y + ty.
    struct Matrix {
        float a = 1;
        float b = 0;
        float c = 0;
        float d = 1;
        float tx = 0;
        float ty = 0;

        // Applies this transform after inner.
        Matrix operator*(const Matrix& inner) const {
            return {a * inner.a + c * inner.b, b * inner.a + d * inner.b, a * inner.c + c * inner.d, b * inner.c + d * inner.d, a * inner.tx + c * inner.ty + tx, b * inner.tx + d * inner.ty + ty};
        }
    };

    struct Tag {
        unsigned code = 0;
        std::span<const std::uint8_t> body;
    };

    class Bits {
    public:
        explicit Bits(std::span<const std::uint8_t> data, std::size_t at = 0) : data_(data), at_(at), failed_(at > data.size()) {}

        [[nodiscard]] bool Failed() const {
            return failed_;
        }

        [[nodiscard]] bool Ok() const {
            return !failed_;
        }

        void Fail() {
            failed_ = true;
        }

        [[nodiscard]] std::size_t At() const {
            return at_;
        }

        void Align() {
            if (bit_ != 0) {
                bit_ = 0;
                ++at_;
            }
        }

        void Skip(unsigned bits) {
            if (failed_) return;
            const std::size_t totalBits = static_cast<std::size_t>(bit_) + bits;
            const std::size_t bytes = totalBits / 8;
            const unsigned rem = static_cast<unsigned>(totalBits % 8);
            const std::size_t remaining = data_.size() - at_;
            if (bytes > remaining || (bytes == remaining && rem > 0)) {
                at_ = data_.size();
                bit_ = 0;
                failed_ = true;
                return;
            }
            at_ += bytes;
            bit_ = rem;
        }

        std::uint32_t Unsigned(unsigned count) {
            if (failed_) return 0;
            std::uint32_t value = 0;
            for (unsigned i = 0; i < count; ++i) {
                if (at_ >= data_.size()) {
                    failed_ = true;
                    return 0;
                }
                value = (value << 1) | ((data_[at_] >> (7 - bit_)) & 1u);
                if (++bit_ == 8) {
                    bit_ = 0;
                    ++at_;
                }
            }
            return value;
        }

        std::int32_t Signed(unsigned count) {
            const std::uint32_t value = Unsigned(count);
            if (count == 0 || count >= 32) return static_cast<std::int32_t>(value);
            const std::uint32_t signBit = 1u << (count - 1);
            if (value & signBit) return static_cast<std::int32_t>(value | ~(signBit * 2u - 1u));
            return static_cast<std::int32_t>(value);
        }

        float Fixed(unsigned count) {
            return static_cast<float>(Signed(count)) / 65536.0f;
        }

        std::uint8_t U8() {
            Align();
            if (failed_ || at_ >= data_.size()) {
                failed_ = true;
                return 0;
            }
            return data_[at_++];
        }

        std::uint16_t U16() {
            const std::uint8_t low = U8();
            const std::uint8_t high = U8();
            return static_cast<std::uint16_t>(low | (static_cast<std::uint16_t>(high) << 8));
        }

        std::uint32_t U32() {
            const std::uint16_t low = U16();
            const std::uint16_t high = U16();
            return low | (static_cast<std::uint32_t>(high) << 16);
        }

        Rect ReadRect() {
            Align();
            const unsigned count = Unsigned(5);
            Rect rect;
            rect.minX = static_cast<float>(Signed(count)) / Twips;
            rect.maxX = static_cast<float>(Signed(count)) / Twips;
            rect.minY = static_cast<float>(Signed(count)) / Twips;
            rect.maxY = static_cast<float>(Signed(count)) / Twips;
            Align();
            return rect;
        }

        // Translation stays in raw twips, as stored in SWF.
        Matrix ReadMatrix() {
            Align();
            Matrix m;
            if (Unsigned(1) != 0) {
                const unsigned count = Unsigned(5);
                m.a = Fixed(count);
                m.d = Fixed(count);
            }
            if (Unsigned(1) != 0) {
                const unsigned count = Unsigned(5);
                m.b = Fixed(count);
                m.c = Fixed(count);
            }
            const unsigned count = Unsigned(5);
            m.tx = static_cast<float>(Signed(count));
            m.ty = static_cast<float>(Signed(count));
            Align();
            return m;
        }

        std::array<float, 4> ReadColor(bool alpha) {
            std::array<float, 4> color{};
            for (std::size_t channel = 0; channel < 3; ++channel) {
                color[channel] = U8() / 255.0f;
            }
            color[3] = alpha ? U8() / 255.0f : 1.0f;
            return color;
        }

    private:
        std::span<const std::uint8_t> data_;
        std::size_t at_ = 0;
        unsigned bit_ = 0;
        bool failed_ = false;
    };

    // The tags of a movie or of a sprite in it, which start at a byte of it.
    inline std::vector<Tag> TagsFrom(std::span<const std::uint8_t> movie, std::size_t at) {
        std::vector<Tag> tags;
        Bits cursor(movie, at);
        while (cursor.Ok() && cursor.At() + 2 <= movie.size()) {
            const std::uint16_t head = cursor.U16();
            const unsigned code = static_cast<unsigned>(head >> 6);
            std::size_t length = head & 0x3Fu;
            if (length == 0x3Fu) length = cursor.U32();
            if (cursor.Failed() || code == 0 || length > movie.size() - cursor.At()) break;

            const std::size_t bodyStart = cursor.At();
            tags.push_back({code, movie.subspan(bodyStart, length)});
            cursor = Bits(movie, bodyStart + length);
        }
        return tags;
    }

    // Splits an uncompressed "FWS" or "GFX" movie into tags. Compressed movies ("CWS"/"CFX") yield none.
    inline std::vector<Tag> TagsOf(std::span<const std::uint8_t> movie) {
        constexpr std::size_t HeaderSize = 8;
        if (movie.size() < HeaderSize + 1) return {};

        const bool fws = movie[0] == 'F' && movie[1] == 'W' && movie[2] == 'S';
        const bool gfx = movie[0] == 'G' && movie[1] == 'F' && movie[2] == 'X';
        if (!fws && !gfx) return {};

        Bits header(movie, HeaderSize);
        header.ReadRect();
        if (header.Failed() || header.At() + 4 > movie.size()) return {};
        return TagsFrom(movie, header.At() + 4);
    }

    // Decoded SHAPERECORD in raw SWF integer units (twips for shapes, EM units for fonts).
    // When kind == StyleChange and newStyles is true, the caller must read the trailing FillStyles/LineStyles.
    struct ShapeRecord {
        enum class Kind : std::uint8_t {
            End,
            StyleChange,
            StraightEdge,
            CurvedEdge
        };

        Kind kind = Kind::End;
        bool move = false;
        bool setFill0 = false;
        bool setFill1 = false;
        bool setLine = false;
        bool newStyles = false;
        std::uint32_t fill0 = 0;
        std::uint32_t fill1 = 0;
        std::uint32_t line = 0;
        std::int32_t dx = 0;
        std::int32_t dy = 0;
        std::int32_t controlDx = 0;
        std::int32_t controlDy = 0;
    };

    inline ShapeRecord ReadShapeRecord(Bits& bits, unsigned fillBits, unsigned lineBits) {
        ShapeRecord record;
        if (bits.Unsigned(1) == 0) {
            const std::uint32_t flags = bits.Unsigned(5);
            if (flags == 0) return record;

            record.kind = ShapeRecord::Kind::StyleChange;
            record.move = (flags & 1u) != 0;
            record.setFill0 = (flags & 2u) != 0;
            record.setFill1 = (flags & 4u) != 0;
            record.setLine = (flags & 8u) != 0;
            record.newStyles = (flags & 16u) != 0;

            if (record.move) {
                const unsigned count = bits.Unsigned(5);
                record.dx = bits.Signed(count);
                record.dy = bits.Signed(count);
            }
            if (record.setFill0) record.fill0 = bits.Unsigned(fillBits);
            if (record.setFill1) record.fill1 = bits.Unsigned(fillBits);
            if (record.setLine) record.line = bits.Unsigned(lineBits);
            return record;
        }

        const bool straight = bits.Unsigned(1) != 0;
        const unsigned count = bits.Unsigned(4) + 2;
        if (straight) {
            record.kind = ShapeRecord::Kind::StraightEdge;
            if (bits.Unsigned(1) != 0) {
                record.dx = bits.Signed(count);
                record.dy = bits.Signed(count);
            } else if (bits.Unsigned(1) != 0) {
                record.dy = bits.Signed(count);
            } else {
                record.dx = bits.Signed(count);
            }
            return record;
        }

        record.kind = ShapeRecord::Kind::CurvedEdge;
        record.controlDx = bits.Signed(count);
        record.controlDy = bits.Signed(count);
        record.dx = bits.Signed(count);
        record.dy = bits.Signed(count);
        return record;
    }

} // namespace MatchLedger::SwfBits
