#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace MatchLedger {
    struct AimVector {
        double x = 0, y = 0, z = 0;
    };

    // Primary fire volleys aimed at one enemy; a shotgun volley counts once,
    // and a hit or headshot once per volley.
    struct AimCounts {
        std::uint64_t shots = 0, hits = 0, headshots = 0;
        AimCounts& operator+=(const AimCounts& other) {
            shots += other.shots;
            hits += other.hits;
            headshots += other.headshots;
            return *this;
        }

        bool operator==(const AimCounts&) const = default;
    };

    // How a player's hits with their primary fire were aimed, each hitting shot counted once.
    struct AimHabits {
        std::uint32_t hits = 0;
        std::uint32_t away = 0;     // The shot went where the view never pointed around it.
        std::uint32_t flicks = 0;   // The view had turned far just before.
        std::uint32_t snaps = 0;    // The view turned there and straight away again.
        std::uint32_t switches = 0; // Right after a hit on someone else, far from it.
        bool operator==(const AimHabits&) const = default;
    };

    struct AimTarget {
        int player = 0;
        AimVector centre;
        double radius = 0, halfHeight = 0;
    };

    AimTarget InterpolateAimTarget(const AimTarget& before, const AimTarget& after, double amount);
    // The enemy a shot ray pointed at, through its body or within six degrees
    // of its edge. Zero when none did, or when two were too close to tell apart.
    int InferAimTarget(AimVector origin, AimVector direction, std::span<const AimTarget> targets);
    struct AimShot {
        std::int64_t sequence = 0;
        double time = 0;
        int device = 0, mode = 0;
        bool successful = false;
        AimVector origin, direction;
        // Only a verified instantaneous mode can report a miss at fire time.
        bool instant = true;
        unsigned projectiles = 1;
    };

    struct AimHit {
        std::int64_t sequence = 0;
        double time = 0;
        int device = 0, mode = 0, target = 0;
        bool headshot = false;
    };

    // One player's shots at enemies. A shot that pointed at no enemy, such as
    // firing around in spawn, is not counted at all.
    class AimTracker {
    public:
        void Reset() {
            targets_.clear();
            pendingCount_ = 0;
        }

        void Shot(const AimShot& shot, std::span<const AimTarget> targets);
        void Hit(const AimHit& hit);
        void Advance(double time);
        // Discontinuities retain totals but never bridge pending shots.
        void Break() {
            pendingCount_ = 0;
        }

        void BreakTarget(int player);
        std::span<const std::pair<int, AimCounts>> Targets() const {
            return targets_;
        }

    private:
        struct Pending {
            AimShot shot;
            int target = 0;
            bool hit = false, headshot = false;
            unsigned feedback = 0;
            double firstFeedbackTime = 0;
        };

        AimCounts* FindOrAddTarget(int target);
        std::vector<std::pair<int, AimCounts>> targets_;
        std::array<Pending, 32> pending_{};
        std::size_t pendingCount_ = 0;
    };
} // namespace MatchLedger
