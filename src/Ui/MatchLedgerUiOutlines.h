#pragma once

#include <mutex>
#include <optional>

#include "Ui/MatchLedgerUiFightScene.h"

namespace MatchLedger::Ui::Detail {

    // Who has an outline in one picture, and in what light, as the game has it (ATgSilhouetteManager,
    // UTgSilhouetteComponentPaladins): teammates always, opponents while they can be seen, each brighter or fainter by how far
    // off they are. By the setting opponents have theirs behind walls too, and from a camera on no team's side everyone does.
    class Outlines {
    public:
        // ViewTarget is whose body the camera goes with, 0 for none.
        Outlines(const Snapshot& s, const FightPicture& picture, int viewTarget, int viewersTeam, bool opponentsAlways, BarFades& fades);

        // Of a player's body, or of the pawn they are on. It flashes as whoever's eyes these are hits them, and as they die.
        std::optional<FightView::Outline> OfPlayer(const Player& player, const Position& at, bool inSight, double shownAt, std::optional<double> killedAt = std::nullopt);
        // Of the body a player left behind for a pawn they possess.
        std::optional<FightView::Outline> OfBodyLeft(const Player& player, const Position& at);
        // Of a turret, an illusion or any other pawn a player made. Look is null until read, and deadFor negative while it lives.
        std::optional<FightView::Outline> OfPet(int id, int team, const Position& at, const ChampionAssets::PieceLook* look, float deadFor = -1);
        std::optional<FightView::Outline> OfDeployable(int id, int team, const Position& at, bool canBeHurt, const ChampionAssets::PieceLook* look);
        // How far the HUD's sign over something `within` its reach has come in: a teammate's at once, an opponent's while whoever's
        // eyes these are can see the place.
        float SignShown(Outlined kind, int id, int team, const Position& at, bool within);
        FightView::Outline OfPayload(int team) const;
        // Of a shot whose projectile has one (TgProj_GrumpyBomb.TickSilhouette).
        std::optional<FightView::Outline> OfShot(int shooter, int team, const Position& at) const;
        // Farther off than the weapon of whoever the camera goes with does all its damage.
        bool PastFullDamage(const Position& at) const;
        // From the eye, whatever way it looks.
        bool InSight(const Position& at) const;

    private:
        struct Pawn {
            Outlined kind = Outlined::Player;
            int id = 0;
            int team = -1;
            Position at;
            bool inSight = false;
            bool shows = false; // To an opponent. A teammate always does.
            float most = 1;     // The share of its outline that is left as it goes.
            float flash = 0;
        };

        // What an opponent's colour goes by: how far the weapon of whoever the camera goes with does all its damage, and any.
        struct Weapon {
            float fullDamageWithin = 0;
            float reach = 0;
        };

        // How strong an outline is close by and far off.
        struct Strength {
            float nearby = 0;
            float faraway = 0;
        };

        std::optional<FightView::Outline> OfPawn(const Pawn& pawn);
        // The share of its outline that shows by now.
        float ShareOf(Outlined kind, int id, bool shows, float fadeSeconds);
        bool Friendly(int team) const;
        bool Within(const Position& at, float distance) const;
        double ToBody(const Position& at) const;
        // Someone or something lets whoever's eyes these are see the player through walls.
        bool Revealed(const PlayerStreams& streams, double shownAt) const;
        float SinceHit(const Player& player) const;
        FightView::Outline OpponentsColor(const Pawn& pawn) const;
        FightView::Outline Light(FightView::Outline color, const Strength& strength, const Position& at, float share, float flash) const;

        const Snapshot& s_;
        BarFades& fades_;
        std::mutex mutex_; // Over the fades: the crew asks for several outlines at once.
        Position eye_;
        double clock_ = 0;
        int watching_ = 0;
        int watchingSlot_ = -1;
        int viewTarget_ = 0;
        int friends_ = -1; // Whose outlines are a teammate's.
        bool opponentsAlways_ = false;
        std::optional<Weapon> weapon_; // None from a camera that goes with nobody.
    };

} // namespace MatchLedger::Ui::Detail
