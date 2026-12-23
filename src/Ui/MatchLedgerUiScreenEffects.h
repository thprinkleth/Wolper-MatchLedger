#pragma once

#include <map>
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
    // come from and, through their eyes, healing and the effects of statuses.
    void PlaceScreenEffects(const Snapshot& s, const Player& player, const std::map<int, FightPose::Track>& tracks, FightPicture& picture, bool mayLoad);
    // The systems of low health, healing and the statuses, which any match can show.
    std::span<const Effects::Placed> CommonScreenEffects();

} // namespace MatchLedger::Ui::Detail
