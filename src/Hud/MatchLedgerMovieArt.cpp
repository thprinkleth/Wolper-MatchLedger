#include "Hud/MatchLedgerMovieArt.h"

#ifdef _WIN32
#include <windows.h>

#include <wincodec.h>
#include <wrl/client.h>
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include "Support/MatchLedgerImage.h"
#include "Support/MatchLedgerText.h"
#include "src/Game/GamePackage.h"

namespace MatchLedger::MovieArt {
    namespace {

        using Json = nlohmann::json;
        using SwfShapes::ColorTransform;
        using SwfShapes::Matrix;
        using Clip = std::optional<std::array<float, 4>>;

        struct Part {
            std::string_view path;
            bool everyFrame = false;
            bool outlines = false;
            // What the script shows it at, drawn in here where its shapes lie over each other and each lets the next through.
            float alpha = 1;
            std::size_t mostFrames = SIZE_MAX; // The rest repeat the last of these.
            bool added = false;                // Its clips have the "add" blend.
            std::size_t inFrame = 0;           // Which frame of what holds it, where an earlier one has another thing at its depth.
            std::size_t everyNth = 1;          // Of its frames, where those between look the same.
            bool plays = false;                // The clips in it play too, each from the frame it came in on.
            std::string_view inFrameOver;      // The step of the path that inFrame's sprite holds, where it isn't the last.
        };

        struct Source {
            const char* movie;
            const char* textureGroup;
            const char* sprite;
            std::initializer_list<std::string_view> hidden;
            std::string_view framesOf;
            float pixelsPerUnit;
            std::string_view apart;
            std::initializer_list<Part> parts;
            bool settled = false;
            std::string_view below;
            const wchar_t* package = nullptr;
            bool opaque = false;
            std::string_view fill;
            bool partsOnly = false;
            bool looks = false; // Has the blends and glows its movie gives its clips.
        };

        const std::array<Source, static_cast<std::size_t>(Art::Count)> Sources{{
            {"hud.hudoverlays",
             "hud.",
             "UIHudSniper",
             {"Background1", "Frame1", "AmmoBelt1", "Ready1"},
             {},
             1,
             {},
             {{"Pins/Group0"},
              {"Pins/Group1"},
              {"Pins/Group2"},
              {"Pins/Group3"},
              {"Frame0"},
              {"AmmoBelt0/Ammo0/Icon", true, false, 1, 4},
              {"AmmoBelt0/Ammo1/Icon", true, false, 1, 4},
              {"AmmoBelt0/Ammo2/Icon", true, false, 1, 4},
              {"AmmoBelt0/Ammo3/Icon", true, false, 1, 4},
              {"AmmoBelt0/Ammo4/Icon", true, false, 1, 4},
              {"AmmoBelt0/Ammo5/Icon", true, false, 1, 4},
              {"ChargeLeft/Charge0"},
              {"ChargeLeft/Charge1"},
              {"ChargeLeft/Charge2"},
              {"ChargeLeft/Charge3"},
              {"ChargeRight/Charge0"},
              {"ChargeRight/Charge1"},
              {"ChargeRight/Charge2"},
              {"ChargeRight/Charge3"},
              {"Ready0", false, true}}},
            {"hud.hudoverlays", "hud.", "UIHudStrix", {"StealthMeter"}, {}, 1, {}},
            {"worldoverlay.worldoverlay", "worldoverlay.", "Damage", {}, "Anim/Text", 2, {}},
            {"hud.hud", "hud.", "CastBar", {}, {}, 2, "Anim"},
            {"hud.hudoverlays",
             "hud.",
             "UIHudBinoculars",
             {"BarrageMeter0", "BarrageMeter1", "BarrageMeter2"},
             {},
             1,
             {},
             {{"HeadingMeter/Notches"}, {"HeadingMeter"}, {"BarrageFrame0", true}, {"BarrageFrame1", true}, {"BarrageFrame2", true}, {"Reticule/InnerArrow0", true}, {"Reticule/OuterArrow0", true}, {"Reticule/InnerArrow1", true}, {"Reticule/OuterArrow1", true}, {"Reticule/InnerArrow2", true}, {"Reticule/OuterArrow2", true}, {"Reticule/InnerArrow3", true}, {"Reticule/OuterArrow3", true}, {"Reticule", true}, {"Refire"}, {"DurationMeter"}, {"DurationMeterCap"}}},
            {"hud.hudoverlays", "hud.", "UIHudSeven", {}, {}, 1, {}, {{"Background0"}, {"CircleTarget", true, true}, {"Background1"}, {"SevenFireMode/Fire2", true}, {"SevenFireMode/Fire1", true}, {"SevenFireMode/Fire0", true}}, true},
            {"endofmatch.endofmatch", "endofmatch.", "UIHudResult", {"POTGPlayerPortrait/Champion/Highlight", "POTGPlayerPortrait/Champion/Icon"}, {}, 1.5f, {}, {{"POTGBackground"}, {"POTGPlayerPortrait"}}, false, "Result/PlayOfTheGameContainer/PlayOfTheGame", nullptr, true},
            {"sharedassets.sharedassets", "sharedassets.", "ChampionFrame", {}, {}, 1, {}, {}, false, {}, L"Startup.upk", false, "sharedassets_i7b"},
            {"hud.hudoverlays", "hud.", "UIHudIo", {}, {}, 1, {}, {{"Bar1/Bar"}, {"Bar1/Threshold"}}},
            {"hud.hud", "hud.", "UIHudSkills", {}, {}, 1, {}, {{"Ready"}, {"Active"}, {"Shadow", false, false, 0.5f}}, false, "Skill2", nullptr, true, {}, true},
            {"hud.hudoverlays",
             "hud.",
             "UIHudKoga",
             {"Meter/Bar1/Tip", "Meter/Bar1/#15", "Meter/Bar2/Tip", "Meter/Bar2/#15"},
             {},
             1,
             {},
             {{"Meter/Bar0", true, false, 1, 2}, {"Meter/Bar0/BG"}, {"Meter/Bar0/Pulse", true}, {"Meter/Bar1", true, false, 1, 2}, {"Meter/Bar1/BG"}, {"Meter/Bar1/Pulse", true}, {"Meter/Bar2", true, false, 1, 2}, {"Meter/Bar2/BG"}, {"Meter/Bar2/Pulse", true}, {"Meter/Bar0/Tip/#1", true, false, 1, SIZE_MAX, true}, {"Meter/Bar0/Tip/#1/#37"}, {"Meter/Bar0/#15/#1", true, false, 1, SIZE_MAX, true}, {"Meter/Bar0/#15/#23"}}},
            {"hud.hud", "hud.", "UIHudCenter", {}, {}, 1, {}, {{"FernandoShield/Frame", true}, {"FernandoShield/Frame/BrokenSheild"}, {"FernandoShield/DamageMeter"}, {"FernandoShield/ShieldMeter", true}, {"TorvaldShield/#1"}, {"TorvaldShield/DamageMeter"}, {"TorvaldShield/ShieldMeter"}}, false, {}, nullptr, false, {}, true},
            {"hud.hudoverlays", "hud.", "UIHudVatu", {"ProgressBar/VatuUlt_FillAnim"}, {}, 1, {}, {{"ProgressBar/FillBar"}}},
            {"hud.hudoverlays", "hud.", "UIHudVora", {}, {}, 1, {}, {{"StackActivated", true}, {"VoraPips/Pip0", true, false, 1, 2}, {"VoraPips/Pip0/#5", true}, {"VoraPips/Pip1", true, false, 1, 2}, {"VoraPips/Pip1/#5", true}, {"VoraPips/Pip2", true, false, 1, 2}, {"VoraPips/Pip2/#5", true}, {"VoraPips/Pip3", true, false, 1, 2}, {"VoraPips/Pip3/#5", true}, {"VoraPips/Pip4", true, false, 1, 2}, {"VoraPips/Pip4/#5", true}}},
            {"hud.hudoverlays", "hud.", "UIHudImani", {}, {}, 1, {}, {{"ManaBar/Bar1/#1"}, {"ManaBar/Bar1/Bar"}, {.path = "ManaBar/Bar1/Bar", .inFrame = 1}, {"ImaniUltTimer/#1"}, {"ImaniUltTimer/Fill"}}, false, {}, nullptr, false, {}, true},
            {"hud.hudoverlays",
             "hud.",
             "UIHudSaati",
             {},
             {},
             1,
             {},
             {{"SaatiPips/SaatiPipsAnim/Pip0", true, false, 1, 2},
              {"SaatiPips/SaatiPipsAnim/Pip0/#4", true},
              {"SaatiPips/SaatiPipsAnim/Pip1", true, false, 1, 2},
              {"SaatiPips/SaatiPipsAnim/Pip1/#4", true},
              {"SaatiPips/SaatiPipsAnim/Pip2", true, false, 1, 2},
              {"SaatiPips/SaatiPipsAnim/Pip2/#4", true},
              {"SaatiPips/SaatiPipsAnim/Pip3", true, false, 1, 2},
              {"SaatiPips/SaatiPipsAnim/Pip3/#4", true},
              {"SaatiPips/SaatiPipsAnim/Pip4", true, false, 1, 2},
              {"SaatiPips/SaatiPipsAnim/Pip4/#4", true},
              {"SaatiPips/SaatiPipsAnim/Pip5", true, false, 1, 2},
              {"SaatiPips/SaatiPipsAnim/Pip5/#4", true},
              {"SaatiPips/SaatiPipsAnim/Pip6", true, false, 1, 2},
              {"SaatiPips/SaatiPipsAnim/Pip6/#4", true},
              {"SaatiPips/SaatiPipsAnim/Pip7", true, false, 1, 2},
              {"SaatiPips/SaatiPipsAnim/Pip7/#4", true},
              {"BarrageFrame0/#2"},
              {.path = "BarrageFrame0/#1", .inFrame = 1},
              {.path = "BarrageFrame0/#2", .everyFrame = true, .inFrame = 1},
              {.path = "BarrageFrame0/#1", .everyFrame = true, .inFrame = 2},
              {.path = "BarrageFrame0/#1", .everyFrame = true, .inFrame = 3},
              {"BarrageFrame1/#2"},
              {.path = "BarrageFrame1/#1", .inFrame = 1},
              {.path = "BarrageFrame1/#2", .everyFrame = true, .inFrame = 1},
              {.path = "BarrageFrame1/#1", .everyFrame = true, .inFrame = 2},
              {.path = "BarrageFrame1/#1", .everyFrame = true, .inFrame = 3},
              {"BarrageFrame2/#2"},
              {.path = "BarrageFrame2/#1", .inFrame = 1},
              {.path = "BarrageFrame2/#2", .everyFrame = true, .inFrame = 1},
              {.path = "BarrageFrame2/#1", .everyFrame = true, .inFrame = 2},
              {.path = "BarrageFrame2/#1", .everyFrame = true, .inFrame = 3}},
             false,
             {},
             nullptr,
             false,
             {},
             true},
            {"hud.hudoverlays",
             "hud.",
             "UIHudTiberius",
             {},
             {},
             1,
             {},
             {{.path = "TranceFrame0/#3", .everyFrame = true, .everyNth = 6},
              {.path = "TranceFrame0/#1", .everyFrame = true, .everyNth = 6},
              {.path = "TranceFrame0/#8", .everyFrame = true, .everyNth = 6},
              {"TranceFrame0/#10"},
              {"TranceFrame0/#14"},
              {.path = "TranceFrame0/#1", .inFrame = 1},
              {.path = "TranceFrame1/#1", .everyFrame = true, .everyNth = 6},
              {.path = "TranceFrame1/#6", .everyFrame = true, .everyNth = 6},
              {"TranceFrame1/#8"},
              {"TranceFrame1/#12"},
              {.path = "TranceFrame1/#1", .inFrame = 1},
              {.path = "TranceFrame2/#1", .everyFrame = true, .everyNth = 6},
              {.path = "TranceFrame2/#6", .everyFrame = true, .everyNth = 6},
              {"TranceFrame2/#8"},
              {"TranceFrame2/#12"},
              {.path = "TranceFrame2/#1", .inFrame = 1},
              {.path = "TranceFrame3/#1", .everyFrame = true, .everyNth = 6},
              {.path = "TranceFrame3/#6", .everyFrame = true, .everyNth = 6},
              {"TranceFrame3/#8"},
              {"TranceFrame3/#12"},
              {.path = "TranceFrame3/#1", .inFrame = 1},
              {.path = "TranceFrame4/#1", .everyFrame = true, .everyNth = 6},
              {.path = "TranceFrame4/#6", .everyFrame = true, .everyNth = 6},
              {"TranceFrame4/#8"},
              {"TranceFrame4/#12"},
              {.path = "TranceFrame4/#1", .inFrame = 1}},
             false,
             {},
             nullptr,
             false,
             {},
             true},
            {"hud.hudoverlays", "hud.", "UIHudMoji", {}, {}, 1, {}, {{"Bar1/#1"}, {"Bar1/Threshold"}, {"Bar1/Bar"}, {.path = "Bar1/Bar/#2", .everyFrame = true, .plays = true}}, false, {}, nullptr, false, {}, true},
            {"hud.hudoverlays", "hud.", "UIHudYagorath", {}, {}, 1, {}, {{"Bar1/#1"}, {"Bar1/Threshold"}, {"Bar1/Bar"}, {.path = "Bar1/Bar/#2", .everyFrame = true, .plays = true}, {"UltFire/#1", true}}, false, {}, nullptr, false, {}, true},
            {"hud.hud",
             "hud.",
             "UIHudSkills",
             {},
             {},
             1.5f,
             {},
             {{"GenericMark_Player0", true}, {"GenericMark_Player0/VampireMark_Player_Enemy", true}, {"GenericMark_Player0/VampireMark_Player_Ally", true}, {.path = "GenericMark_Player0/LexMarkPlayer/#1/#2", .everyFrame = true, .inFrame = 4, .inFrameOver = "LexMarkPlayer"}, {.path = "GenericMark_Player0/#2/SoulChargeIcon", .everyFrame = true, .inFrame = 5, .inFrameOver = "#2"}},
             true,
             "GenericMark_Player",
             nullptr,
             false,
             {},
             true,
             true},
            {"worldoverlay.worldoverlay", "worldoverlay.", "Deployable", {}, {}, 1.5f, {}, {{"Carat/Pointer", true}, {"Carat/RightArc", true}, {"Carat/TopArc", true}, {"Carat/LeftArc", true}, {"Carat/IconTinted", true, false, 1, 5}, {.path = "Carat/IconTinted/Icons", .everyFrame = true, .inFrame = 4}, {.path = "Carat/IconTinted/Icons", .everyFrame = true, .inFrame = 2}, {"BarrageFrame/#3"}}, false, {}, nullptr, false, {}, true},
            {"hud.hud", "hud.", "UIHudCenter", {}, {}, 1.5f, {}, {{"Projectiles/Projectile0/Pointer/Arrow", true}}, false, {}, nullptr, true, {}, true},
            {"hud.hudoverlays",
             "hud.",
             "UIHudSniper",
             {"Background0", "Pins", "Frame0", "AmmoBelt0", "Ready0"},
             {},
             1,
             {},
             {{"Pins/Group0"},
              {"Pins/Group1"},
              {"Pins/Group2"},
              {"Pins/Group3"},
              {"Frame1"},
              {"AmmoBelt1/Ammo0/Icon", true, false, 1, 4},
              {"AmmoBelt1/Ammo1/Icon", true, false, 1, 4},
              {"AmmoBelt1/Ammo2/Icon", true, false, 1, 4},
              {"AmmoBelt1/Ammo3/Icon", true, false, 1, 4},
              {"AmmoBelt1/Ammo4/Icon", true, false, 1, 4},
              {"AmmoBelt1/Ammo5/Icon", true, false, 1, 4},
              {"ChargeLeft/Charge0"},
              {"ChargeLeft/Charge1"},
              {"ChargeLeft/Charge2"},
              {"ChargeLeft/Charge3"},
              {"ChargeRight/Charge0"},
              {"ChargeRight/Charge1"},
              {"ChargeRight/Charge2"},
              {"ChargeRight/Charge3"},
              {"Ready1"}}},
            {"hud.hudoverlays", "hud.", "UIHudAtlas", {}, {}, 1, {}, {{"BarrageFrame0", true}, {"BarrageFrame1", true}, {"BarrageFrame2", true}, {"Timer/#4"}}},
        }};

        bool Below(std::string_view path, std::string_view name) {
            return path == name || (path.size() > name.size() && path.starts_with(name) && path[name.size()] == '/');
        }

        Matrix MatrixOf(const Json& placed) {
            const auto found = placed.find("matrix");
            if (found == placed.end() || !found->is_object()) return {};
            const auto number = [&found](const char* field, float otherwise) { return found->value(field, otherwise); };
            return {number("a", 1), number("b", 0), number("c", 0), number("d", 1), number("tx", 0), number("ty", 0)};
        }

        // UpkTool reports cxform multipliers in [0, 1] and additions in [0, 255].
        ColorTransform ColorOf(const Json& placed) {
            ColorTransform color;
            const auto found = placed.find("cxform");
            if (found == placed.end() || !found->is_object()) return color;

            const Json& mul = found->value("mul", Json::array());
            const Json& add = found->value("add", Json::array());
            for (std::size_t channel = 0; channel < 4; ++channel) {
                if (channel < mul.size() && mul[channel].is_number()) color.mul[channel] = mul[channel].get<float>();
                if (channel < add.size() && add[channel].is_number()) color.add[channel] = add[channel].get<float>() / 255.0f;
            }
            return color;
        }

        // What has no name goes by its depth.
        std::string NameOf(const Json& placed) {
            const auto found = placed.find("name");
            return found != placed.end() && found->is_string() ? found->get<std::string>() : "#" + std::to_string(placed.value("depth", 0));
        }

        float RatioOf(const Json& placed) {
            constexpr float Whole = 65535.0f;
            const auto found = placed.find("ratio");
            return found != placed.end() && found->is_number() ? found->get<float>() / Whole : 0.0f;
        }

        bool IsMask(const Json& placed) {
            return placed.contains("clipDepth") && !placed["clipDepth"].is_null();
        }

        Clip Within(const Clip& outer, const std::array<float, 4>& inner) {
            if (!outer) return inner;
            return std::array<float, 4>{(std::max)((*outer)[0], inner[0]), (std::max)((*outer)[1], inner[1]), (std::min)((*outer)[2], inner[2]), (std::min)((*outer)[3], inner[3])};
        }

        std::array<float, 4> Transformed(const SwfShapes::Rect& bounds, const Matrix& m) {
            float minX = 1e9f;
            float minY = 1e9f;
            float maxX = -1e9f;
            float maxY = -1e9f;
            for (const auto [x, y] : {std::pair{bounds.minX, bounds.minY}, std::pair{bounds.maxX, bounds.minY}, std::pair{bounds.minX, bounds.maxY}, std::pair{bounds.maxX, bounds.maxY}}) {
                const float sx = m.a * x + m.c * y + m.tx;
                const float sy = m.b * x + m.d * y + m.ty;
                minX = (std::min)(minX, sx);
                maxX = (std::max)(maxX, sx);
                minY = (std::min)(minY, sy);
                maxY = (std::max)(maxY, sy);
            }
            return {minX, minY, maxX, maxY};
        }

        // What the clips a shape lies in say of it (SwfShapes::Look): whether one is added to what is under it, and the glows
        // of the outermost that has some, which are of all that clip shows.
        struct Blend {
            bool added = false;
            const std::vector<SwfShapes::Glow>* glows = nullptr;
        };

        struct Item {
            int shape = 0;
            Matrix matrix;
            ColorTransform color;
            std::string path;
            int index = -1;
            float ratio = 0;
            int part = -1;
            int frame = 0;
            Clip clip;
            Blend blend;
        };

        class Walk {
        public:
            Walk(const GameFiles::Call& call, const Json& at, const std::map<int, SwfCharacterInfo>& characters, const Source& source, const SwfShapes::Movie& shapes) : call_(call), at_(at), characters_(characters), source_(source), shapes_(shapes) {}

            // Walks the root's first frame (part < 0) or a single isolated part at the given frame.
            // Returns the part's frame count, or 0 if not reached.
            std::size_t Root(int root, int part = -1, std::size_t frame = 0) {
                part_ = part;
                partFrame_ = frame;
                partFrames_ = 0;
                Sprite(root, {}, {}, {}, 0, 0, -1, std::nullopt, {}, part < 0);
                return partFrames_;
            }

            std::vector<Item> items;

        private:
            void Sprite(int sprite, const Matrix& matrix, const ColorTransform& color, const std::string& path, int depth, std::size_t frame, int index, const Clip& clip, const Blend& blend, bool inside) {
                constexpr int DeepestNesting = 16;
                if (depth > DeepestNesting) return;

                const Json& frames = Frames(sprite);
                if (frame >= frames.size() || !frames[frame].is_array()) return;

                if (!source_.framesOf.empty() && path == source_.framesOf && index < 0) {
                    // Emit each later frame separately without characters shared with frame 0 (hit-area backdrop).
                    std::set<int> shared;
                    for (const Json& placed : frames[0]) {
                        shared.insert(placed.value("character", -1));
                    }
                    for (std::size_t each = 1; each < frames.size(); ++each) {
                        Placed(sprite, frames[each], matrix, color, path, depth, static_cast<int>(each), shared, clip, blend, inside);
                    }
                    return;
                }
                Placed(sprite, frames[frame], matrix, color, path, depth, index, {}, clip, blend, inside);
            }

            bool IsPart(const std::string& path) const {
                return std::any_of(source_.parts.begin(), source_.parts.end(), [&path](const Part& part) { return part.path == path; });
            }

            const Part& Wanted() const {
                return *std::next(source_.parts.begin(), part_);
            }

            void Placed(int sprite, Json frame, const Matrix& matrix, const ColorTransform& color, const std::string& path, int depth, int index, const std::set<int>& skipped, const Clip& clip, const Blend& blend, bool inside) {
                std::sort(frame.begin(), frame.end(), [](const Json& a, const Json& b) { return a.value("depth", 0) < b.value("depth", 0); });

                struct Mask {
                    int deepest = 0;
                    std::array<float, 4> rect{};
                };
                std::vector<Mask> masks;

                for (const Json& placed : frame) {
                    const int character = placed.value("character", -1);
                    if (skipped.contains(character)) continue;

                    const std::string name = NameOf(placed);
                    const std::string own = path.empty() ? name : path + "/" + name;
                    if (std::any_of(source_.hidden.begin(), source_.hidden.end(), [&own](std::string_view hidden) { return Below(own, hidden); })) continue;

                    const Matrix placedMatrix = matrix * MatrixOf(placed);
                    const int placedDepth = placed.value("depth", 0);
                    const bool reachesPart = part_ >= 0 && own == Wanted().path;
                    if (IsMask(placed) && !reachesPart) {
                        if (const auto bounds = shapes_.Bounds(character)) {
                            masks.push_back({placed["clipDepth"].get<int>(), Transformed(*bounds, placedMatrix)});
                        }
                        continue;
                    }

                    const bool towardPart = part_ >= 0 && !inside && !reachesPart && Below(Wanted().path, own);
                    const bool drawn = inside || reachesPart;
                    if (!towardPart && (!drawn || (!reachesPart && IsPart(own)))) continue;

                    Clip placedClip = clip;
                    for (const Mask& mask : masks) {
                        if (placedDepth <= mask.deepest) placedClip = Within(placedClip, mask.rect);
                    }

                    // A mask has no colour of its own: one that is a part comes white, to be tinted.
                    ColorTransform placedOwn = IsMask(placed) ? ColorTransform{{0, 0, 0, 1}, {1, 1, 1, 0}} : ColorOf(placed);
                    if (source_.opaque) placedOwn.mul[3] = 1.0f;
                    if (reachesPart) placedOwn.mul[3] *= Wanted().alpha;
                    const ColorTransform placedColor = color * placedOwn;

                    Blend placedBlend = blend;
                    if (const auto* look = source_.looks ? shapes_.LookOf(sprite, placed.value("placedBy", -1)) : nullptr) {
                        placedBlend.added |= look->added;
                        if (!placedBlend.glows && !look->glows.empty()) placedBlend.glows = &look->glows;
                    }

                    const auto found = characters_.find(character);
                    if (found == characters_.end()) continue;
                    const std::string& kind = found->second.kind;

                    if (drawn && (kind == "shape" || kind == "morph")) {
                        items.push_back({character, placedMatrix, placedColor, own, index, RatioOf(placed), part_, static_cast<int>(partFrame_), placedClip, placedBlend});
                    }
                    if (kind != "sprite") continue;

                    std::size_t nested = NestedFrame(character);
                    if (towardPart) {
                        nested = FrameToward(character, Wanted().path.substr(own.size() + 1), nested);
                    } else if (reachesPart) {
                        partFrames_ = Frames(character).size();
                        if (Wanted().everyFrame) nested = partFrame_;
                    } else if (part_ >= 0 && Wanted().plays && path == Wanted().path) {
                        nested = (partFrame_ - placed.value("since", std::size_t{0})) % (std::max)(Frames(character).size(), std::size_t{1});
                    }
                    Sprite(character, placedMatrix, placedColor, own, depth + 1, nested, index, placedClip, placedBlend, drawn);
                }
            }

            const Json& Frames(int sprite) {
                return Timeline(sprite).frames;
            }

            // A sprite with a single action on its last frame plays once and stops there.
            std::size_t NestedFrame(int sprite) {
                if (!source_.settled) return 0;
                const auto& timeline = Timeline(sprite);
                const std::size_t count = timeline.frames.size();
                if (count < 2 || timeline.actionFrames.size() != 1 || *timeline.actionFrames.begin() != count - 1) return 0;
                return count - 1;
            }

            // The given frame of a sprite on the way to a part, or the first that has what the path names next.
            std::size_t FrameToward(int sprite, std::string_view rest, std::size_t frame) {
                const std::string_view next = rest.substr(0, rest.find('/'));
                if (const Part& part = Wanted(); part.inFrame && next == (part.inFrameOver.empty() ? rest : part.inFrameOver)) return part.inFrame;
                const Json& frames = Frames(sprite);
                const auto has = [next](const Json& each) { return std::any_of(each.begin(), each.end(), [next](const Json& placed) { return NameOf(placed) == next; }); };
                if (frame < frames.size() && has(frames[frame])) return frame;
                const auto found = std::find_if(frames.begin(), frames.end(), has);
                return found == frames.end() ? frame : static_cast<std::size_t>(found - frames.begin());
            }

            struct TimelineData {
                Json frames;
                std::set<std::size_t> actionFrames;
            };

            const TimelineData& Timeline(int sprite) {
                if (const auto known = timelines_.find(sprite); known != timelines_.end()) return known->second;

                Json params = at_;
                params["sprite"] = sprite;
                const auto reply = call_("swf.timeline", params);
                TimelineData read;
                read.frames = reply.error.empty() ? reply.result.value("frames", Json::array()) : Json::array();
                if (reply.error.empty()) {
                    for (const Json& action : reply.result.value("actions", Json::array())) {
                        if (action.is_object() && action.value("frame", -1) >= 0) {
                            read.actionFrames.insert(action.value("frame", std::size_t{0}));
                        }
                    }
                }
                return timelines_[sprite] = std::move(read);
            }

            const GameFiles::Call& call_;
            const Json& at_;
            const std::map<int, SwfCharacterInfo>& characters_;
            const Source& source_;
            const SwfShapes::Movie& shapes_;
            std::map<int, TimelineData> timelines_;
            int part_ = -1;
            std::size_t partFrame_ = 0;
            std::size_t partFrames_ = 0;
        };

        // Reads the export directly when GamePackage can open the UPK, otherwise falls back to UpkTool.
        std::optional<std::size_t> MovieIndex(const GameFiles::Call& call, const std::filesystem::path& path, std::string_view movie) {
            GamePackage::Package package;
            if (package.Open(path)) return FindExport(package, movie);

            const auto found = call("workspace.search", {{"query", movie}, {"class", "swfmovie"}, {"exact", true}});
            if (!found.error.empty()) return std::nullopt;

            const std::string file = "\\" + Text::Lower(GameFiles::Utf8(path.filename()));
            for (const Json& hit : found.result.value("results", Json::array())) {
                if (Text::SameName(hit.value("object", std::string()), movie) && Text::Lower(hit.value("path", std::string())).ends_with(file)) {
                    return hit.value("index", std::size_t{0});
                }
            }
            return std::nullopt;
        }

        int PlacedSprite(const GameFiles::Call& call, Json at, int sprite, std::string_view name) {
            at["sprite"] = sprite;
            const auto reply = call("swf.timeline", at);
            if (!reply.error.empty()) return -1;

            const Json frames = reply.result.value("frames", Json::array());
            if (frames.empty() || !frames[0].is_array()) return -1;

            for (const Json& placed : frames[0]) {
                if (NameOf(placed) == name) return placed.value("character", -1);
            }
            return -1;
        }

        int ResolveRootSprite(const GameFiles::Call& call, const Json& at, const SwfMetadata& meta, const Source& source) {
            int root = meta.namedSprite;
            for (std::size_t from = 0; root >= 0 && from < source.below.size();) {
                const std::size_t slash = source.below.find('/', from);
                const std::string_view name = source.below.substr(from, slash == std::string_view::npos ? std::string_view::npos : slash - from);
                root = PlacedSprite(call, at, root, name);
                from = slash == std::string_view::npos ? source.below.size() : slash + 1;
            }
            return root;
        }

        bool DecodePngRgba(std::span<const std::uint8_t> bytes, unsigned& width, unsigned& height, std::vector<std::uint8_t>& rgba) {
#ifdef _WIN32
            using Microsoft::WRL::ComPtr;
            ComPtr<IWICImagingFactory> factory;
            if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) return false;

            ComPtr<IWICStream> stream;
            ComPtr<IWICBitmapDecoder> decoder;
            ComPtr<IWICBitmapFrameDecode> frame;
            ComPtr<IWICFormatConverter> converter;
            UINT w = 0;
            UINT h = 0;
            if (FAILED(factory->CreateStream(&stream)) || FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(bytes.data()), static_cast<DWORD>(bytes.size()))) || FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) || FAILED(decoder->GetFrame(0, &frame)) || FAILED(factory->CreateFormatConverter(&converter)) ||
                FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) || FAILED(converter->GetSize(&w, &h)) || !w || !h) {
                return false;
            }

            rgba.resize(static_cast<std::size_t>(w) * h * 4);
            if (FAILED(converter->CopyPixels(nullptr, w * 4, static_cast<UINT>(rgba.size()), rgba.data()))) {
                rgba.clear();
                return false;
            }
            width = w;
            height = h;
            return true;
#else
            Mip decoded = DecodePixels(bytes.data(), bytes.size());
            if (decoded.rgba.empty()) return false;
            width = decoded.width;
            height = decoded.height;
            rgba = std::move(decoded.rgba);
            return true;
#endif
        }

        std::vector<Layer> FilledSprite(const GameFiles::Call& call, const std::filesystem::path& package, const SwfMetadata& meta, int sprite, const std::string& texture) {
            const auto found = meta.characters.find(sprite);
            if (found == meta.characters.end() || !found->second.rect) return {};

            const auto& rect = *found->second.rect;
            Layer layer{rect[0], rect[1], rect[2], rect[3]};
            if (layer.width <= 0 || layer.height <= 0) return {};

            const auto png = call("texture.preview", {{"path", GameFiles::Utf8(package)}, {"object", texture}});
            if (!png.error.empty() || png.payloads.empty()) return {};

            if (!DecodePngRgba(png.payloads[0], layer.pixelWidth, layer.pixelHeight, layer.rgba)) return {};

            std::vector<Layer> layers;
            layers.push_back(std::move(layer));
            return layers;
        }

        std::optional<std::map<int, SwfShapes::Bitmap>> LoadBitmaps(const std::filesystem::path& packagePath, const SwfShapes::Movie& shapes, const std::vector<Item>& items, const std::map<int, SwfImageInfo>& declared) {
            std::map<int, std::string> wanted;
            for (const Item& item : items) {
                for (const int bitmap : shapes.BitmapsOf(item.shape)) {
                    if (const auto found = declared.find(bitmap); found != declared.end()) {
                        wanted[bitmap] = found->second.texture;
                    }
                }
            }

            std::vector<std::string> names;
            names.reserve(wanted.size());
            for (const auto& [bitmap, texture] : wanted) {
                names.push_back(texture);
            }

            auto textures = GamePackage::ReadTextures(packagePath, names);
            std::map<int, SwfShapes::Bitmap> bitmaps;
            for (const auto& [bitmap, texture] : wanted) {
                const auto found = textures.find(texture);
                if (found == textures.end()) return std::nullopt;
                const SwfImageInfo& size = declared.at(bitmap);
                const float declaredWidth = size.width > 0 ? size.width : static_cast<float>(found->second.width);
                const float declaredHeight = size.height > 0 ? size.height : static_cast<float>(found->second.height);
                bitmaps[bitmap] = {found->second.width, found->second.height, declaredWidth, declaredHeight, std::move(found->second.pixels)};
            }
            return bitmaps;
        }

        std::optional<Layer> RenderLayer(const SwfShapes::Movie& shapes, const std::map<int, SwfShapes::Bitmap>& bitmaps, const Source& source, const std::tuple<int, int, int>& key, const std::vector<const Item*>& items) {
            constexpr float Margin = 2.0f;
            constexpr float LargestSide = 4096.0f;

            float minX = 1e9f;
            float minY = 1e9f;
            float maxX = -1e9f;
            float maxY = -1e9f;
            for (const Item* item : items) {
                const auto bounds = shapes.Bounds(item->shape, item->ratio);
                if (!bounds) continue;
                const auto [left, top, right, bottom] = Transformed(*bounds, item->matrix);
                float across = 0;
                float down = 0;
                if (item->blend.glows) {
                    for (const SwfShapes::Glow& glow : *item->blend.glows) {
                        across += glow.blurX * 0.5f + std::abs(glow.right);
                        down += glow.blurY * 0.5f + std::abs(glow.down);
                    }
                }
                minX = (std::min)(minX, left - across);
                maxX = (std::max)(maxX, right + across);
                minY = (std::min)(minY, top - down);
                maxY = (std::max)(maxY, bottom + down);
            }
            if (maxX <= minX || maxY <= minY) return std::nullopt;

            Layer layer;
            std::tie(layer.part, layer.frame, layer.index) = key;
            layer.clip = items.front()->clip;
            layer.left = std::floor(minX - Margin);
            layer.top = std::floor(minY - Margin);
            layer.width = std::ceil(maxX + Margin) - layer.left;
            layer.height = std::ceil(maxY + Margin) - layer.top;

            if (layer.part >= 0 && std::next(source.parts.begin(), layer.part)->outlines) {
                for (const Item* item : items) {
                    auto outlines = shapes.Outlines(item->shape, item->matrix, item->color, item->ratio);
                    layer.outlines.insert(layer.outlines.end(), std::make_move_iterator(outlines.begin()), std::make_move_iterator(outlines.end()));
                }
                if (layer.outlines.empty()) return std::nullopt;
                return layer;
            }

            layer.width = (std::min)(layer.width, LargestSide / source.pixelsPerUnit);
            layer.height = (std::min)(layer.height, LargestSide / source.pixelsPerUnit);
            layer.pixelWidth = static_cast<unsigned>(std::lround(layer.width * source.pixelsPerUnit));
            layer.pixelHeight = static_cast<unsigned>(std::lround(layer.height * source.pixelsPerUnit));

            const bool added = layer.part >= 0 && std::next(source.parts.begin(), layer.part)->added;
            const float k = source.pixelsPerUnit;
            const Matrix toLayer{k, 0, 0, k, -layer.left * k, -layer.top * k};
            SwfShapes::Canvas canvas(layer.pixelWidth, layer.pixelHeight);
            for (auto item = items.begin(); item != items.end();) {
                const auto* glows = (*item)->blend.glows;
                SwfShapes::Canvas together(glows ? layer.pixelWidth : 0, glows ? layer.pixelHeight : 0);
                SwfShapes::Canvas& onto = glows ? together : canvas;
                for (; item != items.end() && (*item)->blend.glows == glows; ++item) {
                    onto.Draw(shapes, (*item)->shape, toLayer * (*item)->matrix, (*item)->color, bitmaps, (*item)->ratio, added || (*item)->blend.added);
                }
                if (!glows) continue;
                for (const SwfShapes::Glow& glow : *glows) {
                    together.DrawGlow(glow, k);
                }
                canvas.DrawOver(together);
            }
            layer.rgba = canvas.Rgba();
            return layer;
        }

    } // namespace

    std::filesystem::path PathFromUtf8(std::string_view utf8) {
        return std::filesystem::path(std::u8string(utf8.begin(), utf8.end()));
    }

    std::optional<std::size_t> FindExport(const GamePackage::Package& package, std::string_view objectPath) {
        for (std::size_t index = 0; index < package.exports.size(); ++index) {
            if (Text::SameName(package.ObjectPath(package.exports[index]), objectPath)) return index;
        }
        return std::nullopt;
    }

    std::optional<SwfMetadata> ReadSwfMetadata(const GameFiles::Call& call, const Json& movieAt, std::string_view spriteName, std::string_view textureGroup) {
        const auto tree = call("swf.tree", {{"path", movieAt["path"]}, {"index", movieAt["index"]}, {"limit", 100000}});
        const auto info = call("swf.info", movieAt);
        if (!tree.error.empty() || !info.error.empty()) return std::nullopt;

        SwfMetadata meta;
        for (const Json& character : tree.result.value("characters", Json::array())) {
            const int id = character.value("id", -1);
            SwfCharacterInfo entry;
            entry.kind = character.value("kind", std::string());
            entry.deps = character.value("deps", std::vector<int>{});
            if (character.contains("rect") && character["rect"].is_object()) {
                const Json& rect = character["rect"];
                entry.rect = {rect.value("x", 0.0f), rect.value("y", 0.0f), rect.value("w", 0.0f), rect.value("h", 0.0f)};
            }
            for (const Json& name : character.value("names", Json::array())) {
                if (name.is_string() && name.get_ref<const std::string&>() == spriteName) meta.namedSprite = id;
            }
            meta.characters.emplace(id, std::move(entry));
        }

        for (const Json& image : info.result.value("images", Json::array())) {
            const std::string file = image.value("fileName", std::string());
            if (file.empty()) continue;
            const std::string stem = GameFiles::Utf8(PathFromUtf8(file).stem());
            meta.images[image.value("id", -1)] = {Text::Lower(std::string(textureGroup) + stem), image.value("width", 0.0f), image.value("height", 0.0f)};
        }
        return meta;
    }

    std::vector<Layer> Read(const GameFiles::Call& call, const std::filesystem::path& hudPackage, Art art) {
        const Source& source = Sources[static_cast<std::size_t>(art)];
        const std::filesystem::path packagePath = source.package ? hudPackage.parent_path() / source.package : hudPackage;
        const std::optional<std::size_t> movie = MovieIndex(call, packagePath, source.movie);
        if (!movie) return {};

        const Json at{{"path", GameFiles::Utf8(packagePath)}, {"index", *movie}};
        struct Closer {
            const GameFiles::Call& call;
            const Json& at;
            ~Closer() {
                call("package.close", {{"path", at["path"]}});
            }
        } closer{call, at};

        const auto bytes = call("swf.bytes", at);
        if (!bytes.error.empty() || bytes.payloads.empty()) return {};

        const SwfShapes::Movie shapes(bytes.payloads[0]);
        const auto meta = ReadSwfMetadata(call, at, source.sprite, source.textureGroup);
        if (!meta) return {};

        const int root = ResolveRootSprite(call, at, *meta, source);
        if (root < 0) return {};

        if (!source.fill.empty()) {
            return FilledSprite(call, packagePath, *meta, root, std::string(source.textureGroup) + std::string(source.fill));
        }

        Walk walk(call, at, meta->characters, source, shapes);
        if (!source.partsOnly) walk.Root(root);
        for (int part = 0; part < static_cast<int>(source.parts.size()); ++part) {
            const Part& wanted = *std::next(source.parts.begin(), part);
            const std::size_t frames = (std::min)(walk.Root(root, part, 0), wanted.mostFrames);
            if (wanted.everyFrame) {
                for (std::size_t frame = wanted.everyNth; frame < frames; frame += wanted.everyNth) {
                    walk.Root(root, part, frame);
                }
            }
        }
        if (walk.items.empty()) return {};

        const auto bitmaps = LoadBitmaps(packagePath, shapes, walk.items, meta->images);
        if (!bitmaps) return {};

        std::map<std::tuple<int, int, int>, std::vector<const Item*>> byLayer;
        for (const Item& item : walk.items) {
            const int index = item.index >= 0 ? item.index : !source.apart.empty() && Below(item.path, source.apart) ? 0 : -1;
            byLayer[{item.part, item.frame, index}].push_back(&item);
        }

        std::vector<Layer> layers;
        for (const auto& [key, items] : byLayer) {
            if (auto layer = RenderLayer(shapes, *bitmaps, source, key, items)) {
                layers.push_back(std::move(*layer));
            }
        }
        return layers;
    }

} // namespace MatchLedger::MovieArt
