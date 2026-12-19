#include "src/Runtime/ProductComposition.h"

#include "src/Game/SoundPool.h"

namespace MatchLedger {
    void RegisterExtension();
}

void RegisterBuiltInProductExtensions() {
    // Runs seconds before the game starts its sound engine. Another match's
    // banks are loaded beside a live match's for its replay.
    SoundPool::EnlargeBeforeEngineStart();
    MatchLedger::RegisterExtension();
}
