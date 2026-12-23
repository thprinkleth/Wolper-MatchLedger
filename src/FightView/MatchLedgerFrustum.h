#pragma once

#include <algorithm>
#include <array>
#include "Support/MatchLedgerMath.h"

namespace MatchLedger {
    // What a camera sees, by its world-to-clip matrix and in that matrix's world.
    class Frustum {
    public:
        explicit Frustum(const float (&worldToClip)[4][4]) {
            const auto plane = [&m = worldToClip](int row, float sign, int other) {
                Plane made{{m[row][0] + sign * m[other][0], m[row][1] + sign * m[other][1], m[row][2] + sign * m[other][2]}, m[row][3] + sign * m[other][3]};
                const float length = Math::Length(made.normal);
                if (length <= 0) return made;
                return Plane{made.normal * (1 / length), made.offset / length};
            };

            planes_ = {plane(3, 1, 0), plane(3, -1, 0), plane(3, 1, 1), plane(3, -1, 1), plane(2, 0, 0), plane(3, -1, 2)};
        }

        // Whether any of a sphere can be in the picture.
        [[nodiscard]] bool Sees(Math::Vec3 center, float radius) const {
            return std::all_of(planes_.begin(), planes_.end(), [&](const Plane& plane) { return Math::Dot(plane.normal, center) + plane.offset >= -radius; });
        }

    private:
        struct Plane {
            Math::Vec3 normal;
            float offset = 0;
        };

        std::array<Plane, 6> planes_;
    };
} // namespace MatchLedger
