#pragma once

#include <cmath>

namespace LocalAnticheat::Capture {
    struct FireMode {
        bool valid = false;
        int shotsPerFire = 0;
        int type = -1;
        bool continuous = false;
        bool aoe = false;
        bool fromForm = false;
        float maximumRange = 0.0f;
    };

    inline FireMode DecodeClientFireMode(const int attackType, const bool continuous, const float effectRadius, const float maximumRange) {
        if (!std::isfinite(effectRadius) || effectRadius < 0.0f || !std::isfinite(maximumRange) || maximumRange < 0.0f) return {};

        int type = -1;
        // UTgDeviceFire's native initializer (0x14106d580), mirrored only for
        // unconditional instant/projectile cases. Cosmetic FxInstantFire is
        // not the weapon's fire type; unverified/custom cases stay excluded.
        switch (attackType) {
            case 0x55:
            case 0x271F:
            case 0x2730:
                type = 0;
                break;
            case 0xB1:
            case 0x280B:
                type = 1;
                break;
            default:
                return {};
        }

        return {true, 0, type, continuous, effectRadius > 1.0f, true, maximumRange};
    }
} // namespace LocalAnticheat::Capture
