#include "Ui/MatchLedgerUiScreenEffects.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <memory>
#include <numbers>
#include <optional>
#include <string>
#include <vector>

namespace MatchLedger::Ui::Detail {

    namespace {
        float LensDistance(const FightView::Camera& camera, float distFromCamera) {
            constexpr float DegreesToRadians = 0.017453292f, Tan40 = 0.83909963f;
            return distFromCamera * Tan40 * camera.aspect / std::tan(camera.fieldOfView * 0.5f * DegreesToRadians);
        }
    } // namespace

    ViewAxes AxesOf(const FightView::Camera& camera) {
        const float cy = std::cos(camera.yaw), sy = std::sin(camera.yaw), cp = std::cos(camera.pitch), sp = std::sin(camera.pitch);
        return {{cp * cy, cp * sy, sp}, {-sy, cy, 0}, {-sp * cy, -sp * sy, cp}};
    }

    std::pair<Effects::Vec3, Effects::Vec3> LensPlace(const FightView::Camera& camera) {
        constexpr float DistFromCamera = 225;
        const Position eye = FightView::EyeOf(camera);
        const Effects::Vec3 ahead = AxesOf(camera).ahead;
        const float distance = LensDistance(camera, DistFromCamera);
        return {{static_cast<float>(eye.x) + ahead.x * distance, static_cast<float>(eye.y) + ahead.y * distance, static_cast<float>(eye.z) + ahead.z * distance}, {-ahead.x, -ahead.y, -ahead.z}};
    }

    namespace {
        // How much is healed goes in steps for how many crosses come, as each makes a system of its own.
        constexpr int HealingSteps = 4;

        const Effects::Placed& LowHealthSystem() {
            static const Effects::Placed system{Effects::Intern("FX_Generic_Combat.Particles.FX_Gen_Cbt_LowHealth_A"), 1};
            return system;
        }

        // For each step of how much is healed, and last for a heal so large that it glows.
        std::span<const Effects::Placed> HealingSystems() {
            static const auto systems = [] {
                std::vector<Effects::Placed> made;
                for (int step = 1; step <= HealingSteps + 1; ++step) {
                    const bool critical = step > HealingSteps;
                    const Effects::Parameter parameters[] = {{"Intensity", critical ? 1.0f : static_cast<float>(step) / HealingSteps}, {"Crit", critical ? 1.0f : 0.0f}};
                    made.push_back({Effects::Intern("FX_Generic_Status.Particles.FX_Gen_Stat_Healing_Loop_CAM", parameters), 1});
                }
                return made;
            }();
            return systems;
        }

        // What the game's camera shows for each status its player has (TgPlayerCamera.PlaySlow and the like). It has two more
        // that nobody sees: the stun's is never moved in front of the eye, and r_bIsRevealed comes without the notice that
        // would start the other.
        struct StatusSystems {
            struct OfCategory {
                int category = 0;
                Effects::Placed placed{};
            };

            static Effects::Placed Named(const char* name) {
                return {Effects::Intern(std::string("FX_Generic_Status.Particles.") + name), 1};
            }

            const Effects::Placed frozen = Named("FX_Gen_Stat_Frozen_Active_CAM_A");
            const Effects::Placed dazed = Named("FX_Gen_Stat_Daze_CAM");
            // By an effect group's category, in the game's order, as a group is the first of them it fits.
            const std::array<OfCategory, 13> byCategory{{
                {10858, Named("FX_Gen_Stat_OnFire_CAM")},
                {15053, Named("FX_Gen_Stat_Cleanse_Loop_CAM")}, // Immune to crowd control.
                {15026, Named("FX_Gen_Stat_Bleed_CAM")},
                {10052}, // Knocked back, which shows as the player is thrown, not by the group.
                {10050, Named("FX_Gen_Stat_Rooted_1P_CAM")},
                {10859, Named("FX_Gen_Stat_Poison_Loop_CAM")},
                {17940, Named("FX_Gen_Stat_Poison_Loop_CAM")},
                {10585, Named("FX_Gen_Stat_Crippled_CAM")},
                {15012}, // Marked for one team, and a druid's mark and sight through walls below.
                {15294, Named("FX_Gen_Stat_Mark_of_Death_CAM_A")},
                {17660},
                {10966},
                {10048, Named("FX_Gen_Stat_Slowed_CAM")},
            }};

            struct OfCondition {
                std::uint32_t condition = 0;
                Effects::Placed placed{};
            };
            // By what their pawn itself says it is.
            const std::array<OfCondition, 12> byCondition{{
                {ConditionFrozen, frozen},
                {ConditionDazed, dazed},
                {ConditionOnFire, Named("FX_Gen_Stat_OnFire_CAM")},
                {ConditionImmune, Named("FX_Gen_Stat_Cleanse_Loop_CAM")},
                {ConditionBleeding, Named("FX_Gen_Stat_Bleed_CAM")},
                {ConditionKnockedBack, Named("FX_Gen_Stat_Knockback_1P_CAM")},
                {ConditionRooted, Named("FX_Gen_Stat_Rooted_1P_CAM")},
                {ConditionPoisoned, Named("FX_Gen_Stat_Poison_Loop_CAM")},
                {ConditionCrippled, Named("FX_Gen_Stat_Crippled_CAM")},
                {ConditionMarked, Named("FX_Gen_Stat_Mark_of_Death_CAM_A")},
                {ConditionSlowed, Named("FX_Gen_Stat_Slowed_CAM")},
                {ConditionInSmoke, {Effects::Intern("FX_Env_Atmosphere.Particles.FX_Hidden_1P_CAM"), 1}},
            }};
        };

        const StatusSystems& Statuses() {
            static const StatusSystems systems;
            return systems;
        }

        // Adds one of the camera's systems, and lets it be drawn over the world and the first-person weapon.
        void AddToLens(const Effects::Placed& placed, float age, float activeFor, float told, std::uint32_t seed, const FightPicture& picture, bool mayLoad, std::vector<Effects::Placement>& out, Carrier* carrier = nullptr) {
            const auto loaded = Effects::Read(placed.system);
            if (mayLoad && loaded.status == Effects::Status::Loading) Effects::Request(std::span(&placed, 1), GameFiles::Priority::Urgent);
            if (loaded.system && Effects::Over(*loaded.system, age, activeFor)) return;
            const auto [at, forward] = LensPlace(picture.camera);
            const std::size_t before = out.size();
            AddEffects(std::span(&placed, 1), {at, forward}, age, activeFor, told, seed, Effects::Relation::Owner, out, carrier);
            for (std::size_t added = before; added < out.size(); ++added)
                out[added].foreground = true;
        }

        // Every tenth of a second the game's camera looks at how much its player was healed since, and that is what it shows
        // until it looks again (TgPlayerCamera.Tick).
        struct HealingShown {
            static constexpr float Each = 0.1f;
            static constexpr float Least = 25; // Shows nothing.
            int tenth = 0;                     // Of a second, from the match's start.
            float amount = 0;
            float Begins() const {
                return static_cast<float>(tenth) * Each;
            }

            static int TenthAt(float clock) {
                return static_cast<int>(clock / Each);
            }
        };

        // Worked out once, and carried on while a recording grows.
        std::span<const HealingShown> HealingOf(const Snapshot& s, int slot) {
            static std::weak_ptr<const Streams> foundIn;
            static std::size_t read = 0;
            static std::array<std::vector<HealingShown>, StreamPlayers> healing;
            const auto combat = s.streams->Combat().View();
            if (foundIn.lock() != s.streams || read > combat.size()) {
                foundIn = s.streams;
                read = 0;
                healing = {};
            }
            for (; read < combat.size(); ++read) {
                const CombatRecord& record = combat[read];
                if (record.code != static_cast<std::uint8_t>(EventCode::Healed) || record.target >= StreamPlayers) continue;
                auto& own = healing[record.target];
                const int shown = HealingShown::TenthAt(record.at) + 1;
                if (own.empty() || own.back().tenth != shown) own.push_back({shown});
                own.back().amount += record.amount;
            }
            return healing[static_cast<std::size_t>(slot)];
        }

        float HealingShownIn(std::span<const HealingShown> healing, int tenth) {
            const auto shown = std::lower_bound(healing.begin(), healing.end(), tenth, [](const HealingShown& each, int wanted) { return each.tenth < wanted; });
            return shown != healing.end() && shown->tenth == tenth ? shown->amount : 0;
        }

        // How red the view is for its player's health, as the game's camera eases it (m_fBloodHazeIntensity).
        float RednessAt(std::span<const VitalsRecord> vitals, std::span<const HealingShown> healing, float clock) {
            constexpr float LookBack = 3, Easing = 3, Low = 0.5f, Least = 0.2f, LessWhenHealed = 0.2f;
            const auto share = [](const VitalsRecord& record) { return record.maxHealth ? static_cast<float>(record.health) / static_cast<float>(record.maxHealth) : 1.0f; };
            const auto aim = [&](const VitalsRecord& record) { return 1 - 2 * (std::max)(Least, share(record)); };
            const VitalsRecord* now = LastAt(vitals, clock);
            if (!now || share(*now) > Low) return 0;

            // Settled three seconds back, it closes on each aim in turn as a steady ease does, kept within 0 and 1.
            float at = clock - LookBack;
            const VitalsRecord* first = LastAt(vitals, at);
            float toward = first ? aim(*first) : 0;
            float redness = std::clamp(toward, 0.0f, 1.0f);
            for (int tenth = HealingShown::TenthAt(at); at < clock; ++tenth) {
                const float less = HealingShownIn(healing, tenth) > HealingShown::Least ? LessWhenHealed : 0;
                const float ends = (std::min)(clock, static_cast<float>(tenth + 1) * HealingShown::Each);
                const auto ease = [&](float until) {
                    redness = std::clamp(toward - less + (redness - toward + less) * std::exp(-Easing * (until - at)), 0.0f, 1.0f);
                    at = until;
                };

                for (const VitalsRecord& record : Window(vitals, at, ends)) {
                    ease(record.at);
                    toward = aim(record);
                }
                ease(ends);
            }
            return redness;
        }

        // The red that reaches in from the edges below half health (TgEmitter_CameraEffect_LowHealth), pulsing by the clock.
        void PlaceLowHealth(std::span<const VitalsRecord> vitals, std::span<const HealingShown> healing, const FightPicture& picture, bool mayLoad, std::vector<Effects::Placement>& out) {
            const auto clock = static_cast<float>(picture.clock);
            if (const float redness = RednessAt(vitals, healing, clock); redness > 0) AddToLens(LowHealthSystem(), clock, UntilItGoes, redness, 0, picture, mayLoad, out);
        }

        // The crosses that drift over the view of whoever is healed (TgEmitter_CameraEffect_Heal), one effect for heals that
        // show without a break.
        void PlaceHealing(std::span<const HealingShown> healing, std::uint32_t seed, const FightPicture& picture, bool mayLoad, std::vector<Effects::Placement>& out) {
            constexpr float PlayedOutWithin = 1, FullAt = 100, CriticalAt = 200;
            const auto clock = static_cast<float>(picture.clock);
            const int now = HealingShown::TenthAt(clock);
            // Just short of 1, which tells an effect nothing (Placement::told).
            const float shownNow = (std::min)(HealingShownIn(healing, now) / FullAt, std::nextafter(1.0f, 0.0f));
            auto end = std::upper_bound(healing.begin(), healing.end(), now, [](int tenth, const HealingShown& each) { return tenth < each.tenth; });
            while (end != healing.begin() && std::prev(end)->Begins() + HealingShown::Each + PlayedOutWithin > clock) {
                auto first = std::prev(end);
                if (first->amount <= HealingShown::Least) {
                    end = first;
                    continue;
                }
                const float ends = first->Begins() + HealingShown::Each;
                float most = first->amount;
                for (; first != healing.begin() && std::prev(first)->tenth == first->tenth - 1 && std::prev(first)->amount > HealingShown::Least; --first)
                    most = (std::max)(most, std::prev(first)->amount);
                end = first;

                const int step = (std::min)(static_cast<int>(std::lround(most / FullAt * HealingSteps)), HealingSteps);
                const auto systems = HealingSystems();
                const Effects::Placed& placed = most >= CriticalAt ? systems.back() : systems[static_cast<std::size_t>(step - 1)];
                // All its particles are as opaque as what shows now makes them, those of heals gone by too.
                AddToLens(placed, clock - first->Begins(), ends - first->Begins(), shownNow, seed ^ static_cast<std::uint32_t>(first->tenth) * 40503u, picture, mayLoad, out);
            }
        }

        // A status the camera shows, from the first effect group that puts it on the player to the end of the last.
        struct StatusShown {
            Effects::Placed placed;
            float start = 0;
            float until = 0;
        };

        void AddShown(const Effects::Placed& placed, float start, float until, std::vector<StatusShown>& shown) {
            if (!placed.system) return;
            for (StatusShown& each : shown) {
                if (each.placed != placed || start > each.until || until < each.start) continue;
                each.start = (std::min)(each.start, start);
                each.until = (std::max)(each.until, until);
                return;
            }
            shown.push_back({placed, start, until});
        }

        void AddGroupStatuses(const ChampionAssets::StatusLook& look, float start, float until, std::vector<StatusShown>& shown) {
            constexpr int NoStatus = 17285, Frozen = 15017;
            if (look.dazes) AddShown(Statuses().dazed, start, until, shown);
            if (look.category == NoStatus || look.behavior == NoStatus) return;
            if (look.behavior == Frozen) AddShown(Statuses().frozen, start, until, shown);
            for (const auto& [category, placed] : Statuses().byCategory) {
                if (category != look.category && category != look.behavior) continue;
                AddShown(placed, start, until, shown);
                return;
            }
        }

        // Each condition their pawn is in or was in lately, from when it came to when it went. It is read as seldom as their
        // effect groups, which tell the moment more closely where they put the player in it.
        std::vector<StatusShown> ConditionsShown(std::span<const PlayerStateRecord> states, std::span<const StatusShown> byGroup, float clock) {
            constexpr float PlayedOutWithin = 3;
            std::vector<StatusShown> shown;
            const auto end = std::upper_bound(states.begin(), states.end(), clock + StatusesReadApart, [](float at, const PlayerStateRecord& state) { return at < state.at; });
            for (const auto& [condition, placed] : Statuses().byCondition) {
                const auto holds = [condition](const PlayerStateRecord& state) { return (state.conditions & condition) != 0; };
                for (auto gone = end; gone != states.begin();) {
                    const float until = gone == end ? UntilItGoes : gone->at;
                    if (until < clock - PlayedOutWithin) break;
                    auto first = std::prev(gone);
                    if (holds(*first)) {
                        while (first != states.begin() && holds(*std::prev(first)))
                            --first;
                        shown.push_back({placed, first->at, until});
                        StatusShown& added = shown.back();
                        for (const StatusShown& status : byGroup) {
                            if (status.placed != placed) continue;
                            if (std::abs(status.start - added.start) <= StatusesReadApart) added.start = status.start;
                            if (std::abs(status.until - added.until) <= StatusesReadApart) added.until = status.until;
                        }
                    }
                    gone = first;
                }
            }
            std::erase_if(shown, [clock](const StatusShown& status) { return status.start > clock; });
            return shown;
        }

        // The black fog a Midnight or an Omen's blackout hangs on whoever it blinds (TgDeploy_Midnight): it closes in from
        // afar at first, and thins out at the end.
        FightView::Darkness DarknessOf(const StatusSpan& span, float clock) {
            constexpr int Midnight = 57368, Blackout = 65833;
            constexpr float MidnightRadius = 480, BlackoutRadius = 160, StartsFrom = 0.9f, FirstTimes = 3, ClosesIn = 1.3f, ThinsIn = 0.5f, Densest = 0.045f;
            if (span.entry.group != Midnight && span.entry.group != Blackout) return {};
            const float age = clock - span.start, gone = age - span.lasted;
            const float closed = (std::min)(age / ClosesIn, 1.0f);
            const float thickness = gone > 0 ? (std::max)(1 - gone / ThinsIn, 0.0f) : closed;
            const float radius = span.entry.group == Midnight ? MidnightRadius : BlackoutRadius;
            return {StartsFrom * radius * (FirstTimes + closed * closed * (1 - FirstTimes)), Densest * thickness * thickness};
        }

        // What the effect groups on the player show in front of their camera of their own, and what the camera shows for the
        // statuses they are: by their pawn's word, or in older recordings by the groups' kind.
        // Returns the fog on them.
        FightView::Darkness PlaceStatuses(const Snapshot& s, const Player& player, const PlayerStreams& own, std::uint32_t seed, const FightPicture& picture, bool mayLoad, Carrier& carrier, std::vector<Effects::Placement>& out) {
            FightView::Darkness darkness;
            const auto clock = static_cast<float>(picture.clock);
            std::vector<StatusShown> shown;
            auto [spans, changes] = StatusesOn(s, player, own, clock);
            const std::size_t listed = spans.size();
            AddFiredStatuses(own, clock, spans);
            AddHitStatuses(s, player, clock, spans);
            const auto effects = ChampionAssets::ReadAbilityEffects(LookOf(player));
            const float size = effects ? effects->effectSize : 1;
            const auto body = ShownBodyAt(*carrier.track, clock, true);
            for (std::size_t each = 0; each < spans.size(); ++each) {
                const StatusSpan& span = spans[each];
                if (const FightView::Darkness dark = DarknessOf(span, clock); dark.density > 0) darkness = dark;
                if (mayLoad) ChampionAssets::RequestStatusLooks({&span.entry.group, 1});
                const auto look = ChampionAssets::ReadStatusLook(span.entry.group, size, span.causer ? LookOf(*span.causer) : CauserLook(s, player, span.entry));
                const bool offScreen = each < listed && look->leavesScreenAtOnce && clock >= span.start + span.lasted;
                for (const Effects::Placed& placed : offScreen ? std::span<const Effects::Placed>() : look->onScreen)
                    AddToLens(placed, clock - span.start, span.lasted, 1, seed ^ static_cast<std::uint32_t>(span.entry.group) ^ 0x5000u, picture, mayLoad, out, &carrier);
                for (std::size_t system = 0; body && system < look->systems.size(); ++system)
                    if (look->systems[system].OnPawn()) PlaceStatus(look->systems[system], span, each < listed ? changes : std::span<const float>(), {EffectVector(body->at), Facing(body->yaw, 0)}, nullptr, seed ^ static_cast<std::uint32_t>(span.entry.group) * 40503u ^ static_cast<std::uint32_t>(system), Effects::Relation::Owner, clock, mayLoad, carrier, out);
                if (each < listed) AddGroupStatuses(*look, span.start, span.start + span.lasted, shown);
            }

            if (const PlayerStateRecord* state = LastAt(own.state.View(), clock); state && state->conditions & ConditionsKept) shown = ConditionsShown(own.state.View(), shown, clock);
            for (const StatusShown& status : shown)
                AddToLens(status.placed, clock - status.start, status.until - status.start, 1, seed ^ static_cast<std::uint32_t>(status.start * 100) * 40503u, picture, mayLoad, out, &carrier);
            return darkness;
        }

        // The flash as a portal puts the player out (TgEmitter_CameraEffect_Teleport).
        const Effects::Placed& PortalFlash() {
            static const Effects::Placed flash{Effects::Intern("FX_Generic_Combat.Particles.FX_Gen_Cbt_Teleported_A_CAM"), 1};
            return flash;
        }

        void PlacePortalFlash(const Snapshot& s, int slot, std::uint32_t seed, const FightPicture& picture, bool mayLoad, std::vector<Effects::Placement>& out) {
            constexpr float PlayedOutWithin = 1;
            const auto clock = static_cast<float>(picture.clock);
            for (const FlashRecord& event : Window(s.streams->Flash().View(), clock - PlayedOutWithin, clock)) {
                if (!LeavesPortal(event, slot)) continue;
                AddToLens(PortalFlash(), clock - event.at, UntilItGoes, 1, seed ^ static_cast<std::uint32_t>(event.at * 100) * 40503u, picture, mayLoad, out);
            }
        }

        void PlaceHitMarks(const Snapshot& s, int slot, const std::map<int, FightPose::Track>& tracks, const FightPicture& picture, bool mayLoad, std::vector<Effects::Placement>& out) {
            constexpr float DegreesToRadians = 0.017453292f;
            constexpr float HitDistance = 500, HitLookBack = 10, HitLifeSpan = 10, PeakHalfLife = 1.5f, SumHalfLife = 0.6f, DecayStep = 0.07f, SumShare = 0.4f, PerPoint = 0.00125f, Unfelt = 0.15f;
            constexpr float CritSumShare = 0.2f, CritAt = 1000;
            const auto clock = static_cast<float>(picture.clock);
            struct Side {
                float peak = 0, sum = 0, decayedAt = -FLT_MAX, intensity = 0, hitAt = -FLT_MAX;
                bool critical = false;
                std::uint32_t seed = 0;
            };

            std::array<Side, 8> sides{};
            const float peakRate = -std::numbers::ln2_v<float> / PeakHalfLife, sumRate = -std::numbers::ln2_v<float> / SumHalfLife;
            const auto combat = s.streams->Combat().View();
            for (const CombatRecord& record : Window(combat, clock - HitLookBack, clock)) {
                const auto at = HitSideOf(s, tracks, slot, record);
                if (!at) continue;
                // UpdateDecay: a whole second or more decays at once, anything shorter in steps of 0.07 s.
                Side& side = sides[static_cast<std::size_t>(*at)];
                float since = record.at - side.decayedAt;
                if (since >= 1) {
                    side.peak *= std::exp(since * peakRate);
                    side.sum *= std::exp(since * sumRate);
                    since = 0;
                }
                for (; since >= DecayStep; since -= DecayStep) {
                    side.peak *= std::exp(DecayStep * peakRate);
                    side.sum *= std::exp(DecayStep * sumRate);
                }
                side.decayedAt = record.at - since;
                side.sum += record.amount;
                side.peak = (std::max)(side.peak, record.amount);
                side.intensity = std::clamp((side.peak + (side.sum - side.peak) * SumShare) * PerPoint - Unfelt, 0.0f, 1.0f);
                side.critical = side.peak + (side.sum - side.peak) * CritSumShare >= CritAt;
                side.hitAt = record.at;
                side.seed = SeedOfHit(combat, record) ^ 0x5200u;
            }

            static constexpr const char *Sides = "FX_Generic_Combat.Particles.FX_Gen_Cbt_Screen_Hit_CAM_Sides", *Corner = "FX_Generic_Combat.Particles.FX_Gen_Cbt_Screen_Hit_Corner_CAM", *Top = "FX_Generic_Combat.Particles.FX_Gen_Cbt_Screen_Hit_Top_CAM";
            static constexpr const char* Systems[8] = {Sides, Corner, Top, Corner, Sides, Corner, Sides, Corner};
            const ViewAxes axes = AxesOf(picture.camera);
            const auto inView = [&axes](float ahead, float right, float up) { return Effects::Vec3{axes.ahead.x * ahead + axes.right.x * right + axes.up.x * up, axes.ahead.y * ahead + axes.right.y * right + axes.up.y * up, axes.ahead.z * ahead + axes.right.z * right + axes.up.z * up}; };
            const Effects::Vec3 eye = EffectVector(FightView::EyeOf(picture.camera));
            const float distance = LensDistance(picture.camera, HitDistance);
            const float halfWidth = distance * std::tan(picture.camera.fieldOfView * 0.5f * DegreesToRadians), halfHeight = halfWidth / picture.camera.aspect;
            for (int each = 0; each < 8; ++each) {
                const Side& side = sides[static_cast<std::size_t>(each)];
                if (side.hitAt == -FLT_MAX) continue;
                // Right of the view for sides 0, 1 and 7, left for 3 to 5; the top for 1 to 3 and the bottom for 5 to 7.
                const float across = each <= 1 || each == 7 ? 1.0f : each >= 3 && each <= 5 ? -1.0f : 0.0f;
                const float upward = each >= 1 && each <= 3 ? 1.0f : each >= 5 ? -1.0f : 0.0f;
                const Effects::Vec3 offset = inView(distance, across * halfWidth, upward * halfHeight);
                const Effects::Vec3 at{eye.x + offset.x, eye.y + offset.y, eye.z + offset.z};
                // The game turns the system's x from the view's left round toward its bottom by an eighth for each side.
                const float turn = static_cast<float>(each) * std::numbers::pi_v<float> / 4, c = std::cos(turn), sn = std::sin(turn);
                const Effects::Vec3 forward = inView(0, -c, -sn), up = inView(0, sn, -c);
                // In quarters, as each value is a system of its own.
                const Effects::Parameter parameters[] = {{"Intensity", std::round(side.intensity * 4) / 4}, {"Crit", side.critical ? 1.0f : 0.0f}};
                const Effects::Placed placed{Effects::Intern(Systems[each], parameters), 1};
                if (mayLoad) Effects::Request(std::span(&placed, 1), GameFiles::Priority::Urgent);
                const auto loaded = Effects::Read(placed.system);
                const float age = clock - side.hitAt;
                if (loaded.system && Effects::Over(*loaded.system, age, HitLifeSpan)) continue;
                const std::size_t before = out.size();
                AddEffects(std::span(&placed, 1), {at, forward, up}, age, HitLifeSpan, 1, side.seed, Effects::Relation::Owner, out);
                for (auto added = out.begin() + static_cast<std::ptrdiff_t>(before); added != out.end(); ++added)
                    added->foreground = true;
            }
        }
    } // namespace

    void DarkenEffects(const FightView::Camera& camera, std::vector<Effects::Placement>& effects) {
        const Position eye = FightView::EyeOf(camera);
        for (Effects::Placement& each : effects) {
            if (each.foreground || each.onHands) continue;
            const Position at = each.flight ? ShotFlight::StateAt(*each.flight, each.flightFrom + each.age).at : Position{each.at.x, each.at.y, each.at.z};
            const auto distance = static_cast<float>(std::hypot(at.x - eye.x, at.y - eye.y, at.z - eye.z));
            each.fade *= std::exp(-camera.darkness.density * (std::max)(distance - camera.darkness.from, 0.0f));
        }
    }

    FightView::Darkness PlaceScreenEffects(const Snapshot& s, const Player& player, const std::map<int, FightPose::Track>& tracks, const FightPicture& picture, bool mayLoad, std::vector<Effects::Placement>& out) {
        FightView::Darkness darkness;
        const int slot = s.streams ? SlotOfPlayer(s, player.id) : -1;
        const auto track = tracks.find(player.id);
        if (slot < 0 || track == tracks.end()) return darkness;
        const PlayerStreams& own = s.streams->Of(slot);
        const auto healing = HealingOf(s, slot);
        const auto seed = static_cast<std::uint32_t>(player.id) * 2654435761u;
        if (picture.lensShown) {
            Carrier carrier{&track->second, static_cast<float>(picture.clock)};
            darkness = PlaceStatuses(s, player, own, seed, picture, mayLoad, carrier, out);
            PlaceHealing(healing, seed, picture, mayLoad, out);
            PlacePortalFlash(s, slot, seed, picture, mayLoad, out);
        }
        PlaceLowHealth(own.vitals.View(), healing, picture, mayLoad, out);
        PlaceHitMarks(s, slot, tracks, picture, mayLoad, out);
        return darkness;
    }

    std::optional<int> HitSideOf(const Snapshot& s, const std::map<int, FightPose::Track>& tracks, int slot, const CombatRecord& record) {
        constexpr float Sector = std::numbers::pi_v<float> / 4, Aspect = 1.77778f, OnThemselves = 2;
        constexpr int FromAhead = 2;
        if (record.code != static_cast<std::uint8_t>(EventCode::DamageReceived) || record.target != slot || record.amount <= 0) return std::nullopt;
        const auto own = tracks.find(PlayerOfSlot(s, slot));
        const auto body = own == tracks.end() ? std::nullopt : AimingBodyAt(own->second, record.at);
        if (!body) return std::nullopt;
        const float yaw = body->yaw * std::numbers::pi_v<float> / 180;
        const float dx = record.x - static_cast<float>(body->at.x), dy = record.y - static_cast<float>(body->at.y);
        if (std::hypot(dx, dy) < OnThemselves) return FromAhead;
        const float ahead = dx * std::cos(yaw) + dy * std::sin(yaw), right = dy * std::cos(yaw) - dx * std::sin(yaw);
        const float turned = std::atan2(ahead * Aspect, right) / Sector;
        const int below = static_cast<int>(std::floor(turned));
        return ((turned - static_cast<float>(below) <= 0.5f ? below : below + 1) % 8 + 8) % 8;
    }

    std::uint32_t SeedOfHit(std::span<const CombatRecord> combat, const CombatRecord& record) {
        return static_cast<std::uint32_t>(&record - combat.data()) * 2654435761u;
    }

    void AddLastHit(const Snapshot& s, const std::map<int, FightPose::Track>& tracks, int player, const ChampionAssets::Hands& hands, double moment, ChampionModel::Pose& pose) {
        // Longer than any control throws them about.
        constexpr float LookBack = 1;
        using enum ChampionMoves::HitFrom;
        constexpr std::array<ChampionMoves::HitFrom, 8> BySide{Right, Front, Front, Front, Left, Back, Back, Back};
        if (hands.moves.hitReactions.empty() || !s.streams) return;
        const auto clock = static_cast<float>(moment);
        const int slot = SlotOfPlayer(s, player);
        const auto combat = s.streams->Combat().View();
        const auto recent = Window(combat, clock - LookBack, clock);
        for (auto record = recent.rbegin(); record != recent.rend(); ++record) {
            const auto side = HitSideOf(s, tracks, slot, *record);
            if (!side) continue;
            FightPose::AddHitReaction(pose, hands.moves.hitReactions, BySide[static_cast<std::size_t>(*side)], record->amount, clock - record->at, SeedOfHit(combat, *record) ^ 0x5300u);
            return;
        }
    }

    std::span<const Effects::Placed> CommonScreenEffects() {
        static const auto systems = [] {
            const auto healing = HealingSystems();
            std::vector<Effects::Placed> all(healing.begin(), healing.end());
            all.insert(all.end(), {LowHealthSystem(), PortalFlash(), Statuses().frozen, Statuses().dazed});
            for (const auto& [category, placed] : Statuses().byCategory)
                if (placed.system) all.push_back(placed);
            return all;
        }();
        return systems;
    }

} // namespace MatchLedger::Ui::Detail
