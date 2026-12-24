#pragma once

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <optional>
#include <span>
#include "Model/MatchLedgerStreams.h"

namespace MatchLedger {
    // One picture of the recording player's own camera.
    struct OwnView {
        double x = 0;
        double y = 0;
        double z = 0;
        float yaw = 0; // Beside the recorded aim unless OwnCameraWholeTurn, in AimUnitsPerTurn.
        float pitch = 0;
        float roll = 0;
        float fieldOfView = 0; // Across, in degrees.
        std::uint8_t target = NoStreamPlayer;
        std::uint8_t flags = 0;
    };

    // Picks the pictures to keep of a camera. All that is left out lies on the straight way between two kept ones, as near as
    // anyone could see.
    class CameraPath {
    public:
        // Hands `keep` each record that is settled, with its time apart, on the clock `at` is on. `number` counts the game's
        // pictures, those not looked at too.
        template<class Keep>
        void Add(double at, unsigned number, const OwnView& view, Keep&& keep) {
            constexpr double LongestStretch = 1;
            const Values values = StepsOf(view);
            if (!started_ || view.target != target_ || view.flags != flags_) {
                if (started_ && last_.at > anchor_.at) KeepLast(keep);
                started_ = true;
                target_ = view.target;
                flags_ = view.flags;
                last_ = {at, values, number};
                KeepLast(keep);
                return;
            }
            if (!(at > last_.at)) return;

            Picture next{at, values, number};
            for (std::size_t field = FirstTurn; field < FirstTurn + 3; ++field)
                next.values[field] = last_.values[field] + std::remainder(values[field] - last_.values[field], double{AimUnitsPerTurn});
            if (!Straight(next)) KeepLast(keep);
            Narrow(next);
            last_ = next;
            if (at - anchor_.at >= LongestStretch) KeepLast(keep);
        }

    private:
        static constexpr std::size_t Fields = 7, FirstTurn = 3;
        using Values = std::array<double, Fields>;

        // How far off the way a picture may lie: a unit, two hundredths of a degree and as little of the view's width.
        static constexpr Values Allowed{4, 4, 4, 4, 4, 4, 5};

        struct Picture {
            double at = 0;
            Values values{};
            unsigned number = 0;
        };

        static Values StepsOf(const OwnView& view) {
            constexpr double PerUnit = OwnCameraRecord::StepsPerUnit;
            return {view.x * PerUnit, view.y * PerUnit, view.z * PerUnit, view.yaw, view.pitch, view.roll, view.fieldOfView * OwnCameraRecord::StepsPerDegree};
        }

        template<class Keep>
        void KeepLast(Keep&& keep) {
            const auto whole = [&](std::size_t field) { return static_cast<std::int32_t>(std::lround(last_.values[field])); };
            const auto turn = [&](std::size_t field) { return static_cast<std::int16_t>(whole(field) & 0xffff); };
            OwnCameraRecord record{0, whole(0), whole(1), whole(2), turn(3), turn(4), turn(5)};
            record.fieldOfView = static_cast<std::uint16_t>(std::clamp(whole(6), 0, 0xffff));
            record.target = target_;
            record.flags = flags_;
            if (last_.at - counted_.at >= 1) {
                record.frames = static_cast<std::uint16_t>((std::min)(last_.number - counted_.number, 0xffffu));
                counted_ = last_;
            }
            keep(last_.at, record);

            anchor_ = last_;
            lowest_.fill(-DBL_MAX);
            highest_.fill(DBL_MAX);
        }

        bool Straight(const Picture& next) const {
            for (std::size_t field = 0; field < Fields; ++field) {
                const double rate = (next.values[field] - anchor_.values[field]) / (next.at - anchor_.at);
                if (rate < lowest_[field] || rate > highest_[field]) return false;
            }
            return true;
        }

        void Narrow(const Picture& next) {
            const double seconds = next.at - anchor_.at;
            for (std::size_t field = 0; field < Fields; ++field) {
                const double way = next.values[field] - anchor_.values[field];
                lowest_[field] = (std::max)(lowest_[field], (way - Allowed[field]) / seconds);
                highest_[field] = (std::min)(highest_[field], (way + Allowed[field]) / seconds);
            }
        }

        bool started_ = false;
        std::uint8_t target_ = NoStreamPlayer;
        std::uint8_t flags_ = 0;
        Picture anchor_; // The last one kept.
        Picture last_;
        Picture counted_; // The last one kept with a number of frames.
        Values lowest_{}; // The rates of change that still pass everything since the anchor near enough.
        Values highest_{};
    };

    // What that camera showed at the clock. None where it wasn't kept.
    inline std::optional<OwnView> OwnViewAt(std::span<const OwnCameraRecord> records, float clock) {
        constexpr float LongestStretch = 1.5f;
        const auto after = std::upper_bound(records.begin(), records.end(), clock, [](float at, const OwnCameraRecord& record) { return at < record.at; });
        if (after == records.begin() || after == records.end()) return std::nullopt;
        const OwnCameraRecord &from = after[-1], &to = *after;
        if (to.at - from.at > LongestStretch) return std::nullopt;

        const float share = from.target == to.target && from.flags == to.flags ? (clock - from.at) / (to.at - from.at) : 0;
        const auto between = [share](std::int32_t a, std::int32_t b) { return a + static_cast<double>(b - a) * share; };
        const auto turn = [share](std::int16_t a, std::int16_t b) { return static_cast<float>(a) + static_cast<float>(static_cast<std::int16_t>(b - a)) * share; };
        constexpr double Unit = 1 / static_cast<double>(OwnCameraRecord::StepsPerUnit);
        OwnView view{between(from.x, to.x) * Unit, between(from.y, to.y) * Unit, between(from.z, to.z) * Unit, turn(from.yaw, to.yaw), turn(from.pitch, to.pitch), turn(from.roll, to.roll)};
        view.fieldOfView = static_cast<float>(between(from.fieldOfView, to.fieldOfView)) / OwnCameraRecord::StepsPerDegree;
        view.target = from.target;
        view.flags = from.flags;
        return view;
    }
} // namespace MatchLedger
