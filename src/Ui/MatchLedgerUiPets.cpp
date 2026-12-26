#include "Ui/MatchLedgerUiPets.h"

#include <algorithm>
#include <cmath>
#include <memory>

namespace MatchLedger::Ui::Detail {

    namespace {
        // Its frames come every half second, so frames further apart than this aren't one stretch of a way.
        constexpr float LongestStep = 0.75f;

        const PieceRecord* PetIn(std::span<const PieceRecord> frame, const PieceRecord& pet) {
            const auto found = std::ranges::find_if(frame, [&pet](const PieceRecord& each) { return each.kind == pet.kind && each.id == pet.id; });
            return found != frame.end() ? std::to_address(found) : nullptr;
        }

        const PieceRecord* Before(std::span<const PieceRecord> pieces, const PieceRecord& pet) {
            return PetIn(PieceFrameAt(pieces, std::nextafter(pet.at, -FLT_MAX)), pet);
        }

        const PieceRecord* After(std::span<const PieceRecord> pieces, const PieceRecord& pet) {
            return PetIn(PieceFrameAfter(pieces, PieceFrameAt(pieces, pet.at)), pet);
        }

        Position PlaceOf(const PieceRecord& pet) {
            return {pet.x, pet.y, pet.z};
        }

        float Apart(const Position& a, const Position& b) {
            return static_cast<float>(std::hypot(b.x - a.x, b.y - a.y, b.z - a.z));
        }

        Position Between(const Position& a, const Position& b, double share) {
            return {a.x + (b.x - a.x) * share, a.y + (b.y - a.y) * share, a.z + (b.z - a.z) * share};
        }

        // A pet's rush at someone, of which only the hit is recorded: it gathers itself, rushes, strikes and goes back to where
        // it stood.
        struct Rush {
            float gathers = 0;
            float leaves = 0;
            float hits = 0;
            float turnsBack = 0;
            float back = 0;
            Position stood;
            Position struck;
        };

        std::optional<Rush> RushAt(std::span<const PieceRecord> pieces, std::span<const CombatRecord> combat, const PieceRecord& pet, const ChampionAssets::PieceLook& look, float strikeSeconds, float clock) {
            constexpr float LongestRush = 4;
            constexpr float ReturnSpeed = 1500; // m_fStunRushTweenSpeedFeetPerSec, from 130 down to 80 feet a second.
            for (const CombatRecord& hit : Window(combat, clock - LongestRush, clock + LongestRush)) {
                if (hit.device != look.rushDevice || !HitCode(hit) || hit.source != pet.owner || SummonOf(hit) != pet.bot) continue;
                const PieceRecord* stood = PetIn(PieceFrameAt(pieces, hit.at), pet);
                if (!stood) continue;
                Rush rush{.hits = hit.at, .turnsBack = hit.at + strikeSeconds, .struck = {hit.x, hit.y, hit.z}};
                if (const auto* there = After(pieces, *stood); there && there->at <= rush.turnsBack) rush.struck = PlaceOf(*there);
                const auto leavesFrom = [&](const PieceRecord& from) { return hit.at - Apart(PlaceOf(from), rush.struck) / look.rushSpeed; };
                while (stood && stood->at > leavesFrom(*stood))
                    stood = Before(pieces, *stood);
                if (!stood) continue;
                rush.stood = PlaceOf(*stood);
                rush.leaves = leavesFrom(*stood);
                rush.gathers = rush.leaves - look.rushGathers;
                rush.back = rush.turnsBack + Apart(rush.stood, rush.struck) / ReturnSpeed;
                if (clock >= rush.gathers && clock < rush.back + LongestStep) return rush;
            }
            return std::nullopt;
        }

        void ShowRush(const Rush& rush, const PieceRecord& pet, const ChampionAssets::Model& model, float clock, PetMoment& moment) {
            constexpr std::size_t MovementAbility = 2;
            const auto& clips = *model.clips;
            const auto& chain = model.moves.abilities[MovementAbility];
            moment.Play(clips, chain.start, rush.gathers, 1, rush.hits);
            if (chain.start >= 0) moment.Play(clips, chain.hold, rush.gathers + clips.all[static_cast<std::size_t>(chain.start)].seconds, 1, rush.hits, true);
            moment.Play(clips, model.moves.tree.movementSwitched, rush.hits);

            moment.wispSince.reset();
            moment.arrives = clock < rush.turnsBack ? rush.hits : rush.back;
            if (clock >= rush.turnsBack) moment.wispSince = rush.turnsBack;
            const auto share = [clock](float from, float to) { return to > from ? std::clamp((clock - from) / (to - from), 0.0f, 1.0f) : 1.0f; };
            if (clock < rush.turnsBack) {
                constexpr double Degrees = 57.29577951308232;
                moment.where = Between(rush.stood, rush.struck, share(rush.leaves, rush.hits));
                if (clock >= rush.leaves) moment.yaw = static_cast<float>(std::atan2(rush.struck.y - rush.stood.y, rush.struck.x - rush.stood.x) * Degrees);
            } else if (pet.at < rush.back) {
                moment.where = Between(rush.struck, rush.stood, share(rush.turnsBack, rush.back));
            }
        }
    } // namespace

    void PetMoment::Play(const ChampionModel::Clips& clips, int clip, float start, float rate, float ends, bool loops) {
        if (clip < 0 || !(rate > 0)) return;
        const float seconds = clips.all[static_cast<std::size_t>(clip)].seconds / rate;
        if (!loops) ends = (std::min)(ends, start + seconds);
        plays.push_back({clip, start, rate, ends, seconds, loops, ends});
    }

    ChampionModel::Pose PetMoment::PoseAt(const ChampionModel::Clips& clips, float clock) const {
        const FightPose::ClipPlay* latest = nullptr;
        for (const auto& play : plays)
            if (play.start <= clock && clock < play.ends && (!latest || play.start >= latest->start)) latest = &play;
        return latest ? IntroThenLoop(clips, latest->loops ? -1 : latest->clip, latest->loops ? latest->clip : -1, (clock - latest->start) * latest->rate) : ChampionModel::Pose{};
    }

    PetMoment PetAt(std::span<const PieceRecord> pieces, std::span<const CombatRecord> combat, const PieceRecord& pet, const ChampionAssets::PieceLook* look, const ChampionAssets::Model* model, float clock) {
        constexpr float LooksBack = 5;
        constexpr float RunsFaster = 50;
        PetMoment moment{PlaceOf(pet), static_cast<float>(pet.yaw)};

        const PieceRecord* from = &pet;
        for (const auto* before = Before(pieces, *from); before && clock - before->at <= LooksBack; before = Before(pieces, *from))
            from = before;
        float left = 0;
        float speedBefore = 0;
        const auto speedOf = [](const PieceRecord& start, const PieceRecord* end) {
            const float span = end ? end->at - start.at : 0;
            return span > 0 && span <= LongestStep ? Apart(PlaceOf(start), PlaceOf(*end)) / span : 0;
        };
        const PieceRecord* next = nullptr;
        for (const auto* to = After(pieces, *from); to && from->at <= clock; from = to, to = next) {
            next = After(pieces, *to);
            const float speed = speedOf(*from, to);
            // The last step of a way is over before its frame, as slow as it looks beside the one before.
            const bool last = speed >= RunsFaster && speedOf(*to, next) < RunsFaster;
            const float over = last && speedBefore > speed ? from->at + (to->at - from->at) * speed / speedBefore : to->at;
            if (speed >= RunsFaster) {
                if (speedBefore < RunsFaster) left = from->at;
                moment.arrives = over;
            }
            if (from == &pet && speed > 0) {
                const float share = std::clamp((clock - pet.at) / (over - pet.at), 0.0f, 1.0f);
                moment.where = Between(moment.where, PlaceOf(*to), share);
                moment.yaw += share * std::remainder(static_cast<float>(to->yaw - pet.yaw), 360.0f);
            }
            speedBefore = speed;
        }
        const bool asWisp = look && !look->wisp.empty();
        moment.runs = clock < moment.arrives && !asWisp;
        if (asWisp && moment.arrives > -FLT_MAX) moment.wispSince = left;
        if (!look || !model || !model->clips) return moment;

        const auto& tree = model->moves.tree;
        if (look->rushDevice && tree.movementSwitched >= 0)
            if (const auto rush = RushAt(pieces, combat, pet, *look, model->clips->all[static_cast<std::size_t>(tree.movementSwitched)].seconds, clock)) ShowRush(*rush, pet, *model, clock, moment);
        moment.Play(*model->clips, tree.introduction, pet.bornAt);
        if (moment.wispSince && moment.arrives <= clock) moment.Play(*model->clips, model->moves.support.start, moment.arrives);
        return moment;
    }

    std::optional<IllusionEnd> EndOfIllusion(std::span<const PieceRecord> pieces, const PlayerStreams& ying, const PieceRecord& pet, float shatterSeconds, float clock) {
        constexpr unsigned ShatterSlot = 16;
        constexpr int Resonance = 16366; // Her talent with which any that dies goes off.
        // How much sooner or later than its seconds after the use one was seen to go off.
        constexpr float Sooner = 0.35f, Later = 0.1f;
        const auto isDead = [](const PieceRecord& frame) { return (frame.flags & PieceDead) != 0; };
        // With her talent Life Exchange it is another mode, which leaves them alone.
        const auto isShatter = [](const AbilityRecord& use) { return use.code == static_cast<std::uint8_t>(EventCode::Start) && use.mode == 0; };

        const PieceRecord* alive = &pet;
        while (alive && isDead(*alive) && clock - alive->at < EffectsPlayOutWithin)
            alive = Before(pieces, *alive);
        if (!alive || isDead(*alive)) return std::nullopt;
        const auto uses = Window(ying.abilities[static_cast<std::size_t>(AbilityIndex(ShatterSlot))].View(), alive->at - shatterSeconds - Later, clock);
        if (!isDead(pet) && std::ranges::none_of(uses, isShatter)) return std::nullopt;

        const PieceRecord* dead = alive;
        while (dead && !isDead(*dead) && dead->at < clock + shatterSeconds + LongestStep)
            dead = After(pieces, *dead);
        if (!dead || !isDead(*dead)) return std::nullopt;

        const auto held = HeldLoadouts(ying.loadout.View());
        IllusionEnd end{.at = dead->at, .alive = alive, .goesOff = !held.empty() && held.back().talent == Resonance};
        for (const AbilityRecord& use : uses) {
            if (!isShatter(use) || use.at > dead->at) continue;
            end.sentAt = use.at;
            if (use.at + shatterSeconds - Sooner > dead->at) continue;
            end.at = std::clamp(use.at + shatterSeconds, alive->at, dead->at);
            end.goesOff = true;
            break;
        }

        return end;
    }

} // namespace MatchLedger::Ui::Detail
