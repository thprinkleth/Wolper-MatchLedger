#pragma once

#include <cstdint>
#include <span>
#include <vector>
#include "Audio/MatchLedgerSoundNames.h"
#include "Capture/MatchLedgerGameReads.h"
#include "Model/MatchLedgerModel.h"

// Hooks the game's Wwise exports on the game thread to capture posted events, switches,
// stops, emitter lifetimes, and positions into the match's sound stream.
namespace MatchLedger::SoundCapture {

    struct Heard {
        double worldSeconds = 0.0;
        std::uint64_t object = 0; // Wwise emitter ID: UAkComponent address, or a small sentinel for global.
        std::uint32_t id = 0;
        std::uint32_t value = 0;
        SoundKind kind{};
        std::uint8_t side = 0; // SoundSideFlag for a post.
        std::uint32_t thirdPerson = 0;
        GameReads::SoundOwner owner;
        // True when the engine called SetPosition for this emitter before the next poll.
        bool placedByGame = false;
        float x = 0.0f;
        float y = 0.0f;
        float z = 0.0f;
    };

    // Wwise exports to hook. Query::GetPosition is avoided because it blocks on Wwise's audio-thread lock.
    struct Targets {
        void* postEvent = nullptr;
        void* setSwitch = nullptr;
        void* unregister = nullptr;
        void* stopAll = nullptr;
        void* stopPlaying = nullptr;
        void* setPosition = nullptr;
        void* idFromString = nullptr;
    };

    Targets GameTargets();

    // Hooks the targets once on the game thread; later calls return the first outcome.
    bool Install(const Targets& targets);

    // Captures sounds while world is non-null; null stops listening. Game thread.
    void Listen(const AWorldInfo* world);

    // Swaps buffers and returns events captured since the last Take (up to 2048). Game thread.
    std::span<const Heard> Take();

    struct PawnSlot {
        std::uintptr_t pawn = 0;
        std::uint8_t slot = NoStreamPlayer;
    };

    // Assigns match-local source IDs to Wwise emitters and appends SoundRecords to a Model.
    class Filer {
    public:
        void Reset();
        void File(Model& model, std::span<const Heard> heard, std::span<const PawnSlot> pawns, std::uintptr_t pool, double startTime);

    private:
        struct SourceEntry {
            std::uint64_t object = 0;
            std::uint16_t source = 0;
            bool occupied = false;
        };

        void Rehash(std::size_t capacity);
        std::uint16_t SourceOf(std::uint64_t object);
        std::uint16_t EraseSource(std::uint64_t object);
        std::uint16_t NewSource();

        std::vector<SourceEntry> sources_;
        std::size_t count_ = 0;
        std::uint32_t next_ = 0;
    };

} // namespace MatchLedger::SoundCapture
