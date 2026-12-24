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

} // namespace MatchLedger::Ui::Detail
