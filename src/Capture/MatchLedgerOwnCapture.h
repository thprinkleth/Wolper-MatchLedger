#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>
#include "Capture/MatchLedgerGameReads.h"
#include "Model/MatchLedgerCameraPath.h"

namespace MatchLedger {
    // The recording player's own camera, and what their own game does on a key press before the server has answered. Both are
    // read up to 500 times a second and filed with every poll. Seconds are on any steady clock, the same one throughout.
    class OwnCapture {
    public:
        struct Seen {
            const ATgPawn* pawn;
            std::uint8_t slot;
        };

        struct Turn {
            int yaw;
            int pitch;
        };

        void Reset();

        // What to read until the next poll: live objects only. The pawn is their own, null while they have none.
        void Follow(const ATgPlayerCamera* camera, const ATgPawn* pawn, std::span<const Seen> players);

        // Once a game tick. `aim` is where their controller looks, null when it wasn't read.
        void Watch(double seconds, const Turn* aim);

        // `now` is the clock's time of the model's.
        void File(Model& model, double now);

    private:
        // The weapon, the ultimate, Q, F, the second fire and the mount.
        static constexpr std::array<std::uint8_t, 6> Slots{1, 2, 3, 4, 16, 23};

        struct Device {
            const ATgDevice* device = nullptr;
            int objectIndex = -1;
            bool read = false;
            int loop = 0;
            int request = 0;
            int reload = 0;
            float stoppedAt = 0;
        };

        struct KeptView {
            double seconds;
            OwnCameraRecord record;
        };

        struct KeptAction {
            double seconds;
            OwnActionRecord record;
        };

        struct Look {
            double seconds;
            Turn aim;
        };

        void WatchCamera(double seconds, const Turn* aim);
        void WatchDevice(double seconds, Device& device, std::uint8_t slot);

        GameReads::KnownObject camera_;
        std::array<Seen, MaximumPlayers> players_{};
        std::size_t playerCount_ = 0;
        std::array<Device, Slots.size()> devices_{};
        double watchedAt_ = 0;
        unsigned pictures_ = 0;
        float drawnAt_ = 0;
        std::optional<Look> before_; // The aim a tick ago.
        // How far the camera's turns were off the aim of their tick and off the one before, lately.
        float offNow_ = 0;
        float offBefore_ = 0;
        CameraPath path_;
        std::vector<KeptView> views_;
        std::vector<KeptAction> actions_;
    };
} // namespace MatchLedger
