#include "Capture/MatchLedgerOwnCapture.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>

namespace MatchLedger {
    namespace {
        // Between two polls, so a stall of seconds keeps no more.
        constexpr std::size_t MostViews = 512;
        constexpr std::size_t MostActions = 128;

        GameReads::ClassName cameraClass{"TgPlayerCamera"};
        GameReads::ClassName deviceClass{"TgDevice"};

        static_assert(offsetof(ACamera, CameraCache) == 0x468 && offsetof(ACamera, ViewTarget) == 0x4B8 && sizeof(FTPOV) == 0x24);
        static_assert(offsetof(ATgPawn, m_EquippedDevices) == 0x14D0);
        static_assert(offsetof(ATgDevice, CurrentFireMode) == 0x311 && offsetof(ATgDevice, m_CachedFireRequestId) == 0x3E0 && offsetof(ATgDevice, m_fTotalReloadTime) == 0x454 && offsetof(ATgDevice, m_nFireLoopInstanceId) == 0x4A4 && offsetof(ATgDevice, m_nPendingReloadAmmoTransactionID) == 0x4F4);

        // m_fEndFiringTimeStamp. The SDK's class is too short before it, as it has one m_AccuracySettings of the five.
        constexpr std::size_t StoppedAtOffset = 0x9C8;

        struct CameraReading {
            FTPOV view;
            float drawnAt;
            const AActor* target;
        };

        struct DeviceReading {
            int loop;
            int request;
            int reload;
            float stoppedAt;
            float reloadSeconds;
            std::uint8_t mode;
        };

        bool ReadCamera(const GameReads::KnownObject& known, CameraReading& reading) noexcept {
            __try {
                const auto* camera = static_cast<const ATgPlayerCamera*>(known.object);
                if (camera->ObjectInternalInteger != known.index) return false;
                reading.view = camera->CameraCache.POV;
                reading.drawnAt = camera->CameraCache.TimeStamp;
                reading.target = camera->ViewTarget.Target;
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        bool SeenFromOutside(const ATgPawn* pawn) noexcept {
            __try {
                return pawn->m_bBehindView;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return true;
            }
        }

        bool ReadDevice(const ATgDevice* device, int objectIndex, DeviceReading& reading) noexcept {
            __try {
                if (device->ObjectInternalInteger != objectIndex) return false;
                reading.loop = device->m_nFireLoopInstanceId;
                reading.request = device->m_CachedFireRequestId;
                reading.reload = device->m_nPendingReloadAmmoTransactionID;
                std::memcpy(&reading.stoppedAt, reinterpret_cast<const std::byte*>(device) + StoppedAtOffset, sizeof(reading.stoppedAt));
                reading.reloadSeconds = device->m_fTotalReloadTime;
                reading.mode = device->CurrentFireMode;
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }
    } // namespace

    void OwnCapture::Reset() {
        camera_ = {};
        playerCount_ = 0;
        devices_.fill({});
        before_.reset();
        path_ = {};
        views_.clear();
        views_.reserve(MostViews);
        actions_.clear();
        actions_.reserve(MostActions);
    }

    void OwnCapture::Follow(const ATgPlayerCamera* camera, const ATgPawn* pawn, std::span<const Seen> players) {
        GameReads::Know(camera_, camera, cameraClass);
        playerCount_ = (std::min)(players.size(), players_.size());
        std::copy_n(players.begin(), playerCount_, players_.begin());

        for (std::size_t index = 0; index < Slots.size(); ++index) {
            const ATgDevice* device = pawn ? pawn->m_EquippedDevices[Slots[index]] : nullptr;
            if (!GameReads::LiveAs(device, deviceClass)) device = nullptr;
            const int objectIndex = device ? device->ObjectInternalInteger : -1;
            if (Device& known = devices_[index]; known.device != device || known.objectIndex != objectIndex) known = {device, objectIndex};
        }
    }

    void OwnCapture::Watch(double seconds, const Turn* aim) {
        constexpr double Apart = 1.0 / 500;
        ++pictures_;
        if (seconds - watchedAt_ >= Apart) {
            watchedAt_ = seconds;
            WatchCamera(seconds, aim);
            for (std::size_t index = 0; index < Slots.size(); ++index)
                WatchDevice(seconds, devices_[index], Slots[index]);
        }
        before_ = aim ? std::optional(Look{seconds, *aim}) : std::nullopt;
    }

    void OwnCapture::WatchCamera(double seconds, const Turn* aim) {
        CameraReading reading;
        if (!camera_.object || !ReadCamera(camera_, reading) || reading.drawnAt == drawnAt_) return;
        drawnAt_ = reading.drawnAt;

        const auto& [place, turn, fieldOfView, hudOffset] = reading.view;
        constexpr float Furthest = 1e6f;
        if (!(std::abs(place.X) < Furthest && std::abs(place.Y) < Furthest && std::abs(place.Z) < Furthest && fieldOfView > 1 && fieldOfView < 179)) return;

        const auto beside = [](int angle, int from) { return static_cast<float>(static_cast<std::int16_t>((angle - from) & 0xffff)); };
        // The camera is the last picture's, but this tick's aim may already be the next one's: that depends on who of the
        // level's actors ticks first.
        if (aim && before_) {
            constexpr float Keeps = 0.99f, Most = 2000;
            const auto off = [&](const Turn& from) { return (std::min)(std::abs(beside(turn.Yaw, from.yaw)) + std::abs(beside(turn.Pitch, from.pitch)), Most); };
            offNow_ = offNow_ * Keeps + off(*aim);
            offBefore_ = offBefore_ * Keeps + off(before_->aim);
            if (offBefore_ < offNow_) {
                seconds = before_->seconds;
                aim = &before_->aim;
            }
        }

        OwnView view{place.X, place.Y, place.Z};
        view.fieldOfView = fieldOfView;
        view.yaw = beside(turn.Yaw, aim ? aim->yaw : 0);
        view.pitch = beside(turn.Pitch, aim ? aim->pitch : 0);
        view.roll = beside(turn.Roll, 0);
        if (!aim) view.flags |= OwnCameraWholeTurn;

        const auto seen = std::find_if(players_.begin(), players_.begin() + playerCount_, [&](const Seen& player) { return player.pawn == reading.target; });
        if (seen != players_.begin() + playerCount_) {
            view.target = seen->slot;
            if (SeenFromOutside(seen->pawn)) view.flags |= OwnCameraOutside;
        }

        path_.Add(seconds, pictures_, view, [&](double at, const OwnCameraRecord& record) {
            if (views_.size() < MostViews) views_.push_back({at, record});
        });
    }

    void OwnCapture::WatchDevice(double seconds, Device& device, std::uint8_t slot) {
        DeviceReading reading;
        if (!device.device || !ReadDevice(device.device, device.objectIndex, reading)) return;

        const auto keep = [&](OwnActionKind kind, float length = 0) {
            if (actions_.size() < MostActions) actions_.push_back({seconds, {0, length, slot, kind, reading.mode}});
        };
        if (device.read) {
            if (reading.stoppedAt != device.stoppedAt) keep(OwnActionKind::Stop);
            if (reading.loop != device.loop)
                keep(OwnActionKind::Start);
            else if (reading.request != device.request)
                keep(OwnActionKind::Press);
            if (reading.reload && reading.reload != device.reload) keep(OwnActionKind::Reload, std::isfinite(reading.reloadSeconds) ? reading.reloadSeconds : 0);
        }
        device.read = true;
        device.loop = reading.loop;
        device.request = reading.request;
        device.reload = reading.reload;
        device.stoppedAt = reading.stoppedAt;
    }

    void OwnCapture::File(Model& model, double now) {
        const auto matchClock = [&](double seconds) { return static_cast<float>(model.View().seconds - (now - seconds) * model.View().timeRate); };
        for (auto& [seconds, record] : views_) {
            record.at = matchClock(seconds);
            model.AddOwnCamera(record);
        }
        for (auto& [seconds, record] : actions_) {
            record.at = matchClock(seconds);
            model.AddOwnAction(record);
        }
        views_.clear();
        actions_.clear();
    }
} // namespace MatchLedger
