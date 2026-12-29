#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "Assets/MatchLedgerGameFiles.h"
#include "Hud/MatchLedgerSwfShapes.h"

namespace GamePackage {
    class Package;
}

// Rasterized layers and vector outlines read from the game's own HUD SWF movies at run time.
namespace MatchLedger::MovieArt {

    enum class Art : std::uint8_t {
        SniperScope,
        OwlScope,
        DamageMarks,
        CastBar,
        Binoculars,
        SevenUlt,
        PlayOfTheGame,
        ChampionFrame,
        Moonlight,
        SkillStates,
        Energy,
        ShieldBar,
        HoldBar,
        StackPips,
        ManaBar,
        ManaPips,
        Throws,
        FamiliarSpray,
        AcidJuice,
        PlayerMarks,
        WorldSigns,
        ThreatArrow,    // Red, yellow and white, of the first of UIHudCenter's Projectiles.
        ValentinaScope, // SniperScope's parts in the look of one of Kinessa's skins, which has no pins.
        AtlasUlt,
        Count
    };

    // UIHudSniper's marks, its darkened rim and the outlines of its bullets drawn as the movie's base. A bullet's frames
    // show one to four of its rounds.
    namespace SniperParts {
        enum : int {
            Pins0,
            Pins1,
            Pins2,
            Pins3,
            Frame,
            Bullet0,
            Bullet1,
            Bullet2,
            Bullet3,
            Bullet4,
            Bullet5,
            ChargeLeft0,
            ChargeLeft1,
            ChargeLeft2,
            ChargeLeft3,
            ChargeRight0,
            ChargeRight1,
            ChargeRight2,
            ChargeRight3,
            Ready,
            Count
        };
    } // namespace SniperParts

    namespace BinocularsParts {
        enum : int {
            Notches,
            HeadingMeter,
            BarrageFrame0,
            BarrageFrame1,
            BarrageFrame2,
            InnerArrow0,
            OuterArrow0,
            InnerArrow1,
            OuterArrow1,
            InnerArrow2,
            OuterArrow2,
            InnerArrow3,
            OuterArrow3,
            Reticule,
            Refire,
            DurationMeter,
            DurationMeterCap,
            Count
        };
    } // namespace BinocularsParts

    namespace SevenParts {
        enum : int {
            Shadow,
            CircleTarget,
            Eye,
            Fire2,
            Fire1,
            Fire0,
            Count
        };
    } // namespace SevenParts

    namespace PlayOfTheGameParts {
        enum : int {
            Band,
            Portrait,
            Count
        };
    } // namespace PlayOfTheGameParts

    // UIHudIo's crescent, its backdrop drawn as the movie's base: the bar, and the threshold the bar has to reach before a
    // heal can start, which pulses white under it.
    namespace MoonlightParts {
        enum : int {
            Bar,
            Threshold,
            Count
        };
    } // namespace MoonlightParts

    // What an ability square of UIHudSkills shows over its icon, as the ultimate's places it: the shine as it gets ready, the
    // ring that turns while it is in use, and the red over one that can't be used.
    namespace SkillStatesParts {
        enum : int {
            Ready,
            Active,
            Shadow,
            Count
        };
    } // namespace SkillStatesParts

    // UIHudKoga's three boxes of energy, each empty and full, with its fill and the white pulse as it gets full. The flicker
    // and the light at the end of what is in a box, while it fills and once it is full, are the first box's.
    namespace EnergyParts {
        enum : int {
            Box0,
            Fill0,
            Pulse0,
            Box1,
            Fill1,
            Pulse1,
            Box2,
            Fill2,
            Pulse2,
            FillingFlicker,
            FillingLight,
            FullFlicker,
            FullLight,
            Count
        };
    } // namespace EnergyParts

    // UIHudCenter's FernandoShield, which its VanguardShield is alike in all but when each part shows: the frame, whole and
    // broken, the broken shield beside it, the white behind the bar where the shield was just hit, and the bar, whole and
    // broken. TorvaldShield's have one look each.
    namespace ShieldBarParts {
        enum : int {
            Frame,
            BrokenSign,
            Damage,
            Shield,
            TorvaldFrame,
            TorvaldDamage,
            TorvaldShield,
            Count
        };
    } // namespace ShieldBarParts

    // UIHudVatu's bar, its trough and backdrop drawn as the movie's base. What the game plays over a full one is left out.
    namespace HoldBarParts {
        enum : int {
            Fill,
            Count
        };
    } // namespace HoldBarParts

    // UIHudVora's: the frame that burns while she has every stack, and each stack's pip, empty and full, with the full one's
    // pop.
    namespace StackPipsParts {
        enum : int {
            Activated,
            Pip0,
            Pop0,
            Pip1,
            Pop1,
            Pip2,
            Pop2,
            Pip3,
            Pop3,
            Pip4,
            Pop4,
            Count
        };
    } // namespace StackPipsParts

    // UIHudImani's two arcs, each with its trough: her mana, white while her next shot is free, and the time left in her
    // dragon.
    namespace ManaBarParts {
        enum : int {
            Trough,
            Mana,
            Free,
            DragonTrough,
            Dragon,
            Count
        };
    } // namespace ManaBarParts

    // UIHudSaati's eight pips, each empty and full, with the full one's pop, then the three shots of her ultimate: each one
    // there, spent, spent just now, gone and just come.
    namespace ManaPipsParts {
        enum : int {
            Pip0,
            Pop0,
            Pip1,
            Shot0 = 16,
            Spent0,
            Fired0,
            Gone0,
            Come0,
            Shot1,
            Count = 31
        };
    } // namespace ManaPipsParts

    // UIHudTiberius's five throws: the lights behind one that is left, of which the first has two, the ring round it with its
    // edge, which the time left keeps, the blade, and the blade once it is thrown.
    namespace ThrowsParts {
        enum : int {
            SecondLight,
            Light0,
            Ring0,
            Edge0,
            Blade0,
            Thrown0,
            Light1,
            Count = 26
        };
    } // namespace ThrowsParts

    // UIHudMoji's and UIHudYagorath's crescent: its backdrop, what pulses white under the bar, the bar, what rises in it, and
    // the light round the crosshair in Yagorath's ultimate.
    namespace SprayBarParts {
        enum : int {
            Backdrop,
            Threshold,
            Bar,
            Bubbles,
            UltFire,
            Count
        };
    } // namespace SprayBarParts

    // The first of UIHudSkills's signs beside the player's panel: a frame for each kind of mark, in the order of
    // TgPawn.HudSkillsMarkTypes. What moves in them has parts of its own: Lillith's two, on opponents and on teammates, and
    // the flames of Omen's and Seris's.
    namespace PlayerMarksParts {
        enum : int {
            Sign,
            LillithEnemy,
            LillithAlly,
            OmenFlames,
            SerisFlames,
            Count
        };
    } // namespace PlayerMarksParts

    // UIWorldOverlay's sign over a deployable: the ring and the pointer under it, white, lit and red, the disc in its owner's,
    // their teammates' and opponents' colour and the yellow and white ones of a threat's sign, and the icons, white to be
    // tinted, and those of an opponent's. Then the shape of the shell over where one of Viktor's Barrage is to land, white too.
    namespace WorldSignsParts {
        enum : int {
            Pointer,
            RightArc,
            TopArc,
            LeftArc,
            Disc,
            Icon,
            OpponentsIcon,
            Shell,
            Count
        };
    } // namespace WorldSignsParts

    // UIHudAtlas's three shots, each left and spent, and the ring round the crosshair that the time left keeps.
    namespace AtlasUltParts {
        enum : int {
            Shot0,
            Time = 3,
            Count
        };
    } // namespace AtlasUltParts

    using SwfShapes::Outline;

    // One movie layer in stage pixels, either rasterized RGBA8 (straight alpha, top to bottom) or vector outlines.
    struct Layer {
        float left = 0;
        float top = 0;
        float width = 0;
        float height = 0;
        int index = -1;
        int part = -1;
        int frame = 0;
        std::optional<std::array<float, 4>> clip;
        unsigned pixelWidth = 0;
        unsigned pixelHeight = 0;
        std::vector<std::uint8_t> rgba;
        std::vector<Outline> outlines;
    };

    struct SwfImageInfo {
        std::string texture;
        float width = 0;
        float height = 0;
    };

    struct SwfCharacterInfo {
        std::string kind;
        std::vector<int> deps;
        std::optional<std::array<float, 4>> rect;
    };

    struct SwfMetadata {
        int namedSprite = -1;
        std::map<int, SwfCharacterInfo> characters;
        std::map<int, SwfImageInfo> images;
    };

    // Converts a UTF-8 string into a filesystem path without relying on the active ANSI code page.
    std::filesystem::path PathFromUtf8(std::string_view utf8);

    // Case-insensitive export lookup by full package object path ("group.object").
    std::optional<std::size_t> FindExport(const GamePackage::Package& package, std::string_view objectPath);

    // Loads swf.tree character metadata and swf.info image texture names for an opened SWF movie export.
    std::optional<SwfMetadata> ReadSwfMetadata(const GameFiles::Call& call, const nlohmann::json& movieAt, std::string_view spriteName, std::string_view textureGroup);

    // Reads and renders art from hudPackage (GameUI_SF.upk) or a sibling package. Empty on failure.
    std::vector<Layer> Read(const GameFiles::Call& call, const std::filesystem::path& hudPackage, Art art);

} // namespace MatchLedger::MovieArt
