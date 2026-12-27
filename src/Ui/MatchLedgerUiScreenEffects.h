#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <utility>

#include "Ui/MatchLedgerUiFightScene.h"

namespace MatchLedger::Ui::Detail {

    struct ViewAxes {
        Effects::Vec3 ahead, right, up;
    };

    ViewAxes AxesOf(const FightView::Camera& camera);
    // Where the game keeps a particle system of its camera's (TgEmitter_CameraEffect), as large in the picture by any field of
    // view, and which way that faces: back at the eye.
    std::pair<Effects::Vec3, Effects::Vec3> LensPlace(const FightView::Camera& camera);

    // What the game's camera (TgPlayerCamera) lays over the view of whoever it goes with: the red of low health, where hits
    // come from and, through their eyes, healing and the effects of statuses. Returns the fog that blinds them.
    FightView::Darkness PlaceScreenEffects(const Snapshot& s, const Player& player, const std::map<int, FightPose::Track>& tracks, const FightPicture& picture, bool mayLoad, std::vector<Effects::Placement>& out);
    // The camera's fog hides effects by how far off each is, not by what stands behind it.
    void DarkenEffects(const FightView::Camera& camera, std::vector<Effects::Placement>& effects);
    // The systems of low health, healing and the statuses, which any match can show.
    std::span<const Effects::Placed> CommonScreenEffects();

    // The eighth of a turn a hit on the player of a slot came from, counted from the right round by the front, as their
    // camera sorts it (TgPlayerCamera.TakeHit). It goes by the place their own pawn is told, which for a blast is the blast's
    // and not its thrower's. None for any other record; ticks of damage over time have none.
    std::optional<int> HitSideOf(const Snapshot& s, const std::map<int, FightPose::Track>& tracks, int slot, const CombatRecord& record);
    // What everything drawn at random for a hit comes from.
    std::uint32_t SeedOfHit(std::span<const CombatRecord> combat, const CombatRecord& record);
    // Throws a player's own arms about as the last hit on them does (TgWeaponMeshActor.PlayHitReaction).
    void AddLastHit(const Snapshot& s, const std::map<int, FightPose::Track>& tracks, int player, const ChampionAssets::Hands& hands, double moment, ChampionModel::Pose& pose);

} // namespace MatchLedger::Ui::Detail
