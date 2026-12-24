#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <vector>
#include "Hud/MatchLedgerSwfBits.h"

// CPU rasterizer and outline extractor for uncompressed SWF / Scaleform GFX shapes and morph shapes.
// Supports solid, gradient, and bitmap fills plus solid strokes; masks, filters, and blend modes stay with the caller.
namespace MatchLedger::SwfShapes {

    using Matrix = SwfBits::Matrix;
    using Rect = SwfBits::Rect;

    // Straight RGBA color transform in [0, 1]: color * mul + add.
    struct ColorTransform {
        std::array<float, 4> mul{1, 1, 1, 1};
        std::array<float, 4> add{0, 0, 0, 0};

        // Applies this transform after inner.
        ColorTransform operator*(const ColorTransform& inner) const;
    };

    // Straight RGBA8 pixels, top to bottom. The movie places a bitmap at its declared size, which a stored texture may differ from.
    struct Bitmap {
        unsigned width = 0;
        unsigned height = 0;
        float declaredWidth = 0;
        float declaredHeight = 0;
        std::vector<std::uint8_t> pixels;
    };

    // Vector fill contour (width == 0) or stroke run (width > 0) in pixel coordinates, straight RGBA in [0, 1].
    struct Outline {
        std::array<float, 4> color{};
        float width = 0;
        bool closed = true;
        std::vector<std::array<float, 2>> points;
    };

    class Movie {
    public:
        explicit Movie(std::span<const std::uint8_t> bytes);
        ~Movie();
        Movie(Movie&&) noexcept;
        Movie& operator=(Movie&&) noexcept;

        // Bounds in the shape's own pixels (including strokes), or nullopt if unknown.
        std::optional<Rect> Bounds(int shape, float ratio = 0) const;

        // Bitmap character IDs referenced by the shape's fills.
        std::vector<int> BitmapsOf(int shape) const;

        // Solid fills and strokes as vector outlines; gradient and bitmap fills are skipped.
        std::vector<Outline> Outlines(int shape, const Matrix& toPixels, const ColorTransform& color, float ratio = 0) const;

        struct Shape;
        struct Morph;

    private:
        friend class Canvas;

        const Shape* Find(int shape, float ratio, Shape& scratch) const;

        std::map<int, Shape> shapes_;
        std::map<int, Morph> morphs_;
    };

    class Canvas {
    public:
        // `added` sums what is drawn, as clips of the "add" blend do, and has the light's strength for its alpha.
        Canvas(unsigned width, unsigned height, bool added = false);

        void Draw(const Movie& movie, int shape, const Matrix& toPixels, const ColorTransform& color, const std::map<int, Bitmap>& bitmaps, float ratio = 0);

        // Straight RGBA8, top to bottom.
        std::vector<std::uint8_t> Rgba() const;

    private:
        unsigned width_ = 0;
        unsigned height_ = 0;
        bool added_ = false;
        std::vector<float> premultiplied_;
    };

} // namespace MatchLedger::SwfShapes
