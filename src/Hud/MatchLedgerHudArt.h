#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "Hud/MatchLedgerMovieArt.h"
#include "ext/imgui/imgui.h"

// Runtime HUD textures and movie layers read from the player's game files and uploaded for ImGui on D3D11.
namespace MatchLedger::HudArt {

    // Width and height are the size it is drawn at, whatever the texture's own.
    struct Picture {
        ImTextureID texture = ImTextureID_Invalid;
        float width = 0;
        float height = 0;

        explicit operator bool() const {
            return texture != ImTextureID_Invalid;
        }
    };

    // Pieces from GameUI_SF's hud.hud movie, and BarFlame from its worldoverlay.
    enum class Piece : std::uint8_t {
        SkillTile,
        SkillFrame,
        UltBase,
        UltFrame,
        SkillPulse,
        UltGlow,
        PlayerFrame,
        PlayerPlate,
        HealthMark,
        ShieldMark,
        TickBlue,
        TickLow, // Comes and goes over the dark one.
        TickLowDark,
        TickShield,
        TickEmpty,
        TickBlood, // The first picture of a loop.
        TickBloodLast = TickBlood + 8,
        ItemFrame,
        ItemRankOn,
        ItemRankOff,
        ItemTrack,
        TeamHealthBlue,
        TeamHealthRed,
        TeamPlateBlue,
        TeamPlateRed,
        TeamHealthTipBlue,
        TeamHealthTipRed,
        UltReadyBlue,
        UltReadyRed,
        UltReadyRing,
        UltReadyGlow,
        ScoreWings,
        ScoreShade,
        CaptureTrack,
        CaptureBlue,
        CaptureRed,
        CapturePoint,
        CapturePointBlue,
        CapturePointRed,
        CaptureTipBlue,
        CaptureTipRed,
        CaptureTipGlowBlue,
        CaptureTipGlowRed,
        PushTrackBlue,
        PushTrackRed,
        PushBlue,
        PushRed,
        PushTip,
        PushTipGlowBlue,
        PushTipGlowRed,
        KillsBoxBlue,
        KillsBoxRed,
        KillsFillBlue,
        KillsFillRed,
        SpectatorBlue,
        SpectatorRed,
        HealGlow,
        HealRing,
        TargetDiamond,
        TargetPlus,
        KasumiBracket,
        JenosBracket,
        StreakFlame,
        StreakGlow,
        PanelStreakGlow,
        BarFlame,
        BleedingSign,
        BurningSign,
        ConfusedSign,
        StunnedSign,
        DisarmedSign,
        FearedSign,
        FrozenSign,
        RootedSign,
        MarkedSign,
        ReducedHealingSign,
        SilencedSign,
        SlowedSign,
        DazedSign,
        PolymorphSign,
        CrippledSign,
        RevealedSign,
        BanishedSign,
        NotifyGlowBlue,
        NotifyGlowRed,
        KillMark,
        HitBearing, // By Playback::HitBearingKind::mark.
        HitBearingLast = HitBearing + 4,
        ObjectivePulse,
        ObjectivePulseBlue,
        ObjectivePulseRed,
        HealthTip,
        HealthTipBlue,
        HealthTipShield,
        HealthTipRed,
        CombatTrack,
        CombatFill,
        CombatSign, // White, for a colour of its own.
        PlainDeathCard,
        KillCross,
        Count
    };

    // Default champion device IDs from game tables for slots not yet seen in the recording.
    struct ChampionDevices {
        int weapon = 0;
        int ultimate = 0;
        int q = 0;
        int f = 0;
        int altFire = 0;
        // What a champion with two stances has in the weapon's and the alternate fire's place in the second one, as Koga's
        // claws and Skewer. Both or neither.
        int secondWeapon = 0;
        int secondAltFire = 0;
        // The share of the most mana they can hold that comes back in a second, before cards and talents.
        float manaPerSecond = 0;
    };

    // Any thread. Queues reads for HUD pieces, champion device mappings, and device/item icons.
    void Request(std::span<const int> champions, std::span<const int> devices, std::span<const int> items);

    // Any thread. All zeros until loaded or if unknown.
    ChampionDevices DevicesOf(int champion);

    // Any thread. Queues reading the DeadPortrait of each champion, given with their name.
    void RequestDeadPortraits(std::span<const std::pair<int, std::string>> champions);

    // Any thread. Queues reading these death cards, by their items.
    void RequestDeathCards(std::span<const int> items);

    // Any thread. Queues reading the art of talents, cards and shop items, from where the loadout catalogue names it.
    void RequestLoadoutArt(std::span<const int> devices);

    // A level's match loading-screen picture, by the level's name as a save keeps it ("sg_jaguarfalls_rework_p"), or -1
    // for one the game shows none for.
    int MapPictureOf(std::string_view level);

    // How much of a map's picture, always without the team colours its sides fade into: a band across its middle for a
    // wide row, or its whole height for a small picture of its own.
    enum class MapCut {
        Band,
        Whole,
    };

    // Any thread. Queues reading these map pictures.
    void RequestMapPictures(std::span<const int> pictures, MapCut cut);

    // Presentation thread only. Counts the times a new graphics device dropped every picture, so that a caller who
    // asks for art once asks again.
    unsigned Resets();

    // Presentation thread only.
    Picture Get(Piece piece);
    Picture DeviceIcon(int device);
    // What a champion's pawn shows in place of a device's icon (TgPawn.GetUISkillIconOverride): that of the change of stance
    // in the second one, Tiberius's recall of his blade, or by `which` VII's weapon in each of its fire modes.
    Picture PawnIcon(int champion, int which = 0);
    Picture ItemIcon(int item);
    // The grey portrait the game shows of a champion who is dead.
    Picture DeadPortrait(int champion);
    // What the game shows somebody of the card their killer picked: the plain one for item 0 and until it is read.
    struct DeathCard {
        Picture art;
        std::string saying; // Up to three lines, with '|' between them.
    };

    DeathCard DeathCardOf(int item);
    // The art at its own aspect, with any letterboxing cut off.
    Picture LoadoutArt(int device);
    Picture MapPicture(int picture, MapCut cut);

    // Draw callbacks: what is drawn between them adds its light to what is under it, the movies' "add" blend.
    // ImDrawCallback_ResetRenderState can't end it, as it would also put the screen's viewport back inside a clip's
    // picture. KillcamLayer runs no callbacks and knows AddBlend by its address. The browser's renderer can't, and blends
    // as usual.
    void AddBlend(const ImDrawList* list, const ImDrawCmd* command);
    void EndAddBlend(const ImDrawList* list, const ImDrawCmd* command);

    // Any thread. Queues rendering a MovieArt asset once.
    void RequestMovieArt(MovieArt::Art art);

    // A rendered MovieArt layer; vector-only layers populate outlines instead of picture.
    struct MovieLayer {
        Picture picture;
        float left = 0;
        float top = 0;
        int index = -1;
        int part = -1;
        int frame = 0;
        std::optional<std::array<float, 4>> clip;
        std::shared_ptr<const std::vector<MovieArt::Outline>> outlines;
    };

    // Presentation thread only. Empty until every layer is ready.
    std::vector<MovieLayer> MovieLayers(MovieArt::Art art);

} // namespace MatchLedger::HudArt
