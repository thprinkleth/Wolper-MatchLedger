#include "Ui/MatchLedgerUiFightScene.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <map>
#include <memory>
#include <numbers>
#include <optional>
#include <span>
#include <vector>

#include "FightView/MatchLedgerShotFlight.h"
#include "Product/MatchLedgerQuality.h"
#include "Support/MatchLedgerMath.h"

namespace MatchLedger::Ui::Detail {

    namespace {
        // How many times as wide as its table says the deployable's area is with the talent and cards its owner took.
        float Widened(const ChampionAssets::PieceLook& look, const PlayerStreams& owner) {
            if (look.widenedBy.empty()) return 1;
            const auto loadouts = HeldLoadouts(owner.loadout.View());
            if (loadouts.empty()) return 1;
            const LoadoutRecord& taken = loadouts.back();
            const auto share = [&look](int device, int level) {
                const auto found = look.widenedBy.find(device);
                return found == look.widenedBy.end() ? 0.0f : found->second * static_cast<float>(level);
            };
            float wide = 1 + share(taken.talent, 1);
            for (std::size_t slot = 0; slot < std::size(taken.cards); ++slot)
                wide += share(taken.cards[slot], taken.cardLevels[slot]);
            return wide;
        }

        // The longest a decal of any shot lasts in the game's tables.
        constexpr float LongestMark = 10;

        // A decal that a shot or an ability left on the map.
        struct Mark {
            enum class SeenBy : std::uint8_t {
                Everyone,
                Shooter,
                Others
            };

            double at = 0; // By the clock that is showing.
            float lasts = 0;
            std::uint8_t shooter = 0; // Their stream slot.
            SeenBy seenBy = SeenBy::Everyone;
            Effects::Placed decal;
            Effects::Vec3 where, into, up;

            bool GoneBy(double clock) const {
                return at + lasts <= clock;
            }
        };

        Math::Vec3 PointOf(const Effects::Vec3& v) {
            return {v.x, v.y, v.z};
        }

        // Where the top of a shot's decal points on the surface.
        Effects::Vec3 TopOf(const MapHit& hit, float turnedBy) {
            // On a wall the game takes up for the shot's way (CalculateOrientedDecalRotation).
            constexpr float SteepestFloor = 0.5f;
            const Math::Vec3 normal = PointOf(hit.normal);
            const Math::Vec3 way = std::abs(normal.z) <= SteepestFloor ? Math::Vec3{0, 0, 1} : PointOf(hit.way);
            const Math::Vec3 aside = std::abs(normal.x) < std::abs(normal.y) ? Math::Vec3{1, 0, 0} : Math::Vec3{0, 1, 0};
            const Math::Vec3 straight = Math::Normalized(way - normal * Math::Dot(way, normal), Math::Normalized(Math::Cross(normal, aside)));

            constexpr double Random = 1 / 4294967296.0; // Of the 32 bits of a hash, a share of one.
            const auto turn = static_cast<float>((hit.seed * 0x9e3779b9u * Random * 2 - 1) * turnedBy * std::numbers::pi / 180);
            const Math::Vec3 top = straight * std::cos(turn) + Math::Cross(normal, straight) * std::sin(turn);
            return {top.x, top.y, top.z};
        }

        std::span<const Effects::ShotMark> MarksIn(const std::shared_ptr<const Effects::ShotEffects>& effects) {
            return effects ? std::span(effects->marks) : std::span<const Effects::ShotMark>();
        }

        void AddMarks(const MapHit& hit, std::span<const Effects::ShotMark> leaves, std::uint8_t shooter, Mark::SeenBy seenBy, std::vector<Mark>& marks) {
            for (const Effects::ShotMark& left : leaves) {
                if (left.role != hit.role && left.role != Effects::Role::Extra) continue;
                Mark mark{hit.at, (std::min)(left.lifetime, LongestMark), shooter, seenBy, left.decal, EffectVector(hit.where)};
                if (left.sizedAt > 0) mark.decal.scale *= hit.distance / left.sizedAt;
                mark.into = {-hit.normal.x, -hit.normal.y, -hit.normal.z};
                mark.up = TopOf(hit, left.turnedBy);
                marks.push_back(mark);
            }
        }

        // The way into the wall that a thrown body crashed into, nothing where none stands there.
        std::optional<Math::Vec3> IntoWallMet(const Math::Vec3& thrownFrom, const Math::Vec3& crashedAt) {
            constexpr std::array<double, 3> Body{35, 35, 40}; // Half its size, less at the feet, which slide over the floor.
            constexpr float Reach = 96;                       // As far as the game looks (HandleWallKnockbackHit).
            constexpr float SteepestFloor = 0.7f;             // On which one lands and doesn't crash.
            const auto world = ShotFlight::WorldCollision();
            if (!world) return std::nullopt;
            const auto flown = Math::Normalized(crashedAt - thrownFrom);
            for (const Math::Vec3& way : {flown, Math::Normalized({flown.x, flown.y, 0})}) {
                const Math::Vec3 before = crashedAt - way * Reach, after = crashedAt + way * Reach;
                const auto wall = world->SweepBox({before.x, before.y, before.z}, {after.x, after.y, after.z}, Body);
                if (wall && wall->normal[2] < SteepestFloor) return Math::Vec3{-wall->normal[0], -wall->normal[1], -wall->normal[2]};
            }
            return std::nullopt;
        }

        // The marks of one match, worked out for all shots fired within a stretch of the clock at a time.
        class MatchMarks {
        public:
            // Those that may still lie there at the clock, by when they came. Works out what is new for it: at once, or no more
            // than a little of it.
            std::span<const Mark> At(const Snapshot& s, double clock, bool atOnce, bool mayLoad) {
                constexpr auto Budget = std::chrono::milliseconds(1);
                constexpr auto TriedEvery = std::chrono::milliseconds(50); // Until what it waits for has been read.
                const long long first = StretchAt((std::max)(clock - LongestMark - ShotFlight::LongestFlight, 0.0));
                const long long last = StretchAt(clock) + 1; // What is next, ahead of time.
                const float recordedUntil = s.active || s.following ? static_cast<float>(s.seconds) : FLT_MAX;
                bool changed = first != first_ || last != last_;
                const auto started = std::chrono::steady_clock::now();
                std::map<int, FightPose::Track> tracks;
                for (long long number = last; mayLoad && number >= first; --number) {
                    Stretch& stretch = stretches_[number];
                    if (!stretch.Wanted(number, recordedUntil) || (!atOnce && started < stretch.tried + TriedEvery)) continue;
                    if (tracks.empty()) tracks = FightTracks(s, Everything(s));
                    stretch.marks = Work(s, tracks, number, stretch.known);
                    stretch.recordedUntil = recordedUntil;
                    stretch.tried = started;
                    changed = true;
                    if (!atOnce && std::chrono::steady_clock::now() > started + Budget) break;
                }
                if (changed) Gather(first, last);
                return gathered_;
            }

        private:
            static constexpr double Seconds = 0.5; // A stretch.

            struct Stretch {
                std::vector<Mark> marks;
                bool known = false;
                float recordedUntil = 0; // How far the recording reached when it was worked out.
                std::chrono::steady_clock::time_point tried;

                bool Wanted(long long number, float reachesNow) const {
                    // What a shot hit can come after it by as long as it flies, and a recording that grows brings more of that.
                    constexpr float SettlesWithin = ShotFlight::LongestFlight + 1;
                    constexpr float Growth = 0.25f;
                    if (!known) return true;
                    return recordedUntil < static_cast<double>(number + 1) * Seconds + SettlesWithin && reachesNow >= recordedUntil + Growth;
                }
            };

            static long long StretchAt(double clock) {
                return static_cast<long long>(std::floor(clock / Seconds));
            }

            // The whole match as a fight that hides no one, so that no window of a view decides what is known of a shot.
            static Fight Everything(const Snapshot& s) {
                Fight everything;
                everything.end = s.seconds;
                everything.whole = true;
                everything.showsEveryone = true;
                return everything;
            }

            struct Throw {
                float at = 0;
                std::vector<const CombatRecord*> crash; // Whom the crash hit, the one thrown among them.
            };

            // Those of Khan's ultimate between two moments. Whoever it threw hits everyone around them with its second fire mode as
            // they crash, unless it has ended by then. One crash can be recorded over a few ticks.
            static std::vector<Throw> ThrowsOf(const Snapshot& s, std::uint8_t slot, unsigned equip, float from, float to) {
                constexpr std::uint8_t Generic1 = 0x50, CrashMode = 1;
                std::vector<Throw> throws;
                bool flying = false;
                for (const FlashRecord& record : Window(s.streams->OwnFlash(slot), from, to)) {
                    if (record.player != slot || record.slot != equip) continue;
                    const auto code = static_cast<EventCode>(record.code);
                    if (record.code == Generic1) {
                        throws.push_back({record.at});
                        flying = true;
                    }
                    if (code == EventCode::Stop || code == EventCode::Interrupt || code == EventCode::InterruptAlternate) flying = false;
                    if (!flying || code != EventCode::Hit || record.mode != CrashMode) continue;

                    std::vector<const CombatRecord*>& crash = throws.back().crash;
                    for (const CombatRecord& hurt : Window(s.streams->Combat().View(), record.at, record.at)) {
                        // The amount tells it from what he did to whom he held, which can come at the same time.
                        const bool ofCrash = hurt.source == slot && static_cast<EventCode>(hurt.code) == EventCode::Hit && hurt.amount == record.value;
                        if (ofCrash && std::ranges::find(crash, &hurt) == crash.end()) crash.push_back(&hurt);
                    }
                }
                return throws;
            }

            // The mark of whoever Khan's ultimate threw lies on the wall they crashed into, those of the others point away from
            // the crash (TgDevice_VanguardUlt.TriggerAoE, TgDeviceForm_VanguardUlt.Hit).
            static void AddCrashMarks(const Snapshot& s, const std::map<int, FightPose::Track>& tracks, const FightPose::Track& track, const ChampionAssets::AbilityMark& left, std::uint8_t slot, unsigned equip, double from, double to, std::vector<Mark>& marks) {
                constexpr float LongestThrow = 1.1f;
                for (const Throw& thrown : ThrowsOf(s, slot, equip, static_cast<float>(from) - LongestThrow, static_cast<float>(to) + LongestThrow)) {
                    // He held whoever was nearest to him as he threw.
                    const auto thrower = BodyAt(track, thrown.at);
                    if (!thrower) continue;
                    const CombatRecord* held = nullptr;
                    Math::Vec3 heldAt;
                    float nearest = FLT_MAX;
                    for (const CombatRecord* hit : thrown.crash) {
                        const auto other = tracks.find(PlayerOfSlot(s, hit->target));
                        const auto body = other == tracks.end() ? std::nullopt : BodyAt(other->second, thrown.at);
                        if (!body) continue;
                        const Math::Vec3 at = PointOf(EffectVector(body->at));
                        const float away = Math::Distance(at, PointOf(EffectVector(thrower->at)));
                        if (away >= nearest) continue;
                        held = hit;
                        heldAt = at;
                        nearest = away;
                    }
                    if (!held) continue;

                    const Math::Vec3 crashedAt{held->x, held->y, held->z};
                    for (const CombatRecord* hit : thrown.crash) {
                        if (hit->at < from || hit->at >= to) continue;
                        const auto into = hit == held ? IntoWallMet(heldAt, crashedAt) : Math::Normalized(Math::Vec3{hit->x, hit->y, hit->z} - crashedAt);
                        if (!into) continue;
                        const Math::Vec3 up = Math::Normalized(Math::Vec3{0, 0, 1} - *into * into->z, {1, 0, 0});
                        marks.push_back({hit->at, (std::min)(left.lifetime, LongestMark), slot, Mark::SeenBy::Everyone, left.decal, {hit->x, hit->y, hit->z}, {into->x, into->y, into->z}, {up.x, up.y, up.z}});
                    }
                }
            }

            // What a player's abilities left on the ground between two moments. False while something it needs is being read.
            static bool AddAbilityMarks(const Snapshot& s, const std::map<int, FightPose::Track>& tracks, const FightPose::Track& track, const Player& player, std::uint8_t slot, double from, double to, std::vector<Mark>& marks) {
                const ChampionAssets::Look look = LookOf(player);
                ChampionAssets::RequestAbilityEffects(look);
                const auto effects = ChampionAssets::ReadAbilityEffects(look);
                if (!effects) return false;
                if (std::ranges::all_of(effects->marks, &std::vector<ChampionAssets::AbilityMark>::empty)) return true;
                const auto [status, model, error] = ChampionAssets::Read(look);
                if (status == ChampionAssets::Status::Loading) {
                    ChampionAssets::Request(std::span(&look, 1));
                    return false;
                }
                if (!model) return true;

                const auto doings = DoingsOf(s, player.id);
                const double lead = ActionsLead(s, player.id);
                const auto until = static_cast<float>(to + lead);
                for (std::size_t ability = 0; ability < effects->marks.size(); ++ability) {
                    const auto use = effects->marks[ability].empty() ? std::nullopt : FightPose::LatestUse(doings, ability, until);
                    const float fired = use ? FightPose::FirstFireOf(doings.abilities[ability], *use, until) : FLT_MAX;
                    for (const ChampionAssets::AbilityMark& left : effects->marks[ability]) {
                        if (left.crash) {
                            AddCrashMarks(s, tracks, track, left, slot, ChampionMoves::AbilityEquipSlotOf[ability], from, to, marks);
                            continue;
                        }
                        if (!use) continue;
                        const auto span = SpanOf(left.when, {use->start, use->end, use->start, fired, fired, fired < FLT_MAX ? fired : -1}, 0, until);
                        const double at = span ? span->since - lead : to;
                        const auto body = at >= from && at < to ? BodyAt(track, static_cast<float>(at)) : std::nullopt;
                        if (!body) continue;
                        const Effects::Vec3 facing = Facing(body->yaw, 0);
                        Mark mark{at, (std::min)(left.lifetime, LongestMark), slot, Mark::SeenBy::Everyone, left.decal};
                        mark.where = EffectVector({body->at.x + facing.x * left.ahead, body->at.y + facing.y * left.ahead, body->at.z - model->Feet()});
                        mark.into = {0, 0, -1};
                        mark.up = left.ahead > 0 ? Effects::Vec3{facing.y, -facing.x, 0} : facing;
                        marks.push_back(mark);
                    }
                }
                return true;
            }

            static std::vector<Mark> Work(const Snapshot& s, const std::map<int, FightPose::Track>& tracks, long long number, bool& known) {
                std::vector<Mark> marks;
                known = true;
                const Fight everything = Everything(s);
                const double from = static_cast<double>(number) * Seconds, to = static_cast<double>(number + 1) * Seconds;
                const auto ids = s.streams->PlayerIds();
                for (std::size_t slot = 0; slot < ids.size(); ++slot) {
                    const Player* player = PlayerById(s, ids[slot]);
                    if (!player) continue;
                    const auto shooter = static_cast<std::uint8_t>(slot);
                    if (const auto track = tracks.find(player->id); track != tracks.end()) known &= AddAbilityMarks(s, tracks, track->second, *player, shooter, from, to, marks);
                    const MapHits hits = MapHitsOf(s, everything, tracks, *player, from, to);
                    known &= hits.known;
                    for (const MapHit& hit : hits.hits) {
                        const auto shown = MarksIn(hit.effects);
                        const auto own = MarksIn(hit.ownEffects);
                        const bool alike = std::ranges::equal(shown, own);
                        AddMarks(hit, shown, shooter, alike ? Mark::SeenBy::Everyone : Mark::SeenBy::Others, marks);
                        if (!alike) AddMarks(hit, own, shooter, Mark::SeenBy::Shooter, marks);
                    }
                }

                const SetOffBombs setOff = BombsSetOff(s, static_cast<float>(from), static_cast<float>(to));
                known &= setOff.known;
                for (const SetOffBomb& bomb : setOff.bombs) {
                    MapHit hit{bomb.at, bomb.where, bomb.normal, {-bomb.normal.x, -bomb.normal.y, -bomb.normal.z}};
                    hit.seed = static_cast<std::uint32_t>(bomb.id);
                    hit.role = Effects::Role::Detonated;
                    AddMarks(hit, MarksIn(bomb.effects), bomb.owner, Mark::SeenBy::Everyone, marks);
                }
                return marks;
            }

            void Gather(long long first, long long last) {
                first_ = first;
                last_ = last;
                gathered_.clear();
                for (auto stretch = stretches_.lower_bound(first); stretch != stretches_.end() && stretch->first <= last; ++stretch)
                    gathered_.insert(gathered_.end(), stretch->second.marks.begin(), stretch->second.marks.end());
                std::ranges::stable_sort(gathered_, {}, &Mark::at);
            }

            std::map<long long, Stretch> stretches_;
            // Those of the stretches from first to last.
            std::vector<Mark> gathered_;
            long long first_ = 0;
            long long last_ = -1;
        };

        MatchMarks& MarksOf(const Snapshot& s) {
            struct Kept {
                std::weak_ptr<const Streams> streams;
                MatchMarks marks;
            };

            static std::map<const Streams*, Kept> matches;
            std::erase_if(matches, [](const auto& match) { return match.second.streams.expired(); });
            Kept& kept = matches[s.streams.get()];
            kept.streams = s.streams;
            return kept.marks;
        }

        // The effects of the shot that a bomb came from: its owner's newest before a moment that turns into one of its kind.
        // Null for none of theirs that is read.
        std::shared_ptr<const Effects::ShotEffects> EffectsOfThrown(const Snapshot& s, std::uint8_t owner, int bomb, float before, bool& known) {
            const Player* player = PlayerById(s, PlayerOfSlot(s, owner));
            if (!player) return nullptr;
            const ChampionAssets::Look look = LookOf(*player);
            const auto shots = Window(s.streams->Of(owner).shots.View(), 0.0f, before);
            for (auto shot = shots.rbegin(); shot != shots.rend(); ++shot) {
                const auto style = ChampionAssets::ReadShotStyle(shot->device, shot->mode, look);
                known &= style->kind != ChampionAssets::ShotKind::Unknown;
                if (style->ballistics.becomes == bomb) return style->effects;
            }
            return nullptr;
        }

        // Which way the map's surface faces that something lies against, up where there is none.
        Effects::Vec3 SurfaceBehind(const Position& at) {
            constexpr double Reach = 40;
            constexpr std::array<Position, 6> Ways{{{0, 0, -1}, {1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}}};
            Effects::Vec3 normal{0, 0, 1};
            const auto world = ShotFlight::WorldCollision();
            if (!world) return normal;
            float nearest = 1;
            for (const Position& way : Ways) {
                const auto hit = world->Trace(at, {at.x + way.x * Reach, at.y + way.y * Reach, at.z + way.z * Reach});
                if (!hit || hit->fraction >= nearest) continue;
                nearest = hit->fraction;
                normal = {hit->normal[0], hit->normal[1], hit->normal[2]};
            }
            return normal;
        }

        // The height of the floor no more than a step below a body's feet.
        std::optional<double> FloorUnder(const Position& body, double feet) {
            constexpr double Step = 35;
            const auto world = ShotFlight::WorldCollision();
            const auto hit = world ? world->Trace(body, {body.x, body.y, body.z - feet - Step}) : std::nullopt;
            return hit ? std::optional(body.z - (feet + Step) * hit->fraction) : std::nullopt;
        }

    } // namespace

    SetOffBombs BombsSetOff(const Snapshot& s, float from, float to) {
        constexpr float ListsLag = 1; // Behind what they list.
        SetOffBombs found;
        const Streams& streams = *s.streams;
        const auto index = streams.DeployableIndex().View();
        for (const FlashRecord& press : Window(streams.Flash().View(), from, to)) {
            if (press.at >= to || press.code != static_cast<std::uint8_t>(EventCode::Start) || !IsAbilityEquipSlot(press.slot)) continue;
            const ListIndexRecord* last = LastAt(index, press.at);
            for (const ListIndexRecord& list : Window(index, last ? last->at : press.at, press.at + ListsLag))
                for (const DeployableRecord& entry : ListAt(index, streams.Deployables().View(), list.at)) {
                    if (entry.owner != press.player || entry.flags & DeployableDestroyed || std::ranges::any_of(found.bombs, [&entry](const SetOffBomb& bomb) { return bomb.id == entry.id; })) continue;
                    const auto look = ChampionAssets::ReadDeployable(WornDeployable(entry.type, PlayerById(s, PlayerOfSlot(s, entry.owner))));
                    found.known &= look != nullptr;
                    if (!look || look->setOffBySlot != press.slot || ShotFlight::SetOffAt(streams, list, entry, press.slot, press.at) != press.at) continue;

                    SetOffBomb bomb{press.at, entry.id, entry.owner, {entry.x, entry.y, entry.z}};
                    if (const PieceRecord* actor = ShotFlight::ActorOf(streams, entry.id, press.at)) {
                        bomb.where = {actor->x, actor->y, actor->z};
                        bomb.normal = Facing(actor->yaw, actor->pitch);
                    } else {
                        bomb.normal = SurfaceBehind(bomb.where);
                    }
                    bomb.effects = EffectsOfThrown(s, entry.owner, entry.type, press.at, found.known);
                    if (bomb.effects) found.bombs.push_back(std::move(bomb));
                }
        }
        return found;
    }

    std::vector<Effects::Placed> OverItsArea(std::span<const Effects::Placed> systems, const ChampionAssets::PieceLook& look, const PlayerStreams& owner) {
        std::vector<Effects::Placed> over(systems.begin(), systems.end());
        const float wide = Widened(look, owner);
        if (wide == 1) return over;
        const auto area = ChampionAssets::AreaParameters(look.radius * wide);
        for (auto& placed : over) {
            if (Effects::IsDecal(placed.system)) {
                placed.scale *= wide;
            } else {
                placed.system = Effects::WithParameters(placed.system, area);
            }
        }
        return over;
    }

    std::vector<Effects::Placed> FireOf(std::span<const Effects::Placed> spots, float radius, int heat) {
        const auto burns = [heat](int at) { return heat == at ? 1.0f : 0.0f; };
        const std::array<Effects::Parameter, 5> parameters{{{"damageradius", radius}, {"damageradiusuu", radius}, {"a_spawn", burns(3)}, {"b_spawn", burns(2)}, {"c_spawn", burns(1)}}};
        std::vector<Effects::Placed> fire(spots.begin(), spots.end());
        for (auto& placed : fire)
            placed.system = Effects::WithParameters(placed.system, parameters);
        return fire;
    }

    void PlaceMarks(const Snapshot& s, const Fight& fight, double clock, int watching, int viewersTeam, bool atOnce, bool mayLoad, std::vector<Effects::Placement>& out) {
        const Quality::Settings settings = Quality::Effective();
        if (!settings.dynamicDecals || settings.maxActiveDecals <= 0 || !s.streams || !ShotFlight::WorldCollision()) return;

        struct Shooter {
            bool shows = false;
            bool watched = false;
            Effects::Relation relation = Effects::Relation::Enemy;
        };

        std::array<Shooter, StreamPlayers> shooters{};
        const auto ids = s.streams->PlayerIds();
        for (std::size_t slot = 0; slot < ids.size(); ++slot) {
            const Player* player = PlayerById(s, ids[slot]);
            if (!player || HiddenWhileFightRuns(s, fight, *player)) continue;
            const bool watched = player->id == watching;
            const bool friendly = player->team == (viewersTeam >= 0 ? viewersTeam : 0);
            shooters[slot] = {true, watched, watched ? Effects::Relation::Owner : friendly ? Effects::Relation::Friendly : Effects::Relation::Enemy};
        }

        // As TgDecalManager keeps them: one more than there may be at once takes the place of the oldest.
        const auto most = static_cast<std::size_t>(settings.maxActiveDecals);
        std::vector<const Mark*> lying;
        for (const Mark& mark : MarksOf(s).At(s, clock, atOnce, mayLoad)) {
            if (mark.at > clock) break;
            const Shooter& shooter = shooters[mark.shooter];
            if (!shooter.shows || mark.at + LongestMark <= clock) continue;
            if (mark.seenBy != Mark::SeenBy::Everyone && shooter.watched != (mark.seenBy == Mark::SeenBy::Shooter)) continue;
            if (lying.size() >= most) std::erase_if(lying, [&mark](const Mark* other) { return other->GoneBy(mark.at); });
            if (lying.size() >= most) lying.erase(lying.begin());
            lying.push_back(&mark);
        }

        for (const Mark* mark : lying) {
            Effects::Placement placed;
            placed.at = mark->where;
            placed.forward = mark->into;
            placed.up = mark->up;
            placed.age = static_cast<float>(clock - mark->at);
            placed.relation = shooters[mark->shooter].relation;
            PlaceSystems(std::span(&mark->decal, 1), placed, out);
        }
    }

    void PlaceDropShadow(const Position& over, double floor, bool mayLoad, std::vector<Effects::Placement>& out) {
        static const Effects::Placed Shadow = [] {
            Effects::Decal decal;
            decal.width = decal.height = 150;
            decal.flat = true;
            decal.material = decal.friendly = "god_commonassets.materials.fx_player_meshshadow";
            return Effects::Placed{Effects::InternDecal(decal), 1};
        }();
        if (mayLoad) Effects::Request(std::span(&Shadow, 1));

        constexpr double OverFloor = 4;
        Effects::Placement placed;
        placed.at = EffectVector({over.x, over.y, floor + OverFloor});
        placed.forward = {0, 0, -1};
        placed.up = {1, 0, 0};
        PlaceSystems(std::span(&Shadow, 1), placed, out);
    }

    void PlaceDropShadow(const FightView::Actor& actor, const FightPose::Track& track, double moment, bool mayLoad, std::vector<Effects::Placement>& out) {
        const auto model = ChampionAssets::Read(actor.look).model;
        if (!model) return;

        // As UTgDropShadowDecalComponent::UpdatePosition has it.
        const double feet = model->Feet();
        double floor = actor.where.z - feet;
        if (track.fall) {
            if (std::isinf(track.fall->drop)) return;
            floor = track.fall->from.z - track.fall->drop - feet;
        } else if (const double stood = FightPose::LastOnGround(track, moment); stood < moment) {
            // Some dashes keep to the ground, which only the floor right there tells.
            const bool falls = (FightPose::PointAt(track, moment)->flags & TrackFalling) != 0;
            if (const auto under = falls ? std::nullopt : FloorUnder(actor.where, feet)) {
                floor = *under;
            } else if (const auto then = BodyAt(track, static_cast<float>(stood))) {
                floor = FloorUnder(then->at, feet).value_or(then->at.z - feet);
                // Fallen past it, they have it as far under them as it would be over them.
                floor = (std::min)(floor, 2 * actor.where.z - floor);
            }
        }

        PlaceDropShadow(actor.where, floor, mayLoad, out);
    }

} // namespace MatchLedger::Ui::Detail
