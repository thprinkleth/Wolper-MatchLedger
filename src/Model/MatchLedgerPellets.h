#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <vector>
#include "Model/MatchLedgerModel.h"

// A volley of pellets (a FireMulti) as every client rebuilds it from what the server sends
// (TgDeviceForm.RecoverFireMultiHitLocations, native): each pellet is turned off the aim by two fractions drawn from a
// stream seeded with the volley's seed, its fire request, and placed within the weapon's spread
// (TgPawn.ModifyAimForDeviceInaccuracy), then carried as far as its range byte says. Engine units.
namespace MatchLedger::Pellets {
    using Randoms = std::array<float, 100>;
    // The fractions the game's spread streams draw from, a table of its executable's, read from the player's own
    // Paladins.exe the first time on the calling thread. Null when it can't be found there.
    const Randoms* ReadRandoms(const std::filesystem::path& executable);
    // Null until ReadRandoms has read them.
    const Randoms* KnownRandoms();

    // A spread tendency curve (CST_SpreadTendency) as cooked: low, high, then an entry a value.
    struct Curve {
        std::vector<float> table;
        float scale = 0, start = 0;
        float At(float t) const;
    };

    struct Spread {
        float accuracy = 1; // TgDevice.GetAccuracy: 1 shoots straight; below, pellets land up to (1 - accuracy) / 2 off the aim.
        // How far out a first fraction puts a pellet, one minus this at it. Without, the fraction itself.
        std::optional<Curve> tendency;
    };

    // Unit directions of a volley's pellets about an aim. Skip is how many pellets earlier volleys drew from a stream with the
    // same seed: the client only seeds its stream again when the seed changes. Without the game's table, fractions of the
    // seed's own stream stand in, spread the same way.
    std::vector<Position> Directions(const Position& aim, std::size_t count, std::int32_t seed, std::size_t skip, const Spread& spread, const Randoms* randoms);
    // How far a pellet went by its range byte: the server cuts the distance to 255ths of the range, and the client
    // places the pellet a 255th short of that and traces on from there.
    double Reach(std::uint8_t packed, float range);
    // How far past that the client's trace looks for what the pellet hit: 64 of those 255ths, as
    // TgDeviceForm.FireMultiUnpacked hands PlayImpactEffects twice the unit and it multiplies by 32.
    double TraceOn(float range);
    // A byte this high is a pellet that hit nothing within the range.
    constexpr std::uint8_t MissedByte = 254;
} // namespace MatchLedger::Pellets
