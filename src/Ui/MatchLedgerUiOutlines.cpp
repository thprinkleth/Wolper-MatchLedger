#include "Ui/MatchLedgerUiOutlines.h"

#include <algorithm>
#include <cfloat>
#include <cmath>

#include "FightView/MatchLedgerShotFlight.h"

namespace MatchLedger::Ui::Detail {

    namespace {
        // The game's colours as linear light, from FColor(80, 219, 239), (247, 51, 51), (255, 188, 51), white and (247, 149, 51).
        constexpr FightView::Outline Teammate{0.078f, 0.715f, 0.867f};
        constexpr FightView::Outline Opponent{0.932f, 0.029f, 0.029f};
        constexpr FightView::Outline OpponentPastFullDamage{1, 0.511f, 0.029f};
        constexpr FightView::Outline OpponentOutOfReach{1, 1, 1};
        constexpr FightView::Outline OpponentBehindWalls{0.932f, 0.307f, 0.029f};
        constexpr FightView::Outline Flashed{2, 0.7f, 0.7f};

        constexpr float FadeSeconds = 0.35f;
        constexpr float FlashSeconds = 0.25f;

        double Away(const Position& from, const Position& to) {
            return std::hypot(to.x - from.x, to.y - from.y, to.z - from.z);
        }

        float FlashLeft(float since) {
            return since >= 0 && since < FlashSeconds ? 1 - since / FlashSeconds : 0;
        }

        // A death flashes the outline, which goes once that is over.
        float LeftAfterDeath(float seconds) {
            return std::clamp(1 - (seconds - FlashSeconds) / FadeSeconds, 0.0f, 1.0f);
        }
    } // namespace

    Outlines::Outlines(const Snapshot& s, const FightPicture& picture, int viewTarget, int viewersTeam, bool opponentsAlways, BarFades& fades) : s_(s), fades_(fades), eye_(FightView::EyeOf(picture.camera)), clock_(picture.clock), watching_(picture.watching), viewTarget_(viewTarget), friends_(viewersTeam), opponentsAlways_(opponentsAlways || viewersTeam < 0) {
        if (friends_ < 0)
            for (const auto& [id, player] : s.players)
                if (player.team >= 0 && (friends_ < 0 || player.team < friends_)) friends_ = player.team;
        if (watching_ && s.streams) watchingSlot_ = SlotOfPlayer(s, watching_);
        const PlayerStreams* streams = viewTarget ? s.StreamsOf(viewTarget) : nullptr;
        if (!streams) return;
        weapon_ = Weapon{FLT_MAX, FLT_MAX};
        const int device = WeaponAt(streams->shots.View(), static_cast<float>(clock_));
        if (!device) return;
        const auto style = ChampionAssets::ReadShotStyle(device, 0);
        if (style->kind != ChampionAssets::ShotKind::Unknown) weapon_ = Weapon{style->fullDamageWithin, style->reach};
    }

    std::optional<FightView::Outline> Outlines::OfPlayer(const Player& player, const Position& at, bool inSight, double shownAt, std::optional<double> killedAt) {
        // None of its own round the body whose view this is, and nobody else's glow over it.
        if (player.id == viewTarget_ || player.id == watching_) return FightView::Outline{};
        Pawn pawn{Outlined::Player, player.id, player.team, at};
        pawn.inSight = inSight;
        pawn.flash = FlashLeft(SinceHit(player));
        if (killedAt && *killedAt <= shownAt) {
            const auto deadFor = static_cast<float>(shownAt - *killedAt);
            pawn.flash = (std::max)(pawn.flash, FlashLeft(deadFor));
            pawn.shows = true;
            pawn.most = LeftAfterDeath(deadFor);
            return OfPawn(pawn);
        }

        const PlayerStreams* streams = s_.StreamsOf(player.id);
        const bool stealthed = streams && Playback::StealthedAt(streams->state.View(), static_cast<float>(shownAt));
        pawn.shows = (inSight && !stealthed) || pawn.flash > 0 || (streams && Revealed(*streams, shownAt));
        return OfPawn(pawn);
    }

    std::optional<FightView::Outline> Outlines::OfBodyLeft(const Player& player, const Position& at) {
        Pawn pawn{Outlined::BodyLeft, player.id, player.team, at};
        if (!Friendly(player.team)) pawn.inSight = pawn.shows = InSight(at);
        return OfPawn(pawn);
    }

    std::optional<FightView::Outline> Outlines::OfPet(int id, int team, const Position& at, const ChampionAssets::PieceLook* look, float deadFor) {
        if (!look || !look->outlined) return std::nullopt;
        Pawn pawn{Outlined::Pet, id, team, at};
        pawn.most = LeftAfterDeath(deadFor);
        if (!Friendly(team)) {
            if (look->opponentsOutlineWithin <= 0) return std::nullopt;
            pawn.inSight = InSight(at);
            pawn.shows = pawn.inSight && Within(at, look->opponentsOutlineWithin);
        }
        return OfPawn(pawn);
    }

    std::optional<FightView::Outline> Outlines::OfDeployable(int id, int team, const Position& at, bool canBeHurt, const ChampionAssets::PieceLook* look) {
        constexpr Strength Opponents{0.25f, 0.04f};
        // A teammate's has a thirtieth of the light, which nobody sees.
        if (Friendly(team) || !look || look->opponentsOutlineWithin <= 0 || !(canBeHurt || look->outlined)) return std::nullopt;
        const float share = ShareOf(Outlined::Deployable, id, opponentsAlways_ || (Within(at, look->opponentsOutlineWithin) && InSight(at)), FadeSeconds);
        if (share <= 0) return std::nullopt;
        return Light(Opponent, Opponents, at, share, 0);
    }

    float Outlines::SignShown(Outlined kind, int id, int team, const Position& at, bool within) {
        constexpr float SignFadeSeconds = 0.25f;
        if (Friendly(team)) return within ? 1.0f : 0.0f;
        return ShareOf(kind, id, within && InSight(at), SignFadeSeconds);
    }

    FightView::Outline Outlines::OfPayload(int team) const {
        // Either team's always shows, as strongly at any distance.
        return Light(Friendly(team) ? Teammate : Opponent, {0.25f, 0.25f}, {}, 1, 0);
    }

    std::optional<FightView::Outline> Outlines::OfShot(int shooter, int team, const Position& at) const {
        constexpr FightView::Outline Own{0.25f, 0.175f, 0.047f}, Teammates{0, 0.25f, 0.25f}, Opponents{0.25f, 0, 0};
        if (shooter == watching_) return Own;
        if (!opponentsAlways_ && !InSight(at)) return std::nullopt;
        return Friendly(team) ? Teammates : Opponents;
    }

    std::optional<FightView::Outline> Outlines::OfPawn(const Pawn& pawn) {
        constexpr Strength Teammates{0.125f, 0.3f};
        constexpr Strength Opponents{1, 0.3f};
        const bool friendly = Friendly(pawn.team);
        const float share = (std::min)(ShareOf(pawn.kind, pawn.id, friendly || opponentsAlways_ || pawn.shows, FadeSeconds), pawn.most);
        if (share <= 0) return std::nullopt;
        if (friendly) return Light(Teammate, Teammates, pawn.at, share, 0);
        return Light(OpponentsColor(pawn), Opponents, pawn.at, share, pawn.flash);
    }

    float Outlines::ShareOf(Outlined kind, int id, bool shows, float fadeSeconds) {
        std::scoped_lock lock(mutex_);
        const auto [entry, first] = fades_.outlines.try_emplace({kind, id});
        BarFades::OutlineFade& fade = entry->second;
        fade.picture = fades_.picture;
        if (first && (fades_.startOver || fades_.atOnce)) fade.share = shows ? 1.0f : 0.0f;
        const float step = fades_.step / fadeSeconds;
        fade.share = std::clamp(fade.share + (shows ? step : -step), 0.0f, 1.0f);
        return fade.share;
    }

    bool Outlines::Friendly(int team) const {
        return team == friends_;
    }

    bool Outlines::InSight(const Position& at) const {
        // What stands on the floor is looked for a little over it.
        constexpr double OffTheFloor = 20;
        const auto world = ShotFlight::WorldCollision();
        return world && !world->Trace(eye_, {at.x, at.y, at.z + OffTheFloor});
    }

    bool Outlines::Within(const Position& at, float distance) const {
        return Away(eye_, at) <= distance;
    }

    bool Outlines::Revealed(const PlayerStreams& streams, double shownAt) const {
        if (watchingSlot_ < 0 || watchingSlot_ >= static_cast<int>(StreamPlayers)) return false;
        const auto at = static_cast<float>(shownAt);
        const MarksRecord* marks = LastAt(streams.marks.View(), at);
        if (marks && marks->seenThroughWalls >> watchingSlot_ & 1u) return true;

        const auto effects = streams.effects.View();
        const ListIndexRecord* list = LastAt(streams.effectIndex.View(), at);
        if (!list || list->offset > effects.size() || list->count > effects.size() - list->offset) return false;
        const auto onThem = effects.subspan(list->offset, list->count);
        return std::any_of(onThem.begin(), onThem.end(), [](const EffectRecord& effect) { return ChampionAssets::SeenThroughWalls(effect.group); });
    }

    float Outlines::SinceHit(const Player& player) const {
        const int target = watchingSlot_ >= 0 ? SlotOfPlayer(s_, player.id) : -1;
        if (target < 0) return FLT_MAX;
        const auto now = static_cast<float>(clock_);
        const auto recent = Window(s_.streams->Combat().View(), now - FlashSeconds, now);
        const auto hit = std::find_if(recent.rbegin(), recent.rend(), [&](const CombatRecord& record) { return HitCode(record) && record.source == watchingSlot_ && record.target == target; });
        return hit == recent.rend() ? FLT_MAX : now - hit->at;
    }

    FightView::Outline Outlines::OpponentsColor(const Pawn& pawn) const {
        if (!weapon_) return Opponent;
        if (!pawn.inSight) return OpponentBehindWalls;
        if (!PastFullDamage(pawn.at)) return Opponent;
        return ToBody(pawn.at) <= weapon_->reach ? OpponentPastFullDamage : OpponentOutOfReach;
    }

    bool Outlines::PastFullDamage(const Position& at) const {
        return weapon_ && ToBody(at) > weapon_->fullDamageWithin;
    }

    double Outlines::ToBody(const Position& at) const {
        constexpr double BodyRadius = 35;
        return Away(eye_, at) - BodyRadius;
    }

    FightView::Outline Outlines::Light(FightView::Outline color, const Strength& strength, const Position& at, float share, float flash) const {
        constexpr double Nearby = 500, Faraway = 2000;
        const double away = std::hypot(at.x - eye_.x, at.y - eye_.y);
        const auto farness = static_cast<float>(std::clamp((away - Nearby) / (Faraway - Nearby), 0.0, 1.0));
        const float strong = (std::min)(std::lerp(strength.nearby, strength.faraway, farness) + flash, 1.0f) * share;
        for (std::size_t channel = 0; channel < color.size(); ++channel)
            color[channel] = (std::min)(std::lerp(color[channel], Flashed[channel], flash), 1.0f) * strong;
        return color;
    }

} // namespace MatchLedger::Ui::Detail
