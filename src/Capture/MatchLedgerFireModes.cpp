#include "Capture/MatchLedgerFireModes.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <type_traits>

#include "Capture/MatchLedgerGameReads.h"
#include "SDK.hpp"

namespace MatchLedger::FireModes {
    namespace {
        using LocalAnticheat::Capture::FireMode;

        constexpr int MaximumFireModes = 16;
        constexpr int DeviceSlots = static_cast<int>(std::extent_v<decltype(ATgPawn::m_EquippedDevices)>);

        GameReads::ClassName pawnClass{"TgPawn"};
        GameReads::ClassName deviceClass{"TgDevice"};
        GameReads::ClassName deviceFormClass{"TgDeviceForm"};
        GameReads::ClassName deviceFireClass{"TgDeviceFire"};

        // Every shot asks again, so a mode read once is kept while its pawn holds the same device and form.
        struct CacheEntry {
            const ATgPawn* pawn = nullptr;
            int pawnId = 0;
            int slot = -1;
            int deviceId = 0;
            int fireMode = -1;
            const ATgDevice* device = nullptr;
            const UTgDeviceForm* form = nullptr;
            FireMode value{};
        };

        std::array<CacheEntry, 64> cache{};
        std::size_t cached = 0;
        std::size_t next = 0;

        ATgDevice* EquippedDevice(ATgPawn* pawn, int slot, int deviceId) {
            const auto holds = [&](int index) {
                ATgDevice* device = pawn->m_EquippedDevices[index];
                return GameReads::LiveAs(device, deviceClass) && device->r_nDeviceId == deviceId ? device : nullptr;
            };
            if (ATgDevice* device = holds(slot)) return device;
            for (int index = 0; index < DeviceSlots; ++index) {
                if (index == slot) continue;
                if (ATgDevice* device = holds(index)) return device;
            }
            return nullptr;
        }

        const UTgDeviceFire* DeviceFire(ReadableMemory::RegionCache& memory, ATgDevice* device, int fireMode) {
            GameReads::ArrayView<UTgDeviceFire*> modes{};
            std::memcpy(&modes, &device->m_FireMode, sizeof(modes));
            if (!modes.data || modes.count <= fireMode || modes.count > MaximumFireModes || modes.capacity < modes.count || !memory.IsReadable(modes.data, static_cast<std::size_t>(modes.count) * sizeof(*modes.data))) return nullptr;

            UTgDeviceFire* fire = nullptr;
            std::memcpy(&fire, modes.data + fireMode, sizeof(fire));
            return GameReads::LiveAs(fire, deviceFireClass) ? fire : nullptr;
        }

        template<typename T>
        bool ReadNative(ReadableMemory::RegionCache& memory, std::uintptr_t address, std::size_t offset, T& value) {
            if (!address || offset > (std::numeric_limits<std::uintptr_t>::max)() - address) return false;
            const auto* source = reinterpret_cast<const void*>(address + offset);
            if (!memory.IsReadable(source, sizeof(T))) return false;
            std::memcpy(&value, source, sizeof(T));
            return true;
        }

        FireMode FormFireMode(ReadableMemory::RegionCache& memory, ATgPawn* pawn, int slot, int deviceId, int fireMode) {
            if (slot >= static_cast<int>(std::size(pawn->c_EquipForm))) return {};
            UTgDeviceForm* const form = pawn->c_EquipForm[slot];
            if (!GameReads::LiveAs(form, deviceFormClass) || form->PawnOwner != pawn || form->c_EquipDeviceInfo.nDeviceId != deviceId) return {};

            GameReads::ArrayView<FModeData> modes{};
            static_assert(sizeof(modes) == sizeof(form->ModeDatas));
            static_assert(sizeof(FModeData) == 0x28);
            std::memcpy(&modes, &form->ModeDatas, sizeof(modes));
            if (!modes.data || modes.count <= fireMode || modes.count > MaximumFireModes || modes.capacity < modes.count || !memory.IsReadable(modes.data, static_cast<std::size_t>(modes.count) * sizeof(*modes.data))) return {};

            // UTgDeviceForm initialization (0x14106e8d0) builds ModeDatas in the order of this native setup
            // vector. Its mode setup is also consumed by UTgDeviceFire initialization, even with no device actor.
            std::uintptr_t setup = 0;
            static_assert(sizeof(setup) == sizeof(form->m_pAmSetup));
            std::memcpy(&setup, &form->m_pAmSetup, sizeof(setup));

            std::uintptr_t begin = 0;
            std::uintptr_t end = 0;
            if (!ReadNative(memory, setup, 0x23C, begin) || !ReadNative(memory, setup, 0x244, end) || !begin || end < begin) return {};

            const auto bytes = end - begin;
            if (bytes % sizeof(std::uintptr_t) != 0 || bytes / sizeof(std::uintptr_t) != static_cast<std::size_t>(modes.count)) return {};

            std::uintptr_t nativeMode = 0;
            int attackType = 0;
            if (!ReadNative(memory, begin, static_cast<std::size_t>(fireMode) * sizeof(nativeMode), nativeMode) || !ReadNative(memory, nativeMode, 0x120, attackType)) return {};

            FModeData mode{};
            std::memcpy(&mode, modes.data + fireMode, sizeof(mode));
            return LocalAnticheat::Capture::DecodeClientFireMode(attackType, static_cast<bool>(mode.c_bContinuousFire), mode.c_fEffectRadius, mode.c_fMaxRange);
        }
    } // namespace

    FireMode Read(ReadableMemory::RegionCache& memory, ATgPawn* pawn, int slot, int deviceId, int fireMode) {
        if (slot < 0 || slot >= DeviceSlots || deviceId <= 0 || fireMode < 0 || fireMode >= MaximumFireModes) return {};
        if (!GameReads::LiveAs(pawn, pawnClass) || pawn->bDeleteMe) return {};

        const int pawnId = pawn->r_nPawnId;
        const ATgDevice* const equipped = pawn->m_EquippedDevices[slot];
        const UTgDeviceForm* const form = slot < static_cast<int>(std::size(pawn->c_EquipForm)) ? pawn->c_EquipForm[slot] : nullptr;
        for (std::size_t i = 0; i < cached; ++i) {
            const auto& entry = cache[i];
            if (entry.pawn == pawn && entry.pawnId == pawnId && entry.slot == slot && entry.deviceId == deviceId && entry.fireMode == fireMode && entry.device == equipped && entry.form == form) return entry.value;
        }

        FireMode result = FormFireMode(memory, pawn, slot, deviceId, fireMode);
        if (ATgDevice* const device = EquippedDevice(pawn, slot, deviceId)) {
            if (const UTgDeviceFire* fire = DeviceFire(memory, device, fireMode)) {
                result = {true, fire->m_nShotsPerFire, static_cast<int>(fire->m_nFireType.GetValue()), static_cast<bool>(fire->m_bContinuousFire), static_cast<bool>(fire->m_bIsAOE), false, result.maximumRange};
            }
        }

        if (result.valid) {
            cache[next] = {pawn, pawnId, slot, deviceId, fireMode, equipped, form, result};
            next = (next + 1) % cache.size();
            cached = (std::min)(cached + 1, cache.size());
        }
        return result;
    }
} // namespace MatchLedger::FireModes
