#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

#include "Model/MatchLedgerModel.h"
#include "Support/MatchLedgerAtomicShared.h"

// Grows a match's stream file on its own low-priority thread, from what the game thread has already
// published: the streams and the newest snapshot. The game thread hands over nothing per record or per chunk.
namespace MatchLedger::Recorder {
    using SnapshotSource = AtomicShared<const Snapshot>;

    // Game thread, when a match that may be saved begins. The source must outlive the recorder.
    void Begin(std::shared_ptr<const Streams> recording, std::uint64_t session, std::int64_t startedAt, std::string fileName, const SnapshotSource& source);

    // Game thread, when it ends, with its last snapshot. Whatever hasn't been written yet goes out, and the file closes.
    void Finish(std::shared_ptr<const Snapshot> last);

    // For a low-priority thread. The atomic holds a tiny lock for a load, and a holder preempted at the lowest
    // priority would stall the game thread's next publish behind it, so the load runs above whatever could preempt it.
    std::shared_ptr<const Snapshot> LoadNewest(const SnapshotSource& source);
} // namespace MatchLedger::Recorder
