#pragma once

#include <string>

namespace MatchLedger {
    // Tempest's ID of this installation, made the way its launcher makes one where none exists yet. Empty when
    // the registry gives and takes none. Any thread; blocks on the registry.
    std::string TempestClientId();
} // namespace MatchLedger
