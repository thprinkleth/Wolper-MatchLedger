#pragma once

#include "Anticheat/FireModeMetadata.h"
#include "src/Platform/ReadableMemory.h"

namespace SDK {
    class ATgPawn;
} // namespace SDK

// What a device's fire mode shoots, read from the pawn's equipped device, or where the client has no device
// actor (other players' devices online), from its device form and the native setup the form was built from.
namespace MatchLedger::FireModes {
    // Game thread. Returns an invalid mode when nothing could be read.
    LocalAnticheat::Capture::FireMode Read(ReadableMemory::RegionCache& memory, SDK::ATgPawn* pawn, int slot, int deviceId, int fireMode);
} // namespace MatchLedger::FireModes
