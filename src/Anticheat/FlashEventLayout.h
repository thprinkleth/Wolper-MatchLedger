#pragma once

#include <array>
#include <cstdint>

namespace LocalAnticheat::FlashEventLayout {
    inline constexpr std::uint32_t kDecoderVersion = 7;
    inline constexpr int kRingSize = 32;
    inline constexpr std::uint32_t kSlotMask = 0x000000FFu;
    inline constexpr std::uint32_t kModeMask = 0x0000FF00u;
    inline constexpr std::uint32_t kEventMask = 0x00FF0000u;
    inline constexpr std::uint32_t kExtraMask = 0xFF000000u;
    inline constexpr unsigned kModeShift = 8u;
    inline constexpr unsigned kEventShift = 16u;
    inline constexpr unsigned kExtraShift = 24u;
    inline constexpr float kCooldownRangeSeconds = 30.0f;

    // Recovered from the current native FlashEventUpdate implementation and
    // its matching producers. The decoder must fail closed if these values are
    // changed or cannot be used as one complete layout.
    inline constexpr int kVerifiedStartFire = 0x12;
    inline constexpr int kVerifiedStopFire = 0x08;
    inline constexpr int kVerifiedFire = 0x03;
    inline constexpr int kVerifiedFireNoSim = 0x11;
    inline constexpr int kVerifiedFireMulti = 0x14;
    inline constexpr int kVerifiedInterrupt = 0x07;
    inline constexpr int kVerifiedInterruptAlternate = 0x18;
    inline constexpr int kVerifiedReload = 0x58;
    inline constexpr int kVerifiedCooldown = 0x05;
    inline constexpr int kVerifiedCooldownComplete = 0x06;
    inline constexpr int kVerifiedSuccessfulHit = 0x04;

    // FlashFire stores (socket << 16) | (equip slot << 8) | successful.
    // FlashSuccessfulHit stores the low seven FExtraDamageInfo bits, including
    // bHeadShot at bit one, in the parallel fire-info entry.
    inline constexpr std::uint32_t kVerifiedSuccessMask = 0x00000001u;
    inline constexpr std::uint32_t kVerifiedHeadshotMask = 0x00000002u;

    inline constexpr std::uint64_t kInstantHitMatchMaximumEvents = 32;
    inline constexpr double kInstantHitMatchMaximumSeconds = 1.0;
    inline constexpr std::uint64_t kProjectileHitMatchMaximumEvents = 256;
    inline constexpr double kProjectileHitMatchMaximumSeconds = 10.0;

    // Product-local telemetry scope. Movement event 0x35 and equip points
    // outside this list are intentionally discarded before device resolution
    // or any other expensive decoding work.
    inline constexpr int kIgnoredMovementEvent = 0x35;
    inline constexpr std::array<int, 21> kTrackedEquipPoints = {
        1, 2, 3, 4, 5, 8, 9, 10, 11, 12, 14, 16, 18, 19, 20, 21, 22, 24, 26, 28, 29,
    };

    constexpr bool IsTrackedEquipPoint(const int slot) {
        for (const int tracked : kTrackedEquipPoints) {
            if (tracked == slot) return true;
        }
        return false;
    }

    constexpr bool ShouldObserveEvent(const int slot, const int eventCode) {
        return eventCode != kIgnoredMovementEvent && IsTrackedEquipPoint(slot);
    }
} // namespace LocalAnticheat::FlashEventLayout
