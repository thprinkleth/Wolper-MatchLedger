#include "Hud/MatchLedgerSwfShapes.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace MatchLedger::SwfShapes {
    namespace {

        using SwfBits::Bits;
        using SwfBits::Twips;
        using Color = std::array<float, 4>;

        struct Point {
            float x = 0;
            float y = 0;
        };

        Point Apply(const Matrix& m, Point p) {
            return {m.a * p.x + m.c * p.y + m.tx, m.b * p.x + m.d * p.y + m.ty};
        }

        std::optional<Matrix> Inverse(const Matrix& m) {
            const float det = m.a * m.d - m.b * m.c;
            if (std::abs(det) < 1e-12f) return std::nullopt;

            Matrix inverse{m.d / det, -m.b / det, -m.c / det, m.a / det, 0, 0};
            inverse.tx = -(inverse.a * m.tx + inverse.c * m.ty);
            inverse.ty = -(inverse.b * m.tx + inverse.d * m.ty);
            return inverse;
        }

    } // namespace

    struct Movie::Shape {
        struct Fill {
            enum class Kind : std::uint8_t {
                None,
                Solid,
                Linear,
                Radial,
                Bitmap
            };

            Kind kind = Kind::None;
            Color color{};
            // Gradients map [-1, 1] square to shape pixels; bitmaps map bitmap pixels to shape pixels.
            Matrix matrix;
            std::vector<std::pair<float, Color>> stops;
            int bitmap = 0;
            bool smooth = true;
        };

        struct Line {
            float width = 0;
            Color color{};
            bool roundStart = true;
            bool roundEnd = true;
            bool squareStart = false;
            bool squareEnd = false;
        };

        struct Styles {
            std::vector<Fill> fills;
            std::vector<Line> lines;
        };

        struct Edge {
            bool curve = false;
            Point control;
            Point to;
        };

        struct Path {
            std::size_t styles = 0;
            std::uint32_t fill0 = 0;
            std::uint32_t fill1 = 0;
            std::uint32_t line = 0;
            Point from;
            std::vector<Edge> edges;
        };

        Rect bounds;
        std::vector<Styles> styles;
        std::vector<Path> paths;
    };

    struct Movie::Morph {
        Shape start;
        Shape end;
    };

    namespace {

        using Shape = Movie::Shape;

        constexpr unsigned DefineShape = 2;
        constexpr unsigned DefineShape2 = 22;
        constexpr unsigned DefineShape3 = 32;
        constexpr unsigned DefineSprite = 39;
        constexpr unsigned DefineMorphShape = 46;
        constexpr unsigned PlaceObject3 = 70;
        constexpr unsigned DefineShape4 = 83;
        constexpr unsigned DefineMorphShape2 = 84;

        // SWF gradients fill the [-16384, 16384] twip square.
        Matrix GradientMatrix(const Matrix& m) {
            constexpr float GradientHalf = 16384.0f;
            constexpr float Scale = GradientHalf / Twips;
            return {m.a * Scale, m.b * Scale, m.c * Scale, m.d * Scale, m.tx / Twips, m.ty / Twips};
        }

        Matrix BitmapMatrix(const Matrix& m) {
            return {m.a / Twips, m.b / Twips, m.c / Twips, m.d / Twips, m.tx / Twips, m.ty / Twips};
        }

        std::size_t ReadStyleCount(Bits& bits, bool allowExtended) {
            std::size_t count = bits.U8();
            if (count == 0xFF && allowExtended) count = bits.U16();
            return count;
        }

        std::pair<Shape::Fill, Shape::Fill> ReadFillPair(Bits& bits, bool morph, bool alpha) {
            Shape::Fill start;
            Shape::Fill end;
            const std::uint8_t type = bits.U8();

            if (type == 0x00) {
                start.kind = end.kind = Shape::Fill::Kind::Solid;
                start.color = bits.ReadColor(alpha);
                if (morph) end.color = bits.ReadColor(true);
            } else if (type == 0x10 || type == 0x12 || type == 0x13) {
                start.kind = end.kind = type == 0x10 ? Shape::Fill::Kind::Linear : Shape::Fill::Kind::Radial;
                start.matrix = GradientMatrix(bits.ReadMatrix());
                if (morph) end.matrix = GradientMatrix(bits.ReadMatrix());

                const unsigned count = bits.U8() & 0x0Fu;
                for (unsigned stop = 0; stop < count; ++stop) {
                    const float startRatio = bits.U8() / 255.0f;
                    start.stops.emplace_back(startRatio, bits.ReadColor(alpha));
                    if (morph) {
                        const float endRatio = bits.U8() / 255.0f;
                        end.stops.emplace_back(endRatio, bits.ReadColor(true));
                    }
                }
                if (type == 0x13) {
                    bits.U16();
                    if (morph) bits.U16();
                }
            } else if (type >= 0x40 && type <= 0x43) {
                constexpr int NoBitmap = 0xFFFF;
                start.bitmap = end.bitmap = bits.U16();
                start.matrix = BitmapMatrix(bits.ReadMatrix());
                if (morph) end.matrix = BitmapMatrix(bits.ReadMatrix());
                start.smooth = end.smooth = type <= 0x41;
                start.kind = end.kind = start.bitmap == NoBitmap ? Shape::Fill::Kind::None : Shape::Fill::Kind::Bitmap;
            } else {
                bits.Fail();
            }

            return {std::move(start), std::move(end)};
        }

        Shape::Fill ReadFill(Bits& bits, unsigned tag) {
            return ReadFillPair(bits, false, tag >= DefineShape3).first;
        }

        std::vector<Shape::Fill> ReadFills(Bits& bits, unsigned tag) {
            const std::size_t count = ReadStyleCount(bits, tag != DefineShape);
            std::vector<Shape::Fill> fills;
            for (std::size_t index = 0; index < count && bits.Ok(); ++index) {
                fills.push_back(ReadFill(bits, tag));
            }
            return fills;
        }

        void ReadCaps(Bits& bits, Shape::Line& line, bool& hasFill) {
            constexpr unsigned Round = 0;
            constexpr unsigned Square = 2;
            constexpr unsigned Miter = 2;

            bits.Align();
            const unsigned start = bits.Unsigned(2);
            const unsigned join = bits.Unsigned(2);
            hasFill = bits.Unsigned(1) != 0;
            bits.Skip(3 + 5 + 1);
            const unsigned end = bits.Unsigned(2);
            if (join == Miter) bits.U16();

            line.roundStart = start == Round;
            line.roundEnd = end == Round;
            line.squareStart = start == Square;
            line.squareEnd = end == Square;
        }

        Color LineColorOf(const Shape::Fill& fill) {
            if (fill.kind == Shape::Fill::Kind::Solid) return fill.color;
            return fill.stops.empty() ? Color{} : fill.stops.front().second;
        }

        std::vector<Shape::Line> ReadLines(Bits& bits, unsigned tag) {
            const std::size_t count = ReadStyleCount(bits, tag != DefineShape);
            std::vector<Shape::Line> lines;
            for (std::size_t index = 0; index < count && bits.Ok(); ++index) {
                Shape::Line line;
                line.width = bits.U16() / Twips;
                if (tag == DefineShape4) {
                    bool hasFill = false;
                    ReadCaps(bits, line, hasFill);
                    line.color = hasFill ? LineColorOf(ReadFill(bits, tag)) : bits.ReadColor(true);
                } else {
                    line.color = bits.ReadColor(tag >= DefineShape3);
                }
                lines.push_back(line);
            }
            return lines;
        }

        void ReadMorphStyles(Bits& bits, unsigned tag, Shape::Styles& start, Shape::Styles& end) {
            const std::size_t fillCount = ReadStyleCount(bits, true);
            for (std::size_t index = 0; index < fillCount && bits.Ok(); ++index) {
                auto [from, to] = ReadFillPair(bits, true, true);
                start.fills.push_back(std::move(from));
                end.fills.push_back(std::move(to));
            }

            const std::size_t lineCount = ReadStyleCount(bits, true);
            for (std::size_t index = 0; index < lineCount && bits.Ok(); ++index) {
                Shape::Line from;
                Shape::Line to;
                from.width = bits.U16() / Twips;
                to.width = bits.U16() / Twips;

                bool hasFill = false;
                if (tag == DefineMorphShape2) ReadCaps(bits, from, hasFill);
                if (hasFill) {
                    const auto [fromFill, toFill] = ReadFillPair(bits, true, true);
                    from.color = LineColorOf(fromFill);
                    to.color = LineColorOf(toFill);
                } else {
                    from.color = bits.ReadColor(true);
                    to.color = bits.ReadColor(true);
                }

                to.roundStart = from.roundStart;
                to.roundEnd = from.roundEnd;
                to.squareStart = from.squareStart;
                to.squareEnd = from.squareEnd;
                start.lines.push_back(from);
                end.lines.push_back(to);
            }
        }

        struct Record {
            bool style = false;
            bool moves = false;
            bool newStyles = false;
            bool setFill0 = false;
            bool setFill1 = false;
            bool setLine = false;
            std::uint32_t fill0 = 0;
            std::uint32_t fill1 = 0;
            std::uint32_t line = 0;
            bool curve = false;
            Point control;
            Point to;
        };

        std::vector<Record> ReadRecords(Bits& bits, unsigned tag, std::vector<Shape::Styles>* styles) {
            std::vector<Record> records;
            bits.Align();
            unsigned fillBits = bits.Unsigned(4);
            unsigned lineBits = bits.Unsigned(4);
            Point pen;

            while (bits.Ok()) {
                const SwfBits::ShapeRecord raw = SwfBits::ReadShapeRecord(bits, fillBits, lineBits);
                if (raw.kind == SwfBits::ShapeRecord::Kind::End) break;

                Record record;
                if (raw.kind == SwfBits::ShapeRecord::Kind::StyleChange) {
                    record.style = true;
                    record.moves = raw.move;
                    record.setFill0 = raw.setFill0;
                    record.setFill1 = raw.setFill1;
                    record.setLine = raw.setLine;
                    record.fill0 = raw.fill0;
                    record.fill1 = raw.fill1;
                    record.line = raw.line;
                    if (raw.move) {
                        pen.x = static_cast<float>(raw.dx) / Twips;
                        pen.y = static_cast<float>(raw.dy) / Twips;
                    }
                    if (raw.newStyles) {
                        if (!styles) {
                            bits.Fail();
                            break;
                        }
                        styles->push_back({ReadFills(bits, tag), ReadLines(bits, tag)});
                        bits.Align();
                        fillBits = bits.Unsigned(4);
                        lineBits = bits.Unsigned(4);
                        record.newStyles = true;
                    }
                } else if (raw.kind == SwfBits::ShapeRecord::Kind::StraightEdge) {
                    pen.x += static_cast<float>(raw.dx) / Twips;
                    pen.y += static_cast<float>(raw.dy) / Twips;
                } else {
                    record.curve = true;
                    record.control.x = pen.x + static_cast<float>(raw.controlDx) / Twips;
                    record.control.y = pen.y + static_cast<float>(raw.controlDy) / Twips;
                    pen.x = record.control.x + static_cast<float>(raw.dx) / Twips;
                    pen.y = record.control.y + static_cast<float>(raw.dy) / Twips;
                }
                record.to = pen;
                records.push_back(record);
            }
            return records;
        }

        void AddPaths(const std::vector<Record>& records, Shape& shape) {
            std::size_t set = 0;
            std::uint32_t fill0 = 0;
            std::uint32_t fill1 = 0;
            std::uint32_t line = 0;
            Point pen;
            Shape::Path* path = nullptr;

            for (const Record& record : records) {
                if (!record.style) {
                    if (!path) {
                        shape.paths.push_back({set, 0, 0, 0, pen, {}});
                        path = &shape.paths.back();
                    }
                    path->edges.push_back({record.curve, record.control, record.to});
                    pen = record.to;
                    continue;
                }

                if (record.moves) pen = record.to;
                if (record.setFill0) fill0 = record.fill0;
                if (record.setFill1) fill1 = record.fill1;
                if (record.setLine) line = record.line;
                // Styles named by this record already index the new style set; unnamed styles reset to 0.
                if (record.newStyles) {
                    ++set;
                    if (!record.setFill0) fill0 = 0;
                    if (!record.setFill1) fill1 = 0;
                    if (!record.setLine) line = 0;
                }
                shape.paths.push_back({set, fill0, fill1, line, pen, {}});
                path = &shape.paths.back();
            }
        }

        // Pairs start and end morph edges 1:1; a straight edge paired with a curve promotes to a quadratic curve.
        bool AddMorphPaths(const std::vector<Record>& start, const std::vector<Record>& end, Shape& from, Shape& to) {
            std::uint32_t fill0 = 0;
            std::uint32_t fill1 = 0;
            std::uint32_t line = 0;
            Point startPen;
            Point endPen;
            std::size_t next = 0;

            const auto open = [&] {
                from.paths.push_back({0, fill0, fill1, line, startPen, {}});
                to.paths.push_back({0, fill0, fill1, line, endPen, {}});
            };

            for (const Record& record : start) {
                if (record.style) {
                    if (record.moves) {
                        startPen = record.to;
                        while (next < end.size() && end[next].style && !end[next].moves) {
                            ++next;
                        }
                        if (next < end.size() && end[next].style) endPen = end[next++].to;
                    }
                    if (record.setFill0) fill0 = record.fill0;
                    if (record.setFill1) fill1 = record.fill1;
                    if (record.setLine) line = record.line;
                    open();
                    continue;
                }

                while (next < end.size() && end[next].style) {
                    if (end[next].moves) endPen = end[next].to;
                    ++next;
                }
                if (next >= end.size()) return false;

                const Record& other = end[next++];
                if (from.paths.empty()) open();

                Shape::Edge a{record.curve, record.control, record.to};
                Shape::Edge b{other.curve, other.control, other.to};
                if (a.curve != b.curve) {
                    Shape::Edge& straight = a.curve ? b : a;
                    const Point pen = a.curve ? endPen : startPen;
                    straight.curve = true;
                    straight.control = {(pen.x + straight.to.x) * 0.5f, (pen.y + straight.to.y) * 0.5f};
                }
                from.paths.back().edges.push_back(a);
                to.paths.back().edges.push_back(b);
                startPen = record.to;
                endPen = other.to;
            }
            return true;
        }

        std::optional<std::pair<int, Shape>> ReadShape(std::span<const std::uint8_t> body, unsigned tag) {
            Bits bits(body);
            const int id = bits.U16();
            Shape shape;
            shape.bounds = bits.ReadRect();
            if (tag == DefineShape4) {
                bits.ReadRect();
                bits.U8();
            }
            shape.styles.push_back({ReadFills(bits, tag), ReadLines(bits, tag)});
            const auto records = ReadRecords(bits, tag, &shape.styles);
            if (!bits.Ok()) return std::nullopt;
            AddPaths(records, shape);
            return std::pair{id, std::move(shape)};
        }

        std::optional<std::pair<int, Movie::Morph>> ReadMorph(std::span<const std::uint8_t> body, unsigned tag) {
            Bits bits(body);
            const int id = bits.U16();
            Movie::Morph morph;
            morph.start.bounds = bits.ReadRect();
            morph.end.bounds = bits.ReadRect();
            if (tag == DefineMorphShape2) {
                bits.ReadRect();
                bits.ReadRect();
                bits.U8();
            }

            const std::uint32_t offset = bits.U32();
            const std::size_t endEdges = bits.At() + offset;

            Shape::Styles startStyles;
            Shape::Styles endStyles;
            ReadMorphStyles(bits, tag, startStyles, endStyles);
            morph.start.styles.push_back(std::move(startStyles));
            morph.end.styles.push_back(std::move(endStyles));

            const auto start = ReadRecords(bits, tag, nullptr);
            Bits endBits(body, endEdges);
            const auto end = ReadRecords(endBits, tag, nullptr);
            if (!bits.Ok() || !endBits.Ok() || !AddMorphPaths(start, end, morph.start, morph.end)) return std::nullopt;
            return std::pair{id, std::move(morph)};
        }

        std::vector<Point> Flatten(const Shape::Path& path, const Matrix& toPixels) {
            std::vector<Point> points{Apply(toPixels, path.from)};
            for (const auto& edge : path.edges) {
                const Point to = Apply(toPixels, edge.to);
                if (!edge.curve) {
                    points.push_back(to);
                    continue;
                }
                const Point from = points.back();
                const Point control = Apply(toPixels, edge.control);
                const float length = std::hypot(control.x - from.x, control.y - from.y) + std::hypot(to.x - control.x, to.y - control.y);
                const int steps = std::clamp(static_cast<int>(length / 3) + 1, 1, 128);
                for (int step = 1; step <= steps; ++step) {
                    const float t = static_cast<float>(step) / static_cast<float>(steps);
                    const float u = 1.0f - t;
                    points.push_back({u * u * from.x + 2 * u * t * control.x + t * t * to.x, u * u * from.y + 2 * u * t * control.y + t * t * to.y});
                }
            }
            return points;
        }

        struct PreparedShape {
            float lineScale = 1.0f;
            std::vector<std::vector<Point>> paths;
        };

        PreparedShape PrepareShape(const Shape& shape, const Matrix& toPixels) {
            PreparedShape prepared;
            prepared.lineScale = std::sqrt(std::abs(toPixels.a * toPixels.d - toPixels.b * toPixels.c));
            prepared.paths.reserve(shape.paths.size());
            for (const auto& path : shape.paths) {
                prepared.paths.push_back(Flatten(path, toPixels));
            }
            return prepared;
        }

        struct Segment {
            Point from;
            Point to;
        };

        // Per-pixel analytic horizontal coverage across 4 vertical sub-rows.
        struct Coverage {
            int left = 0;
            int top = 0;
            int width = 0;
            int height = 0;
            std::vector<float> share;
        };

        Coverage Cover(std::vector<Segment> segments, unsigned canvasWidth, unsigned canvasHeight, bool nonZero) {
            constexpr int Rows = 4;
            Coverage cover;
            if (segments.empty()) return cover;

            float minX = segments[0].from.x;
            float maxX = minX;
            float minY = segments[0].from.y;
            float maxY = minY;
            for (const auto& segment : segments) {
                for (const Point& p : {segment.from, segment.to}) {
                    minX = (std::min)(minX, p.x);
                    maxX = (std::max)(maxX, p.x);
                    minY = (std::min)(minY, p.y);
                    maxY = (std::max)(maxY, p.y);
                }
            }

            cover.left = std::clamp(static_cast<int>(std::floor(minX)), 0, static_cast<int>(canvasWidth));
            cover.top = std::clamp(static_cast<int>(std::floor(minY)), 0, static_cast<int>(canvasHeight));
            cover.width = std::clamp(static_cast<int>(std::ceil(maxX)) + 1, 0, static_cast<int>(canvasWidth)) - cover.left;
            cover.height = std::clamp(static_cast<int>(std::ceil(maxY)) + 1, 0, static_cast<int>(canvasHeight)) - cover.top;
            if (cover.width <= 0 || cover.height <= 0) return {};

            cover.share.assign(static_cast<std::size_t>(cover.width) * static_cast<std::size_t>(cover.height), 0.0f);
            std::erase_if(segments, [](const Segment& s) { return s.from.y == s.to.y; });
            std::sort(segments.begin(), segments.end(), [](const Segment& a, const Segment& b) { return (std::min)(a.from.y, a.to.y) < (std::min)(b.from.y, b.to.y); });

            std::vector<const Segment*> active;
            std::vector<std::pair<float, int>> crossings;
            std::size_t next = 0;

            const auto span = [&](float* row, float from, float to, float weight) {
                from = std::clamp(from - static_cast<float>(cover.left), 0.0f, static_cast<float>(cover.width));
                to = std::clamp(to - static_cast<float>(cover.left), 0.0f, static_cast<float>(cover.width));
                if (to <= from) return;

                const int first = static_cast<int>(from);
                const int last = static_cast<int>(to);
                if (first == last) {
                    row[first] += (to - from) * weight;
                    return;
                }
                row[first] += (static_cast<float>(first + 1) - from) * weight;
                for (int x = first + 1; x < last; ++x) {
                    row[x] += weight;
                }
                if (last < cover.width) row[last] += (to - static_cast<float>(last)) * weight;
            };

            for (int y = 0; y < cover.height; ++y) {
                float* row = cover.share.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(cover.width);
                for (int sample = 0; sample < Rows; ++sample) {
                    const float sy = static_cast<float>(cover.top + y) + (static_cast<float>(sample) + 0.5f) / Rows;
                    while (next < segments.size() && (std::min)(segments[next].from.y, segments[next].to.y) <= sy) {
                        active.push_back(&segments[next++]);
                    }
                    std::erase_if(active, [sy](const Segment* s) { return (std::max)(s->from.y, s->to.y) <= sy; });

                    crossings.clear();
                    for (const Segment* s : active) {
                        if ((std::min)(s->from.y, s->to.y) > sy) continue;
                        const float t = (sy - s->from.y) / (s->to.y - s->from.y);
                        crossings.emplace_back(s->from.x + t * (s->to.x - s->from.x), s->to.y > s->from.y ? 1 : -1);
                    }
                    std::sort(crossings.begin(), crossings.end());

                    int winding = 0;
                    float start = 0;
                    for (const auto& [x, direction] : crossings) {
                        const bool wasIn = nonZero ? winding != 0 : (winding & 1) != 0;
                        winding += nonZero ? direction : 1;
                        const bool isIn = nonZero ? winding != 0 : (winding & 1) != 0;
                        if (!wasIn && isIn) start = x;
                        if (wasIn && !isIn) span(row, start, x, 1.0f / Rows);
                    }
                }
            }
            return cover;
        }

        // Wound consistently with stroke quads so non-zero winding unions joins and caps.
        void AddDisc(std::vector<Segment>& out, Point middle, float radius) {
            constexpr int Sides = 16;
            Point previous{middle.x + radius, middle.y};
            for (int side = 1; side <= Sides; ++side) {
                const float angle = -6.2831853f * static_cast<float>(side) / Sides;
                const Point point{middle.x + radius * std::cos(angle), middle.y + radius * std::sin(angle)};
                out.push_back({previous, point});
                previous = point;
            }
        }

        void AddStroke(std::vector<Segment>& out, const std::vector<Point>& points, float halfWidth, const Shape::Line& line) {
            if (points.size() < 2) return;

            for (std::size_t index = 0; index + 1 < points.size(); ++index) {
                Point from = points[index];
                Point to = points[index + 1];
                const float dx = to.x - from.x;
                const float dy = to.y - from.y;
                const float length = std::hypot(dx, dy);
                if (length <= 0) continue;

                const float ux = dx / length;
                const float uy = dy / length;
                if (index == 0 && line.squareStart) from = {from.x - ux * halfWidth, from.y - uy * halfWidth};
                if (index + 2 == points.size() && line.squareEnd) to = {to.x + ux * halfWidth, to.y + uy * halfWidth};

                const Point normal{-uy * halfWidth, ux * halfWidth};
                const std::array<Point, 4> corners{{{from.x + normal.x, from.y + normal.y}, {to.x + normal.x, to.y + normal.y}, {to.x - normal.x, to.y - normal.y}, {from.x - normal.x, from.y - normal.y}}};
                for (std::size_t corner = 0; corner < 4; ++corner) {
                    out.push_back({corners[corner], corners[(corner + 1) % 4]});
                }
            }
            for (std::size_t index = 1; index + 1 < points.size(); ++index) {
                AddDisc(out, points[index], halfWidth);
            }
            if (line.roundStart) AddDisc(out, points.front(), halfWidth);
            if (line.roundEnd) AddDisc(out, points.back(), halfWidth);
        }

        Color Transformed(Color color, const ColorTransform& transform) {
            for (std::size_t channel = 0; channel < 4; ++channel) {
                color[channel] = std::clamp(color[channel] * transform.mul[channel] + transform.add[channel], 0.0f, 1.0f);
            }
            return color;
        }

        Color GradientAt(const Shape::Fill& fill, float t) {
            if (fill.stops.empty()) return {};
            t = std::clamp(t, 0.0f, 1.0f);
            if (t <= fill.stops.front().first) return fill.stops.front().second;

            for (std::size_t index = 1; index < fill.stops.size(); ++index) {
                const auto& [ratio, color] = fill.stops[index];
                if (t > ratio) continue;

                const auto& [previousRatio, previous] = fill.stops[index - 1];
                const float share = ratio > previousRatio ? (t - previousRatio) / (ratio - previousRatio) : 1.0f;
                Color mixed{};
                for (std::size_t channel = 0; channel < 4; ++channel) {
                    mixed[channel] = previous[channel] + (color[channel] - previous[channel]) * share;
                }
                return mixed;
            }
            return fill.stops.back().second;
        }

        // Clamped premultiplied bitmap lookup.
        Color BitmapAt(const Bitmap& bitmap, float x, float y, bool smooth) {
            const auto texel = [&bitmap](int tx, int ty) {
                tx = std::clamp(tx, 0, static_cast<int>(bitmap.width) - 1);
                ty = std::clamp(ty, 0, static_cast<int>(bitmap.height) - 1);
                const std::uint8_t* p = bitmap.pixels.data() + (static_cast<std::size_t>(ty) * bitmap.width + static_cast<std::size_t>(tx)) * 4;
                const float alpha = p[3] / 255.0f;
                return Color{p[0] / 255.0f * alpha, p[1] / 255.0f * alpha, p[2] / 255.0f * alpha, alpha};
            };

            x = x * static_cast<float>(bitmap.width) / bitmap.declaredWidth;
            y = y * static_cast<float>(bitmap.height) / bitmap.declaredHeight;
            if (!smooth) return texel(static_cast<int>(std::floor(x)), static_cast<int>(std::floor(y)));

            const float fx = x - 0.5f;
            const float fy = y - 0.5f;
            const int x0 = static_cast<int>(std::floor(fx));
            const int y0 = static_cast<int>(std::floor(fy));
            const float sx = fx - static_cast<float>(x0);
            const float sy = fy - static_cast<float>(y0);
            const Color a = texel(x0, y0);
            const Color b = texel(x0 + 1, y0);
            const Color c = texel(x0, y0 + 1);
            const Color d = texel(x0 + 1, y0 + 1);

            Color mixed{};
            for (std::size_t channel = 0; channel < 4; ++channel) {
                mixed[channel] = (a[channel] * (1.0f - sx) + b[channel] * sx) * (1.0f - sy) + (c[channel] * (1.0f - sx) + d[channel] * sx) * sy;
            }
            return mixed;
        }

        bool Identity(const ColorTransform& transform) {
            return transform.mul == Color{1, 1, 1, 1} && transform.add == Color{0, 0, 0, 0};
        }

        float Mix(float from, float to, float t) {
            return from + (to - from) * t;
        }

        Point Mix(Point from, Point to, float t) {
            return {Mix(from.x, to.x, t), Mix(from.y, to.y, t)};
        }

        Color Mix(const Color& from, const Color& to, float t) {
            Color mixed{};
            for (std::size_t channel = 0; channel < 4; ++channel) {
                mixed[channel] = Mix(from[channel], to[channel], t);
            }
            return mixed;
        }

        Matrix Mix(const Matrix& from, const Matrix& to, float t) {
            return {Mix(from.a, to.a, t), Mix(from.b, to.b, t), Mix(from.c, to.c, t), Mix(from.d, to.d, t), Mix(from.tx, to.tx, t), Mix(from.ty, to.ty, t)};
        }

        Shape Between(const Movie::Morph& morph, float t) {
            Shape shape = morph.start;
            const Shape& end = morph.end;
            shape.bounds = {Mix(shape.bounds.minX, end.bounds.minX, t), Mix(shape.bounds.minY, end.bounds.minY, t), Mix(shape.bounds.maxX, end.bounds.maxX, t), Mix(shape.bounds.maxY, end.bounds.maxY, t)};

            for (std::size_t set = 0; set < shape.styles.size() && set < end.styles.size(); ++set) {
                auto& fills = shape.styles[set].fills;
                for (std::size_t index = 0; index < fills.size() && index < end.styles[set].fills.size(); ++index) {
                    Shape::Fill& fill = fills[index];
                    const Shape::Fill& other = end.styles[set].fills[index];
                    fill.color = Mix(fill.color, other.color, t);
                    fill.matrix = Mix(fill.matrix, other.matrix, t);
                    for (std::size_t stop = 0; stop < fill.stops.size() && stop < other.stops.size(); ++stop) {
                        fill.stops[stop] = {Mix(fill.stops[stop].first, other.stops[stop].first, t), Mix(fill.stops[stop].second, other.stops[stop].second, t)};
                    }
                }
                auto& lines = shape.styles[set].lines;
                for (std::size_t index = 0; index < lines.size() && index < end.styles[set].lines.size(); ++index) {
                    lines[index].width = Mix(lines[index].width, end.styles[set].lines[index].width, t);
                    lines[index].color = Mix(lines[index].color, end.styles[set].lines[index].color, t);
                }
            }

            for (std::size_t index = 0; index < shape.paths.size() && index < end.paths.size(); ++index) {
                Shape::Path& path = shape.paths[index];
                const Shape::Path& other = end.paths[index];
                path.from = Mix(path.from, other.from, t);
                for (std::size_t edge = 0; edge < path.edges.size() && edge < other.edges.size(); ++edge) {
                    path.edges[edge].control = Mix(path.edges[edge].control, other.edges[edge].control, t);
                    path.edges[edge].to = Mix(path.edges[edge].to, other.edges[edge].to, t);
                }
            }
            return shape;
        }

        std::vector<std::vector<Point>> JoinRuns(std::vector<std::vector<Point>> runs) {
            constexpr float Touching = 0.05f;
            const auto same = [](Point a, Point b) { return std::abs(a.x - b.x) <= Touching && std::abs(a.y - b.y) <= Touching; };

            std::vector<std::vector<Point>> outlines;
            std::vector<bool> used(runs.size(), false);
            for (std::size_t first = 0; first < runs.size(); ++first) {
                if (used[first] || runs[first].size() < 2) continue;
                used[first] = true;
                std::vector<Point> outline = std::move(runs[first]);
                while (!same(outline.front(), outline.back())) {
                    bool joined = false;
                    for (std::size_t other = 0; other < runs.size() && !joined; ++other) {
                        if (used[other] || runs[other].size() < 2) continue;
                        auto& run = runs[other];
                        if (same(run.back(), outline.back())) std::reverse(run.begin(), run.end());
                        if (!same(run.front(), outline.back())) continue;
                        outline.insert(outline.end(), run.begin() + 1, run.end());
                        used[other] = joined = true;
                    }
                    if (!joined) break;
                }
                outlines.push_back(std::move(outline));
            }
            return outlines;
        }

        // The blend and the filters of a PlaceObject3, up to the first filter that is neither a glow nor a drop shadow.
        Look ReadLook(std::span<const std::uint8_t> body) {
            enum : unsigned {
                HasCharacter = 0x2,
                HasMatrix = 0x4,
                HasColor = 0x8,
                HasRatio = 0x10,
                HasName = 0x20,
                HasClipDepth = 0x40,
                HasFilters = 0x100,
                HasBlend = 0x200,
                HasClassName = 0x800
            };

            constexpr std::uint8_t AddBlend = 8;
            Bits bits(body);
            const unsigned has = bits.U16();
            const auto skipName = [&bits] {
                while (bits.U8() != 0) {
                }
            };
            const auto fixed = [&bits] { return static_cast<float>(static_cast<std::int32_t>(bits.U32())) / 65536.0f; };

            bits.U16(); // Depth.
            if (has & HasClassName) skipName();
            if (has & HasCharacter) bits.U16();
            if (has & HasMatrix) bits.ReadMatrix();
            if (has & HasColor) {
                const unsigned terms = bits.Unsigned(1) + bits.Unsigned(1);
                bits.Skip(bits.Unsigned(4) * 4 * terms);
                bits.Align();
            }
            if (has & HasRatio) bits.U16();
            if (has & HasName) skipName();
            if (has & HasClipDepth) bits.U16();

            Look look;
            if (has & HasFilters) {
                for (std::uint8_t left = bits.U8(); left > 0; --left) {
                    constexpr std::uint8_t DropShadow = 0, PlainGlow = 2;
                    const std::uint8_t kind = bits.U8();
                    if (kind != DropShadow && kind != PlainGlow) return look;

                    Glow glow;
                    glow.color = bits.ReadColor(true);
                    glow.blurX = fixed();
                    glow.blurY = fixed();
                    if (kind == DropShadow) {
                        const float angle = fixed();
                        const float distance = fixed();
                        glow.right = std::cos(angle) * distance;
                        glow.down = std::sin(angle) * distance;
                    }
                    glow.strength = static_cast<float>(bits.U16()) / 256.0f;
                    bits.U8(); // Inner, knockout and passes.
                    if (bits.Failed()) return look;
                    look.glows.push_back(glow);
                }
            }
            look.added = (has & HasBlend) && bits.U8() == AddBlend;
            return look;
        }

    } // namespace

    ColorTransform ColorTransform::operator*(const ColorTransform& inner) const {
        ColorTransform combined;
        for (std::size_t channel = 0; channel < 4; ++channel) {
            combined.mul[channel] = inner.mul[channel] * mul[channel];
            combined.add[channel] = inner.add[channel] * mul[channel] + add[channel];
        }
        return combined;
    }

    Movie::Movie(std::span<const std::uint8_t> bytes) {
        for (const SwfBits::Tag& tag : SwfBits::TagsOf(bytes)) {
            if (tag.code == DefineShape || tag.code == DefineShape2 || tag.code == DefineShape3 || tag.code == DefineShape4) {
                if (auto shape = ReadShape(tag.body, tag.code)) shapes_.insert_or_assign(shape->first, std::move(shape->second));
            } else if (tag.code == DefineMorphShape || tag.code == DefineMorphShape2) {
                if (auto morph = ReadMorph(tag.body, tag.code)) morphs_.insert_or_assign(morph->first, std::move(morph->second));
            } else if (tag.code == DefineSprite) {
                constexpr std::size_t HeaderSize = 4; // Its number and its frames'.
                const int sprite = Bits(tag.body).U16();
                int number = 0;
                for (const SwfBits::Tag& placed : SwfBits::TagsFrom(tag.body, HeaderSize)) {
                    if (placed.code == PlaceObject3) {
                        if (Look look = ReadLook(placed.body); look.added || !look.glows.empty()) looks_.emplace(std::pair{sprite, number}, std::move(look));
                    }
                    ++number;
                }
            }
        }
    }

    Movie::~Movie() = default;
    Movie::Movie(Movie&&) noexcept = default;
    Movie& Movie::operator=(Movie&&) noexcept = default;

    const Movie::Shape* Movie::Find(int shape, float ratio, Shape& scratch) const {
        if (const auto found = shapes_.find(shape); found != shapes_.end()) return &found->second;
        const auto morph = morphs_.find(shape);
        if (morph == morphs_.end()) return nullptr;
        scratch = Between(morph->second, std::clamp(ratio, 0.0f, 1.0f));
        return &scratch;
    }

    const Look* Movie::LookOf(int sprite, int tag) const {
        const auto found = looks_.find({sprite, tag});
        return found == looks_.end() ? nullptr : &found->second;
    }

    std::optional<Rect> Movie::Bounds(int shape, float ratio) const {
        Shape scratch;
        const Shape* found = Find(shape, ratio, scratch);
        if (!found) return std::nullopt;
        return found->bounds;
    }

    std::vector<int> Movie::BitmapsOf(int shape) const {
        std::vector<int> bitmaps;
        Shape scratch;
        const Shape* found = Find(shape, 0, scratch);
        if (!found) return bitmaps;

        for (const auto& styles : found->styles) {
            for (const auto& fill : styles.fills) {
                if (fill.kind == Shape::Fill::Kind::Bitmap) bitmaps.push_back(fill.bitmap);
            }
        }
        return bitmaps;
    }

    std::vector<Outline> Movie::Outlines(int id, const Matrix& toPixels, const ColorTransform& color, float ratio) const {
        std::vector<Outline> outlines;
        Shape scratch;
        const Shape* shape = Find(id, ratio, scratch);
        if (!shape) return outlines;

        const PreparedShape prepared = PrepareShape(*shape, toPixels);
        const auto add = [&outlines](const Color& straight, float width, const std::vector<Point>& points) {
            constexpr float Touching = 0.05f;
            const bool touching = points.size() > 2 && std::abs(points.front().x - points.back().x) <= Touching && std::abs(points.front().y - points.back().y) <= Touching;
            Outline outline{straight, width, width == 0 || touching, {}};
            outline.points.reserve(points.size());
            for (const Point& point : points) {
                outline.points.push_back({point.x, point.y});
            }
            if (touching) outline.points.pop_back();
            outlines.push_back(std::move(outline));
        };

        for (std::size_t set = 0; set < shape->styles.size(); ++set) {
            const auto& styles = shape->styles[set];
            for (std::uint32_t fillIndex = 1; fillIndex <= styles.fills.size(); ++fillIndex) {
                const Shape::Fill& fill = styles.fills[fillIndex - 1];
                if (fill.kind != Shape::Fill::Kind::Solid) continue;

                std::vector<std::vector<Point>> runs;
                for (std::size_t index = 0; index < shape->paths.size(); ++index) {
                    const auto& path = shape->paths[index];
                    if (path.styles == set && (path.fill0 == fillIndex) != (path.fill1 == fillIndex)) {
                        runs.push_back(prepared.paths[index]);
                    }
                }
                for (const auto& joined : JoinRuns(std::move(runs))) {
                    add(Transformed(fill.color, color), 0, joined);
                }
            }

            for (std::uint32_t lineIndex = 1; lineIndex <= styles.lines.size(); ++lineIndex) {
                const Shape::Line& line = styles.lines[lineIndex - 1];
                for (std::size_t index = 0; index < shape->paths.size(); ++index) {
                    if (shape->paths[index].styles == set && shape->paths[index].line == lineIndex) {
                        add(Transformed(line.color, color), (std::max)(line.width * prepared.lineScale, 1.0f), prepared.paths[index]);
                    }
                }
            }
        }
        return outlines;
    }

    Canvas::Canvas(unsigned width, unsigned height) : width_(width), height_(height), premultiplied_(static_cast<std::size_t>(width) * height * 4, 0.0f) {}

    void Canvas::Draw(const Movie& movie, int id, const Matrix& toPixels, const ColorTransform& color, const std::map<int, Bitmap>& bitmaps, float ratio, bool added) {
        Movie::Shape scratch;
        const Movie::Shape* found = movie.Find(id, ratio, scratch);
        if (!found) return;

        const Shape& shape = *found;
        const PreparedShape prepared = PrepareShape(shape, toPixels);

        const auto paint = [&](const Coverage& cover, auto&& colorAt) {
            for (int y = 0; y < cover.height; ++y) {
                for (int x = 0; x < cover.width; ++x) {
                    const float share = (std::min)(cover.share[static_cast<std::size_t>(y) * static_cast<std::size_t>(cover.width) + static_cast<std::size_t>(x)], 1.0f);
                    if (share <= 0) continue;

                    const int px = cover.left + x;
                    const int py = cover.top + y;
                    const Color source = colorAt(static_cast<float>(px) + 0.5f, static_cast<float>(py) + 0.5f);
                    float* out = premultiplied_.data() + (static_cast<std::size_t>(py) * width_ + static_cast<std::size_t>(px)) * 4;
                    const float before = out[3];
                    const float keep = added ? 1.0f : 1.0f - source[3] * share;
                    for (std::size_t channel = 0; channel < 4; ++channel) {
                        out[channel] = source[channel] * share + out[channel] * keep;
                    }
                    if (added) out[3] = (std::max)({out[0], out[1], out[2], before});
                }
            }
        };

        const auto premultiply = [&color](Color straight) {
            straight = Transformed(straight, color);
            return Color{straight[0] * straight[3], straight[1] * straight[3], straight[2] * straight[3], straight[3]};
        };

        for (std::size_t set = 0; set < shape.styles.size(); ++set) {
            const auto& styles = shape.styles[set];
            for (std::uint32_t fillIndex = 1; fillIndex <= styles.fills.size(); ++fillIndex) {
                const Shape::Fill& fill = styles.fills[fillIndex - 1];
                if (fill.kind == Shape::Fill::Kind::None) continue;

                // Edges with the fill on both sides are interior; only boundary edges enter even-odd coverage.
                std::vector<Segment> segments;
                for (std::size_t index = 0; index < shape.paths.size(); ++index) {
                    const auto& path = shape.paths[index];
                    if (path.styles != set || (path.fill0 == fillIndex) == (path.fill1 == fillIndex)) continue;
                    const auto& points = prepared.paths[index];
                    for (std::size_t point = 0; point + 1 < points.size(); ++point) {
                        segments.push_back({points[point], points[point + 1]});
                    }
                }
                const Coverage cover = Cover(std::move(segments), width_, height_, false);
                if (cover.share.empty()) continue;

                switch (fill.kind) {
                    case Shape::Fill::Kind::Solid: {
                        const Color solid = premultiply(fill.color);
                        paint(cover, [&solid](float, float) { return solid; });
                        break;
                    }
                    case Shape::Fill::Kind::Linear:
                    case Shape::Fill::Kind::Radial: {
                        const auto inverse = Inverse(toPixels * fill.matrix);
                        if (!inverse) break;
                        const bool linear = fill.kind == Shape::Fill::Kind::Linear;
                        paint(cover, [&](float x, float y) {
                            const Point g = Apply(*inverse, {x, y});
                            return premultiply(GradientAt(fill, linear ? (g.x + 1.0f) * 0.5f : std::hypot(g.x, g.y)));
                        });
                        break;
                    }
                    case Shape::Fill::Kind::Bitmap: {
                        const auto bitmap = bitmaps.find(fill.bitmap);
                        const auto inverse = Inverse(toPixels * fill.matrix);
                        if (bitmap == bitmaps.end() || !inverse || !bitmap->second.width || !bitmap->second.height || bitmap->second.declaredWidth <= 0 || bitmap->second.declaredHeight <= 0) break;
                        const bool plain = Identity(color);
                        paint(cover, [&](float x, float y) {
                            const Point at = Apply(*inverse, {x, y});
                            const Color sample = BitmapAt(bitmap->second, at.x, at.y, fill.smooth);
                            if (plain || sample[3] <= 0) return sample;
                            return premultiply({sample[0] / sample[3], sample[1] / sample[3], sample[2] / sample[3], sample[3]});
                        });
                        break;
                    }
                    case Shape::Fill::Kind::None:
                        break;
                }
            }

            for (std::uint32_t lineIndex = 1; lineIndex <= styles.lines.size(); ++lineIndex) {
                const Shape::Line& line = styles.lines[lineIndex - 1];
                const float halfWidth = (std::max)(line.width * prepared.lineScale, 1.0f) * 0.5f;
                std::vector<Segment> segments;
                for (std::size_t index = 0; index < shape.paths.size(); ++index) {
                    if (shape.paths[index].styles == set && shape.paths[index].line == lineIndex) {
                        AddStroke(segments, prepared.paths[index], halfWidth, line);
                    }
                }
                const Coverage cover = Cover(std::move(segments), width_, height_, true);
                if (cover.share.empty()) continue;
                const Color solid = premultiply(line.color);
                paint(cover, [&solid](float, float) { return solid; });
            }
        }
    }

    void Canvas::DrawGlow(const Glow& glow, float pixelsPerUnit) {
        const int width = static_cast<int>(width_);
        const int height = static_cast<int>(height_);
        const auto indexOf = [width](int x, int y) { return static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(x); };
        const auto inside = [width, height](int x, int y) { return x >= 0 && y >= 0 && x < width && y < height; };

        std::vector<float> spread(static_cast<std::size_t>(width_) * height_);
        for (std::size_t pixel = 0; pixel < spread.size(); ++pixel) {
            spread[pixel] = premultiplied_[pixel * 4 + 3];
        }
        const auto blur = [&](int stepX, int stepY, float wide) {
            const float half = (std::max)(wide * pixelsPerUnit * 0.5f, 0.5f);
            const int reach = static_cast<int>(std::ceil(half - 0.5f));
            const std::vector<float> from = spread;
            for (int y = 0; y < height; ++y) {
                for (int x = 0; x < width; ++x) {
                    float sum = 0;
                    for (int step = -reach; step <= reach; ++step) {
                        if (!inside(x + stepX * step, y + stepY * step)) continue;
                        sum += from[indexOf(x + stepX * step, y + stepY * step)] * (std::min)(half + 0.5f - static_cast<float>(std::abs(step)), 1.0f);
                    }
                    spread[indexOf(x, y)] = sum / (2 * half);
                }
            }
        };
        blur(1, 0, glow.blurX);
        blur(0, 1, glow.blurY);

        const int right = static_cast<int>(std::lround(glow.right * pixelsPerUnit));
        const int down = static_cast<int>(std::lround(glow.down * pixelsPerUnit));
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                if (!inside(x - right, y - down)) continue;
                float* out = premultiplied_.data() + indexOf(x, y) * 4;
                const float share = (std::min)(spread[indexOf(x - right, y - down)] * glow.strength, 1.0f) * glow.color[3] * (1.0f - out[3]);
                for (std::size_t channel = 0; channel < 3; ++channel) {
                    out[channel] += glow.color[channel] * share;
                }
                out[3] += share;
            }
        }
    }

    void Canvas::DrawOver(const Canvas& other) {
        for (std::size_t pixel = 0; pixel < premultiplied_.size(); pixel += 4) {
            const float keep = 1.0f - other.premultiplied_[pixel + 3];
            for (std::size_t channel = 0; channel < 4; ++channel) {
                premultiplied_[pixel + channel] = other.premultiplied_[pixel + channel] + premultiplied_[pixel + channel] * keep;
            }
        }
    }

    std::vector<std::uint8_t> Canvas::Rgba() const {
        std::vector<std::uint8_t> out(premultiplied_.size());
        for (std::size_t pixel = 0; pixel < premultiplied_.size(); pixel += 4) {
            const float alpha = std::clamp(premultiplied_[pixel + 3], 0.0f, 1.0f);
            for (std::size_t channel = 0; channel < 3; ++channel) {
                out[pixel + channel] = static_cast<std::uint8_t>(std::lround(alpha > 0 ? std::clamp(premultiplied_[pixel + channel] / alpha, 0.0f, 1.0f) * 255.0f : 0.0f));
            }
            out[pixel + 3] = static_cast<std::uint8_t>(std::lround(alpha * 255.0f));
        }
        return out;
    }

} // namespace MatchLedger::SwfShapes
