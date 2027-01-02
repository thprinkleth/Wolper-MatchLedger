#include "Capture/MatchLedgerIdleCapture.h"

#include <algorithm>
#include <span>
#include "Support/MatchLedgerReadAhead.h"

namespace MatchLedger {
    namespace {
        GameReads::ClassName breakClass{"TgAnimNodeFidget"};
        GameReads::ClassName randomClass{"TgAnimNodeRandom"};

        static_assert(offsetof(USkeletalMeshComponent, Animations) == 0x2AC && offsetof(USkeletalMeshComponent, AnimTickArray) == 0x2B4);
        static_assert(offsetof(UAnimNode, ParentNodes) == 0x88 && offsetof(UAnimNodeBlendList, ActiveChildIndex) == 0x128);
        static_assert(offsetof(ATgPawn, m_WeaponMesh) == 0x29C8 && offsetof(ATgWeaponMeshActor, m_WeaponMesh1P) == 0x290);

        const USkeletalMeshComponent* HandsOf(const ATgPawn* pawn) noexcept {
            __try {
                return pawn->m_WeaponMesh ? pawn->m_WeaponMesh->m_WeaponMesh1P : nullptr;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return nullptr;
            }
        }
    } // namespace

    void IdleCapture::Find(const USkeletalMeshComponent* mesh, Tree& tree) {
        constexpr std::size_t MostNodes = 4000;
        // The node that picks is right under the break's, or under one more in between.
        constexpr int Deepest = 3;
        const auto& nodes = mesh->AnimTickArray;
        tree = {mesh->Animations, nodes.Num()};
        if (!tree.root || tree.nodes > MostNodes) return;
        for (std::size_t index = 0; index < tree.nodes && tree.count < tree.breaks.size(); ++index)
            if (nodes[index] && GameReads::OfClass(nodes[index], breakClass)) tree.breaks[tree.count++] = {index, index};
        for (std::size_t index = 0; index < tree.nodes && tree.count; ++index) {
            const UAnimNode* above = nodes[index];
            if (!above || !GameReads::OfClass(above, randomClass)) continue;
            for (int up = 0; up < Deepest && above->ParentNodes.Num(); ++up) {
                above = above->ParentNodes[0];
                for (std::size_t each = 0; each < tree.count; ++each)
                    if (nodes[tree.breaks[each].node] == above) tree.breaks[each].picks = index;
            }
        }
    }

    bool IdleCapture::Read(const USkeletalMeshComponent* mesh, Tree& tree, std::uint8_t& move) noexcept {
        __try {
            if (mesh->Animations != tree.root || mesh->AnimTickArray.Num() != tree.nodes) Find(mesh, tree);
            const auto listAt = [mesh](std::size_t index) { return static_cast<const UAnimNodeBlendList*>(mesh->AnimTickArray[index]); };
            move = IdleMoveRecord::None;
            tree.list = tree.count ? &mesh->AnimTickArray[0] : nullptr;
            for (std::size_t each = 0; each < tree.count; ++each) {
                Break& place = tree.breaks[each];
                place.seen = listAt(place.node);
                if (!place.seen->bRelevant || place.seen->ActiveChildIndex != 1) continue;
                move = place.picks == place.node ? 0 : static_cast<std::uint8_t>(listAt(place.picks)->ActiveChildIndex);
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            tree = {};
            return false;
        }
    }

    void IdleCapture::AskAhead() const {
        for (const auto& player : std::span(trees_.data(), places_)) {
            for (const Tree& tree : player) {
                for (const Break& place : std::span(tree.breaks.data(), tree.count)) {
                    ReadAhead::Ask(static_cast<const UAnimNode* const*>(tree.list) + place.node, sizeof(void*));
                    // The tag lies beside bRelevant.
                    ReadAhead::AskFor(place.seen, &UAnimNodeBlendList::NodeTickTag, &UAnimNodeBlendList::ActiveChildIndex);
                }
            }
        }
    }

    void IdleCapture::Watch(Model& model, int player, std::size_t place, const ATgPawn* pawn, bool own) {
        places_ = (std::max)(places_, place + 1);
        const USkeletalMeshComponent* const meshes[]{pawn->Mesh, own ? HandsOf(pawn) : nullptr};
        for (std::size_t each = 0; each < std::size(meshes); ++each) {
            std::uint8_t move = IdleMoveRecord::None;
            if (meshes[each] && Read(meshes[each], trees_[place][each], move)) model.SetIdleMove(player, each == 1, move);
        }
    }
} // namespace MatchLedger
