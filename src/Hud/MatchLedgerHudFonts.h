#pragma once

#include <cstdint>

struct ImFont;

// HUD fonts extracted at run time from GFxFonts.upk (gfxfontlib) and synthesized as TrueType for ImGui.
namespace MatchLedger::HudFonts {

    enum class Face : std::uint8_t {
        SemiBold, // $MontserratSemiBold
        Regular,  // $MontserratRegular
        Timer,    // $Monotserrat (fixed-width ability cooldown digits)
        Count
    };

    // Any thread. Starts reading the fonts once.
    void Request();

    // Presentation thread only (within an ImGui frame). Null until read or on failure.
    ImFont* Get(Face face);

} // namespace MatchLedger::HudFonts
