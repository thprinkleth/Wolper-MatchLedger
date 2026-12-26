#pragma once

#include <cfloat>
#include <optional>
#include <span>
#include <vector>

#include "Ui/MatchLedgerUiFightScene.h"

namespace MatchLedger::Ui::Detail {

    // Where a pet is at a moment, and the clips it plays then and played shortly before: what it shows of them, and what they
    // start on it.
    struct PetMoment {
        Position where;
        float yaw = 0;
        bool runs = false;
        // When it is at the end of its latest way.
        float arrives = -FLT_MAX;
        // Since when it went that as PieceLook::wisp, which its body gives way to.
        std::optional<float> wispSince;
        std::vector<FightPose::ClipPlay> plays;

        void Play(const ChampionModel::Clips& clips, int clip, float start, float rate = 1, float ends = FLT_MAX, bool loops = false);
        // Of the clip it started last of those going on. Empty while only its idle shows.
        ChampionModel::Pose PoseAt(const ChampionModel::Clips& clips, float clock) const;
    };

    // From the pet's frames and from what it hit. `pet` is its last frame up to the moment. Look and model are null until read.
    PetMoment PetAt(std::span<const PieceRecord> pieces, std::span<const CombatRecord> combat, const PieceRecord& pet, const ChampionAssets::PieceLook* look, const ChampionAssets::Model* model, float clock);

    struct IllusionEnd {
        float at = 0;
        // Its last frame before that.
        const PieceRecord* alive = nullptr;
        // When Ying's Shatter sent it after somebody, if it did.
        std::optional<float> sentAt;
        // It goes off instead of fading away.
        bool goesOff = false;
    };

    // Of an illusion of Ying's that has died lately or that her Shatter is about to set off, which takes `shatterSeconds`.
    std::optional<IllusionEnd> EndOfIllusion(std::span<const PieceRecord> pieces, const PlayerStreams& ying, const PieceRecord& pet, float shatterSeconds, float clock);

} // namespace MatchLedger::Ui::Detail
