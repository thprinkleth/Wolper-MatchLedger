#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include "Capture/MatchLedgerGameReads.h"

namespace MatchLedger {
    // Which break of their idle each player's animation is in. The game picks them at random.
    class IdleCapture {
    public:
        void Reset() {
            trees_ = {};
        }

        // Asks for the nodes the coming poll reads.
        void AskAhead() const;

        // `place` is theirs in the roster, `own` for the recording player.
        void Watch(Model& model, int player, std::size_t place, const ATgPawn* pawn, bool own);

    private:
        // Places in the mesh's list of nodes, which stay the same for as long as it has the same tree.
        struct Break {
            std::size_t node = 0;
            std::size_t picks = 0;                    // The node itself where there is one break alone.
            const UAnimNodeBlendList* seen = nullptr; // At `node` the last time. Only asked for ahead.
        };

        struct Tree {
            const UAnimNode* root = nullptr;
            std::size_t nodes = 0;
            const void* list = nullptr; // Where the mesh keeps them. Only asked for ahead.
            std::size_t count = 0;
            std::array<Break, 4> breaks{};
        };

        static void Find(const USkeletalMeshComponent* mesh, Tree& tree);
        static bool Read(const USkeletalMeshComponent* mesh, Tree& tree, std::uint8_t& move) noexcept;

        std::array<std::array<Tree, 2>, MaximumPlayers> trees_{};
        std::size_t places_ = 0; // How many of them are used.
    };
} // namespace MatchLedger
