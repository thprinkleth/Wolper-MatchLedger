#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>
#include "src/Game/GamePackage.h"

// What a time-varying material instance (MaterialInstanceTimeVarying) changes in its material as it ages: how a decal
// spreads, burns out and fades.
namespace MatchLedger::MaterialCurves {
    using Value = std::array<float, 4>; // A scalar's in each of the four.

    struct Key {
        enum class Mode : std::uint8_t {
            Linear,
            Curve,
            Constant
        };

        float in = 0;
        Value out{}, arrive{}, leave{};
        Mode mode = Mode::Linear;
    };

    struct Parameter {
        std::string name;
        Value value{};         // Without keys, what it always is.
        std::vector<Key> keys; // In order of time.
        float cycle = 0;       // Seconds once through, 0 for as far as its keys reach.
        float offset = 0;      // Seconds it starts late.
        bool active = false;   // One that isn't waits for a script to start it and leaves its parent's value until then.
        bool loops = false;
        bool shareOfCycle = false; // Its keys stand at shares of the cycle and not at seconds.
    };

    struct Instance {
        std::vector<Parameter> scalars, vectors;
        std::vector<Parameter> colors; // Vectors too, and ahead of `vectors` where both have one.
    };

    // The instance's own, without its parents'.
    Instance Read(const GamePackage::Package& package, const GamePackage::Export& entry, std::span<const std::uint8_t> data);
    // FMaterialInstanceTimeVaryingResource's value for one that has been running this many seconds.
    Value ValueAt(const Parameter& parameter, float age);
} // namespace MatchLedger::MaterialCurves
