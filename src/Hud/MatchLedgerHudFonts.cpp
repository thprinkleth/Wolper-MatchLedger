#include "Hud/MatchLedgerHudFonts.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>
#include "Assets/MatchLedgerGameFiles.h"
#include "Assets/MatchLedgerPackageObjects.h"
#include "Hud/MatchLedgerMovieArt.h"
#include "Hud/MatchLedgerSwfBits.h"
#include "Product/MatchLedgerRuntime.h"
#include "ext/imgui/imgui.h"
#include "src/Game/GamePackage.h"

namespace MatchLedger::HudFonts {
    namespace {

        using Bytes = std::vector<std::uint8_t>;

        constexpr std::size_t FaceCount = static_cast<std::size_t>(Face::Count);
        constexpr std::array<const char*, FaceCount> ExportNames{"$MontserratSemiBold", "$MontserratRegular", "$Monotserrat"};
        constexpr const char* FontPackage = "GFxFonts.upk";
        constexpr const char* FontMovie = "gfxfontlib";

        // DefineFont3 uses a 20480-unit em; TrueType caps unitsPerEm at 16384, so scale down 10:1 to 2048.
        constexpr int SwfUnitsPerEm = 20480;
        constexpr int UnitsPerEm = 2048;
        constexpr int SwfUnitsPerUnit = SwfUnitsPerEm / UnitsPerEm;

        struct Point {
            std::int16_t x = 0;
            std::int16_t y = 0;
            bool onCurve = true;
        };

        struct Glyph {
            std::vector<Point> points;
            std::vector<std::uint16_t> ends;
            std::uint16_t advance = 0;
        };

        struct Font {
            std::vector<Glyph> glyphs;
            std::vector<std::uint16_t> codes;
            int ascent = 0;
        };

        std::int16_t ToUnits(std::int32_t swf, bool flip) {
            const auto units = static_cast<std::int32_t>(std::lround(static_cast<double>(swf) / SwfUnitsPerUnit));
            return static_cast<std::int16_t>(std::clamp(flip ? -units : units, -32768, 32767));
        }

        // Reads a DefineFont3 glyph outline into TrueType Y-up contours, dropping degenerate contours.
        bool ReadShape(std::span<const std::uint8_t> data, std::size_t position, Glyph& glyph) {
            SwfBits::Bits bits(data, position);
            const unsigned fillBits = bits.Unsigned(4);
            const unsigned lineBits = bits.Unsigned(4);

            std::int32_t x = 0;
            std::int32_t y = 0;
            std::vector<Point> contour;

            const auto point = [&](std::int32_t px, std::int32_t py, bool on) { contour.push_back({ToUnits(px, false), ToUnits(py, true), on}); };
            const auto finish = [&] {
                if (contour.size() > 1 && contour.back().onCurve && contour.back().x == contour.front().x && contour.back().y == contour.front().y) {
                    contour.pop_back();
                }
                if (contour.size() >= 3) {
                    glyph.points.insert(glyph.points.end(), contour.begin(), contour.end());
                    glyph.ends.push_back(static_cast<std::uint16_t>(glyph.points.size() - 1));
                }
                contour.clear();
            };

            constexpr int MaxRecords = 1 << 16;
            for (int record = 0; record < MaxRecords && !bits.Failed(); ++record) {
                const SwfBits::ShapeRecord raw = SwfBits::ReadShapeRecord(bits, fillBits, lineBits);
                if (raw.kind == SwfBits::ShapeRecord::Kind::End) {
                    finish();
                    return !bits.Failed();
                }

                if (raw.kind == SwfBits::ShapeRecord::Kind::StyleChange) {
                    if (raw.newStyles) return false;
                    if (raw.move) {
                        finish();
                        x = raw.dx;
                        y = raw.dy;
                        point(x, y, true);
                    }
                    continue;
                }

                if (contour.empty()) point(x, y, true);
                if (raw.kind == SwfBits::ShapeRecord::Kind::StraightEdge) {
                    x += raw.dx;
                    y += raw.dy;
                    point(x, y, true);
                } else {
                    const std::int32_t controlX = x + raw.controlDx;
                    const std::int32_t controlY = y + raw.controlDy;
                    x = controlX + raw.dx;
                    y = controlY + raw.dy;
                    point(controlX, controlY, false);
                    point(x, y, true);
                }
            }
            return false;
        }

        std::optional<Font> ReadFont(std::span<const std::uint8_t> body) {
            GamePackage::Reader reader(body);
            reader.Skip(2);
            const auto flags = reader.Read<std::uint8_t>();
            reader.Skip(1);
            reader.Skip(reader.Read<std::uint8_t>());
            const std::size_t count = reader.Read<std::uint16_t>();

            constexpr std::uint8_t HasLayout = 0x80;
            constexpr std::uint8_t WideOffsets = 0x08;
            constexpr std::uint8_t WideCodes = 0x04;
            if (reader.Failed() || !(flags & HasLayout) || !(flags & WideCodes)) return std::nullopt;

            const std::size_t table = reader.Position();
            const auto offset = [&] { return (flags & WideOffsets) ? static_cast<std::size_t>(reader.Read<std::uint32_t>()) : static_cast<std::size_t>(reader.Read<std::uint16_t>()); };

            std::vector<std::size_t> offsets(count);
            for (auto& value : offsets) {
                value = offset();
            }
            const std::size_t codeTable = offset();
            if (reader.Failed()) return std::nullopt;

            Font font;
            font.glyphs.resize(count);
            for (std::size_t index = 0; index < count; ++index) {
                if (!ReadShape(body, table + offsets[index], font.glyphs[index])) return std::nullopt;
            }

            reader.Seek(table + codeTable);
            font.codes.resize(count);
            for (auto& code : font.codes) {
                code = reader.Read<std::uint16_t>();
            }
            font.ascent = reader.Read<std::int16_t>();
            reader.Skip(4); // descent, leading
            for (auto& glyph : font.glyphs) {
                glyph.advance = static_cast<std::uint16_t>((std::max)(0, static_cast<int>(ToUnits(reader.Read<std::int16_t>(), false))));
            }
            if (reader.Failed()) return std::nullopt;
            return font;
        }

        class Writer {
        public:
            Bytes bytes;

            void U8(std::uint8_t value) {
                bytes.push_back(value);
            }

            void U16(std::uint16_t value) {
                U8(static_cast<std::uint8_t>(value >> 8));
                U8(static_cast<std::uint8_t>(value));
            }

            void I16(std::int16_t value) {
                U16(static_cast<std::uint16_t>(value));
            }

            void U32(std::uint32_t value) {
                U16(static_cast<std::uint16_t>(value >> 16));
                U16(static_cast<std::uint16_t>(value));
            }

            void Pad() {
                while (bytes.size() % 4) {
                    U8(0);
                }
            }
        };

        struct GlyphTables {
            Bytes glyf;
            Bytes loca;
            Bytes hmtx;
            std::int16_t xMin = 0;
            std::int16_t yMin = 0;
            std::int16_t xMax = 0;
            std::int16_t yMax = 0;
            std::uint16_t widest = 0;
        };

        GlyphTables WriteGlyfLocaHmtx(const Font& font) {
            GlyphTables out;
            Writer glyf;
            Writer loca;
            Writer hmtx;

            // Glyph 0 is an empty .notdef glyph.
            loca.U32(0);
            hmtx.U16(UnitsPerEm / 2);
            hmtx.I16(0);
            loca.U32(0);

            for (const Glyph& glyph : font.glyphs) {
                std::int16_t left = 0;
                if (!glyph.ends.empty()) {
                    std::int16_t gxMin = INT16_MAX;
                    std::int16_t gyMin = INT16_MAX;
                    std::int16_t gxMax = INT16_MIN;
                    std::int16_t gyMax = INT16_MIN;
                    for (const Point& point : glyph.points) {
                        gxMin = (std::min)(gxMin, point.x);
                        gyMin = (std::min)(gyMin, point.y);
                        gxMax = (std::max)(gxMax, point.x);
                        gyMax = (std::max)(gyMax, point.y);
                    }

                    left = gxMin;
                    out.xMin = (std::min)(out.xMin, gxMin);
                    out.yMin = (std::min)(out.yMin, gyMin);
                    out.xMax = (std::max)(out.xMax, gxMax);
                    out.yMax = (std::max)(out.yMax, gyMax);

                    glyf.I16(static_cast<std::int16_t>(glyph.ends.size()));
                    glyf.I16(gxMin);
                    glyf.I16(gyMin);
                    glyf.I16(gxMax);
                    glyf.I16(gyMax);
                    for (const std::uint16_t end : glyph.ends) {
                        glyf.U16(end);
                    }
                    glyf.U16(0); // no hinting instructions
                    for (const Point& point : glyph.points) {
                        glyf.U8(point.onCurve ? 1 : 0);
                    }

                    // Flags omit short-vector bits so every delta is stored as a signed 16-bit step.
                    std::int16_t previous = 0;
                    for (const Point& point : glyph.points) {
                        glyf.I16(static_cast<std::int16_t>(point.x - previous));
                        previous = point.x;
                    }
                    previous = 0;
                    for (const Point& point : glyph.points) {
                        glyf.I16(static_cast<std::int16_t>(point.y - previous));
                        previous = point.y;
                    }
                    glyf.Pad();
                }

                loca.U32(static_cast<std::uint32_t>(glyf.bytes.size()));
                hmtx.U16(glyph.advance);
                hmtx.I16(left);
                out.widest = (std::max)(out.widest, glyph.advance);
            }

            out.glyf = std::move(glyf.bytes);
            out.loca = std::move(loca.bytes);
            out.hmtx = std::move(hmtx.bytes);
            return out;
        }

        Bytes WriteCmap(const Font& font) {
            std::map<std::uint16_t, std::uint32_t> glyphOfCode;
            for (std::size_t index = 0; index < font.codes.size(); ++index) {
                if (font.codes[index]) glyphOfCode.try_emplace(font.codes[index], static_cast<std::uint32_t>(index + 1));
            }

            Writer cmap;
            cmap.U16(0);
            cmap.U16(1);
            cmap.U16(3);  // Windows platform
            cmap.U16(10); // UCS-4 / format 12
            cmap.U32(12);
            cmap.U16(12);
            cmap.U16(0);
            cmap.U32(static_cast<std::uint32_t>(16 + 12 * glyphOfCode.size()));
            cmap.U32(0);
            cmap.U32(static_cast<std::uint32_t>(glyphOfCode.size()));
            for (const auto& [code, glyph] : glyphOfCode) {
                cmap.U32(code);
                cmap.U32(code);
                cmap.U32(glyph);
            }
            return std::move(cmap.bytes);
        }

        Bytes WriteHead(const GlyphTables& metrics) {
            Writer head;
            head.U32(0x00010000);
            head.U32(0x00010000);
            head.U32(0); // checkSumAdjustment
            head.U32(0x5F0F3CF5);
            head.U16(0x000B);
            head.U16(UnitsPerEm);
            for (int i = 0; i < 4; ++i) {
                head.U32(0); // created, modified
            }
            head.I16(metrics.xMin);
            head.I16(metrics.yMin);
            head.I16(metrics.xMax);
            head.I16(metrics.yMax);
            head.U16(0);
            head.U16(8);
            head.I16(2);
            head.I16(1); // long 32-bit loca offsets
            head.I16(0);
            return std::move(head.bytes);
        }

        Bytes WriteHhea(std::int16_t ascender, const GlyphTables& metrics, std::size_t glyphCount) {
            Writer hhea;
            hhea.U32(0x00010000);
            hhea.I16(ascender);
            hhea.I16(static_cast<std::int16_t>(ascender - UnitsPerEm));
            hhea.I16(0);
            hhea.U16(metrics.widest);
            hhea.I16(metrics.xMin);
            hhea.I16(0);
            hhea.I16(metrics.xMax);
            hhea.I16(1);
            hhea.I16(0);
            hhea.I16(0);
            for (int i = 0; i < 4; ++i) {
                hhea.I16(0);
            }
            hhea.I16(0);
            hhea.U16(static_cast<std::uint16_t>(glyphCount));
            return std::move(hhea.bytes);
        }

        Bytes WriteMaxp(std::size_t glyphCount) {
            Writer maxp;
            maxp.U32(0x00005000);
            maxp.U16(static_cast<std::uint16_t>(glyphCount));
            return std::move(maxp.bytes);
        }

        Bytes AssembleSfnt(std::span<const std::pair<const char*, const Bytes*>> tables) {
            std::uint16_t entrySelector = 0;
            std::uint16_t maxPow2 = 1;
            while (maxPow2 * 2 <= tables.size()) {
                maxPow2 *= 2;
                ++entrySelector;
            }
            const auto searchRange = static_cast<std::uint16_t>(maxPow2 * 16);
            const auto rangeShift = static_cast<std::uint16_t>(tables.size() * 16 - searchRange);

            Writer file;
            file.U32(0x00010000);
            file.U16(static_cast<std::uint16_t>(tables.size()));
            file.U16(searchRange);
            file.U16(entrySelector);
            file.U16(rangeShift);

            std::uint32_t offset = static_cast<std::uint32_t>(12 + 16 * tables.size());
            for (const auto& [tag, data] : tables) {
                std::uint32_t sum = 0;
                for (std::size_t index = 0; index < data->size(); ++index) {
                    sum += static_cast<std::uint32_t>((*data)[index]) << (24 - 8 * (index % 4));
                }
                for (int c = 0; c < 4; ++c) {
                    file.U8(static_cast<std::uint8_t>(tag[c]));
                }
                file.U32(sum);
                file.U32(offset);
                file.U32(static_cast<std::uint32_t>(data->size()));
                offset += static_cast<std::uint32_t>((data->size() + 3) / 4 * 4);
            }

            for (const auto& [tag, data] : tables) {
                file.bytes.insert(file.bytes.end(), data->begin(), data->end());
                file.Pad();
            }
            return std::move(file.bytes);
        }

        // Builds the minimal SFNT tables ImGui's stb_truetype loader requires.
        Bytes BuildTrueType(const Font& font) {
            const std::size_t glyphCount = font.glyphs.size() + 1;
            const std::int16_t ascender = ToUnits(font.ascent, false);

            const GlyphTables glyphTables = WriteGlyfLocaHmtx(font);
            const Bytes cmap = WriteCmap(font);
            const Bytes head = WriteHead(glyphTables);
            const Bytes hhea = WriteHhea(ascender, glyphTables, glyphCount);
            const Bytes maxp = WriteMaxp(glyphCount);

            const std::array<std::pair<const char*, const Bytes*>, 7> tables{{
                {"cmap", &cmap},
                {"glyf", &glyphTables.glyf},
                {"head", &head},
                {"hhea", &hhea},
                {"hmtx", &glyphTables.hmtx},
                {"loca", &glyphTables.loca},
                {"maxp", &maxp},
            }};
            return AssembleSfnt(tables);
        }

        std::optional<Bytes> ReadFontMovie() {
            GamePackage::Package package;
            if (!package.Open(Runtime::CookedFolder() / FontPackage)) return std::nullopt;

            const auto index = MovieArt::FindExport(package, FontMovie);
            if (!index) return std::nullopt;

            const auto data = package.ExportData(*index);
            if (!data) return std::nullopt;

            std::optional<Bytes> movie;
            PackageObjects::ReadObjectProperties(package, package.exports[*index], *data, [&](const PackageObjects::Property& property) {
                if (property.name != "rawdata") return;
                GamePackage::Reader reader(property.value);
                const auto bytes = reader.Take(reader.ReadSize());
                if (!reader.Failed()) movie.emplace(bytes.begin(), bytes.end());
            });
            return movie;
        }

        std::array<Bytes, FaceCount> ReadFaces() {
            std::array<Bytes, FaceCount> faces;
            const auto movie = ReadFontMovie();
            if (!movie) return faces;

            const auto tags = SwfBits::TagsOf(*movie);
            std::map<std::uint16_t, std::size_t> faceOfId;
            for (const SwfBits::Tag& tag : tags) {
                constexpr unsigned ExportAssets = 56;
                if (tag.code != ExportAssets) continue;
                GamePackage::Reader reader(tag.body);
                const std::size_t count = reader.Read<std::uint16_t>();
                for (std::size_t entry = 0; entry < count && !reader.Failed(); ++entry) {
                    const auto id = reader.Read<std::uint16_t>();
                    std::string name;
                    for (char c = static_cast<char>(reader.Read<std::uint8_t>()); c && !reader.Failed(); c = static_cast<char>(reader.Read<std::uint8_t>())) {
                        name.push_back(c);
                    }
                    for (std::size_t face = 0; face < FaceCount; ++face) {
                        if (name == ExportNames[face]) faceOfId[id] = face;
                    }
                }
            }

            for (const SwfBits::Tag& tag : tags) {
                constexpr unsigned DefineFont3 = 75;
                if (tag.code != DefineFont3 || tag.body.size() < 2) continue;
                const auto found = faceOfId.find(static_cast<std::uint16_t>(tag.body[0] | (tag.body[1] << 8)));
                if (found == faceOfId.end()) continue;
                if (const auto font = ReadFont(tag.body)) faces[found->second] = BuildTrueType(*font);
            }
            return faces;
        }

        struct State {
            std::mutex mutex;
            bool asked = false;
            bool read = false;
            std::array<Bytes, FaceCount> faces; // Owned permanently: ImGui keeps pointers into TTF memory.

            // Presentation thread only.
            ImFontAtlas* atlas = nullptr;
            std::array<ImFont*, FaceCount> fonts{};
        };

        // Intentionally leaked: background worker jobs may outlive static destructors.
        State& Shared() {
            static State& state = *new State;
            return state;
        }

    } // namespace

    void Request() {
        State& state = Shared();
        {
            std::scoped_lock lock(state.mutex);
            if (state.asked) return;
            state.asked = true;
        }

        GameFiles::RunAside([] {
            auto faces = ReadFaces();
            State& shared = Shared();
            std::scoped_lock lock(shared.mutex);
            shared.faces = std::move(faces);
            shared.read = true;
        });
    }

    ImFont* Get(Face face) {
        const auto index = static_cast<std::size_t>(face);
        if (index >= FaceCount) return nullptr;

        State& state = Shared();
        ImFontAtlas* atlas = ImGui::GetIO().Fonts;
        if (atlas == state.atlas && state.fonts[index]) return state.fonts[index];

        std::scoped_lock lock(state.mutex);
        if (!state.read) return nullptr;
        if (atlas != state.atlas) {
            state.atlas = atlas;
            state.fonts = {};
        }

        Bytes& data = state.faces[index];
        if (!state.fonts[index] && !data.empty()) {
            ImFontConfig config;
            config.FontDataOwnedByAtlas = false;
            std::snprintf(config.Name, sizeof(config.Name), "%s (game)", ExportNames[index] + 1);
            constexpr float ReferenceSize = 18.0f;
            state.fonts[index] = atlas->AddFontFromMemoryTTF(data.data(), static_cast<int>(data.size()), ReferenceSize, &config);
            if (!state.fonts[index]) data.clear();
        }
        return state.fonts[index];
    }

} // namespace MatchLedger::HudFonts
