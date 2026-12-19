#include "Model/MatchLedgerAim.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace MatchLedger {
    namespace {

        bool Finite(AimVector value) {
            return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
        }

        double Dot(AimVector a, AimVector b) {
            return a.x * b.x + a.y * b.y + a.z * b.z;
        }

        AimVector Subtract(AimVector a, AimVector b) {
            return {a.x - b.x, a.y - b.y, a.z - b.z};
        }

        bool Normalize(AimVector& value) {
            const double length = std::sqrt(Dot(value, value));
            if (!Finite(value) || !std::isfinite(length) || length < 1e-6) return false;
            value = {value.x / length, value.y / length, value.z / length};
            return true;
        }

        unsigned Projectiles(const AimShot& shot) {
            return std::clamp(shot.projectiles, 1u, 64u);
        }

    } // namespace

    AimTarget InterpolateAimTarget(const AimTarget& before, const AimTarget& after, double amount) {
        if (before.player != after.player || !std::isfinite(amount)) return after;
        amount = std::clamp(amount, 0.0, 1.0);

        const auto movement = Subtract(after.centre, before.centre);
        if (!Finite(movement) || std::hypot(movement.x, movement.y, movement.z) > 200.0) return {};

        auto result = after;
        const auto blend = [amount](double a, double b) { return a + (b - a) * amount; };
        result.centre = {blend(before.centre.x, after.centre.x), blend(before.centre.y, after.centre.y), blend(before.centre.z, after.centre.z)};
        result.radius = blend(before.radius, after.radius);
        result.halfHeight = blend(before.halfHeight, after.halfHeight);
        return result;
    }

    int InferAimTarget(AimVector origin, AimVector direction, std::span<const AimTarget> targets) {
        if (!Finite(origin) || !Normalize(direction)) return 0;

        AimVector right{-direction.y, direction.x, 0.0};
        if (!Normalize(right)) return 0;
        const AimVector up{-direction.z * right.y, direction.z * right.x, direction.x * right.y - direction.y * right.x};

        int best = 0;
        double bestScore = (std::numeric_limits<double>::max)();
        double secondScore = bestScore;

        for (const auto& target : targets) {
            if (!target.player || !Finite(target.centre) || !std::isfinite(target.radius) || !std::isfinite(target.halfHeight)) continue;
            if (target.radius < 1.0 || target.radius > 2000.0 || target.halfHeight < 1.0 || target.halfHeight > 2000.0) continue;

            const auto relative = Subtract(target.centre, origin);
            const double depth = Dot(relative, direction);
            if (depth <= target.radius || depth > 50000.0) continue;

            // Project the shot ray onto the target's view-facing plane.
            const double horizontal = -Dot(relative, right) / target.radius;
            const double vertical = -Dot(relative, up) / target.halfHeight;
            if (std::abs(horizontal) > 2.5 || std::abs(vertical) > 2.5) continue;

            const double horizontalGap = (std::max)(0.0, std::abs(horizontal) - 1.0) * target.radius;
            const double verticalGap = (std::max)(0.0, std::abs(vertical) - 1.0) * target.halfHeight;
            // Beyond the body, require a miss within six degrees (tan 6 deg = 0.1051042353) of its edge.
            if (std::hypot(horizontalGap, verticalGap) > depth * 0.1051042353) continue;

            const double score = std::hypot(horizontal, vertical);
            if (score < bestScore) {
                secondScore = bestScore;
                bestScore = score;
                best = target.player;
            } else {
                secondScore = (std::min)(secondScore, score);
            }
        }

        // Overlapping candidates are excluded rather than guessed.
        return best && secondScore - bestScore < 0.4 ? 0 : best;
    }

    AimCounts* AimTracker::FindOrAddTarget(int target) {
        for (auto& [id, counts] : targets_) {
            if (id == target) return &counts;
        }
        if (targets_.size() >= 64) return nullptr;
        if (targets_.capacity() < 16) targets_.reserve(16);
        targets_.emplace_back(target, AimCounts{});
        return &targets_.back().second;
    }

    void AimTracker::Advance(double time) {
        if (!std::isfinite(time)) {
            Break();
            return;
        }

        const auto end = pending_.begin() + static_cast<std::ptrdiff_t>(pendingCount_);
        const auto kept = std::remove_if(pending_.begin(), end, [time](const Pending& pending) { return time < pending.shot.time || time - pending.shot.time > (pending.shot.instant ? 1.0 : 10.0); });
        pendingCount_ = static_cast<std::size_t>(kept - pending_.begin());
    }

    void AimTracker::BreakTarget(int player) {
        const auto end = pending_.begin() + static_cast<std::ptrdiff_t>(pendingCount_);
        const auto kept = std::remove_if(pending_.begin(), end, [player](const Pending& pending) { return pending.target == player; });
        pendingCount_ = static_cast<std::size_t>(kept - pending_.begin());
    }

    void AimTracker::Shot(const AimShot& shot, std::span<const AimTarget> targets) {
        Advance(shot.time);

        const auto end = pending_.begin() + static_cast<std::ptrdiff_t>(pendingCount_);
        const auto kept = std::remove_if(pending_.begin(), end, [&shot](const Pending& pending) { return pending.shot.device == shot.device && (pending.shot.instant || (pending.hit && (pending.feedback >= Projectiles(pending.shot) || shot.time - pending.firstFeedbackTime > 0.15))); });
        pendingCount_ = static_cast<std::size_t>(kept - pending_.begin());

        const int target = std::isfinite(shot.time) && shot.sequence >= 0 && shot.device > 0 ? InferAimTarget(shot.origin, shot.direction, targets) : 0;
        auto* counts = target ? FindOrAddTarget(target) : nullptr;
        if (!counts) {
            Break();
            return;
        }

        ++counts->shots;
        if (shot.instant && !shot.successful) return;

        if (pendingCount_ == pending_.size()) {
            std::move(pending_.begin() + 1, pending_.end(), pending_.begin());
            --pendingCount_;
        }

        pending_[pendingCount_++] = {shot, target};
    }

    void AimTracker::Hit(const AimHit& hit) {
        Advance(hit.time);
        if (!hit.target || hit.device <= 0 || hit.sequence < 0 || !std::isfinite(hit.time)) return;

        Pending* matched = nullptr;
        Pending* oldestUnhit = nullptr;
        Pending* lateHeadPellet = nullptr;
        unsigned lateHeadCandidates = 0;

        for (std::size_t i = 0; i < pendingCount_; ++i) {
            auto& candidate = pending_[i];
            if (candidate.shot.device != hit.device || candidate.shot.mode != hit.mode || candidate.target != hit.target || hit.sequence <= candidate.shot.sequence || hit.sequence - candidate.shot.sequence > (candidate.shot.instant ? 32 : 256)) continue;

            if (!candidate.hit) {
                if (!oldestUnhit) oldestUnhit = &candidate;
                continue;
            }

            if (candidate.shot.instant || (candidate.feedback < Projectiles(candidate.shot) && hit.time - candidate.firstFeedbackTime <= 0.15)) matched = &candidate;
            if (hit.headshot && !candidate.headshot && candidate.feedback < Projectiles(candidate.shot)) {
                lateHeadPellet = &candidate;
                ++lateHeadCandidates;
            }
        }

        if (!matched) matched = oldestUnhit;
        if (!matched && lateHeadCandidates == 1) matched = lateHeadPellet;
        if (!matched) return;

        auto* counts = FindOrAddTarget(matched->target);
        if (!counts) return;

        if (!matched->hit) {
            matched->hit = true;
            matched->firstFeedbackTime = hit.time;
            ++counts->hits;
        }

        ++matched->feedback;
        if (hit.headshot && !matched->headshot) {
            matched->headshot = true;
            ++counts->headshots;
        }
    }

} // namespace MatchLedger
