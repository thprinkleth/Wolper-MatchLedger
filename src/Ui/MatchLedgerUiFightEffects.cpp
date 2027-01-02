#include "Ui/MatchLedgerUiFightScene.h"
#include "Ui/MatchLedgerUiFightDeaths.h"
#include "Ui/MatchLedgerUiOutlines.h"
#include "Ui/MatchLedgerUiPets.h"
#include "Ui/MatchLedgerUiOwnActions.h"
#include "Ui/MatchLedgerUiReplayHud.h"
#include "Ui/MatchLedgerUiRewards.h"
#include "Ui/MatchLedgerUiScreenEffects.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <numbers>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "Anticheat/DeviceCatalogue.h"
#include "Anticheat/EquipPoints.h"
#include "Anticheat/FlashEventLayout.h"
#include "Assets/MatchLedgerMapScript.h"
#include "Assets/MatchLedgerObjectiveMap.h"
#include "FightView/MatchLedgerDecals.h"
#include "FightView/MatchLedgerFightAim.h"
#include "FightView/MatchLedgerMapEffects.h"
#include "FightView/MatchLedgerShotFlight.h"
#include "Product/MatchLedgerQuality.h"
#include "Support/MatchLedgerMath.h"
#include "src/Game/ChampionNames.h"

namespace MatchLedger::Ui::Detail {

    namespace {
        // The newest press of the alternate fire's toggles by a moment: its ToggleOn, its Fire, where the way in ended, and its
        // ToggleOff, then the Generic1 that ends the way out. FLT_MAX for any not (yet) recorded.
        struct SightPress {
            float on = 0;
            float fired = FLT_MAX;
            float off = FLT_MAX;
            float outEnds = FLT_MAX;
        };

        std::optional<SightPress> SightPressAt(std::span<const FlashRecord> flash, std::uint8_t player, float clock) {
            constexpr std::uint8_t AltFireSlot = 16, ToggleOn = 0x56, ToggleOff = 0x57, Generic1 = 0x50;
            constexpr float LookBack = 30, LongestWayOut = 1;
            const auto mine = [player](const FlashRecord& record) { return record.player == player && record.slot == AltFireSlot; };
            const auto before = Window(flash, clock - LookBack, clock);
            const auto on = std::find_if(before.rbegin(), before.rend(), [&](const FlashRecord& record) { return mine(record) && record.code == ToggleOn; });
            if (on == before.rend()) return std::nullopt;
            SightPress press{on->at};
            for (const FlashRecord& record : Window(flash, on->at, clock + LookBack)) {
                if (!mine(record) || record.at <= on->at) continue;
                if (record.code == ToggleOn) break;
                if (press.off == FLT_MAX && press.fired == FLT_MAX && record.code == static_cast<std::uint8_t>(EventCode::Fire)) press.fired = record.at;
                if (press.off == FLT_MAX && record.code == ToggleOff) press.off = record.at;
                if (press.off != FLT_MAX && record.code == Generic1) {
                    if (record.at - press.off <= LongestWayOut) press.outEnds = record.at;
                    break;
                }
            }
            return press;
        }

        float SightShare(std::span<const FlashRecord> flash, std::uint8_t player, float sightIn, float sightOut, float clock) {
            const auto press = SightPressAt(flash, player, clock);
            if (!press) return 0;
            const float wayIn = press->fired != FLT_MAX ? press->fired - press->on : sightIn;
            const auto inAt = [&](float moment) { return wayIn > 0 ? std::clamp((moment - press->on) / wayIn, 0.0f, 1.0f) : 1.0f; };
            if (clock < press->off) return inAt(clock);
            // The way out takes the post-hit delay for the share of the way in made and ends with Generic1
            // (TgDevice_ToggleWithLockout), which a press back in before then leaves out.
            const float wasIn = inAt(press->off);
            const float outEnds = press->outEnds != FLT_MAX ? press->outEnds : press->off + sightOut * wasIn;
            if (outEnds <= press->off) return 0;
            return wasIn * (1 - std::clamp((clock - press->off) / (outEnds - press->off), 0.0f, 1.0f));
        }

        std::optional<float> FiredAt(std::span<const AbilityRecord> stream, float clock) {
            const auto use = FightPose::LatestUse(stream, clock);
            if (!use || clock >= use->end) return std::nullopt;
            const auto byTime = [](const AbilityRecord& record, float at) { return record.at < at; };
            for (auto record = std::lower_bound(stream.begin(), stream.end(), use->start, byTime); record != stream.end() && record->at <= clock; ++record)
                if (record->code == static_cast<std::uint8_t>(EventCode::Fire)) return record->at;
            return std::nullopt;
        }

        float RecordedZoom(std::span<const MeterRecord> meters, float clock) {
            constexpr std::ptrdiff_t LongestLook = 256;
            if (meters.empty()) return 0;
            const auto* newest = LastAt(meters, clock);
            const std::ptrdiff_t at = newest ? newest - meters.data() : 0, count = static_cast<std::ptrdiff_t>(meters.size());
            for (std::ptrdiff_t step = 0; step < LongestLook; ++step) {
                if (at - step >= 0 && meters[static_cast<std::size_t>(at - step)].zoom > 0) return meters[static_cast<std::size_t>(at - step)].zoom;
                if (at + step < count && meters[static_cast<std::size_t>(at + step)].zoom > 0) return meters[static_cast<std::size_t>(at + step)].zoom;
            }
            return 0;
        }

        // The charge starts with the scope's Fire, or with the end of a use of the weapon that reaches into the scope, and
        // over again with the end of each shot (TgPawn_Kinessa.OnDeviceFormFire and OnDeviceFormStopFire).
        SniperMarks SniperMarksAt(std::span<const FlashRecord> flash, std::uint8_t player, float fired, float chargeSeconds, float clock) {
            constexpr std::uint8_t WeaponSlot = 1;
            constexpr float LongestUse = 2;
            float charges = fired, shot = -1;
            bool inUse = false;
            for (const FlashRecord& record : Window(flash, fired - LongestUse, clock)) {
                if (record.player != player || record.slot != WeaponSlot) continue;
                const auto code = static_cast<EventCode>(record.code);
                const bool stops = code == EventCode::Stop || code == EventCode::Interrupt || code == EventCode::InterruptAlternate;
                if (code == EventCode::Fire)
                    inUse = true;
                else if (stops)
                    inUse = false;
                else
                    continue;
                if (record.at <= fired)
                    charges = inUse ? FLT_MAX : fired;
                else if (stops)
                    charges = record.at;
                else
                    shot = record.at;
            }
            return {.opened = clock - fired, .charging = charges != FLT_MAX ? clock - charges : -1, .chargeSeconds = chargeSeconds, .shot = shot >= 0 ? clock - shot : -1};
        }

    } // namespace

    ScopeView ScopeAt(const Snapshot& s, const Player& player, double clock, bool mayLoad) {
        constexpr unsigned AltFireSlot = 16;
        const PlayerStreams* streams = s.StreamsOf(player.id);
        if (!streams) return {};
        const auto at = static_cast<float>(clock);
        const auto altStream = streams->abilities[static_cast<std::size_t>(AbilityIndex(AltFireSlot))].View();
        const auto* alt = LastAt(altStream, at);
        if (!alt) return {};
        if (mayLoad) ChampionAssets::RequestDeviceViews({&alt->device, 1});
        const auto view = ChampionAssets::ReadDeviceView(alt->device);
        if (view->overlay) HudArt::RequestMovieArt(*view->overlay);
        const auto ids = s.streams->PlayerIds();
        const auto slot = std::find(ids.begin(), ids.end(), player.id);
        const auto flash = s.streams->Flash().View();
        const auto flashPlayer = static_cast<std::uint8_t>(slot - ids.begin());
        if (view->scopeFieldOfView > 0 && !view->overlay) {
            const float share = slot == ids.end() ? 0 : SightShare(flash, flashPlayer, view->sightIn, view->sightOut, at);
            if (share <= 0) return {};
            return {view->scopeFieldOfView, std::nullopt, share, view->sightLens ? view->sightLens->At(share) : 0.0f};
        }
        // A scope is up from its Fire to its ToggleOff. Its uses can't tell: a press back in within 0.2 s, as quick hops in and
        // out of Kinessa's scope are, joins two uses into one.
        const bool sniper = view->overlay == MovieArt::Art::SniperScope;
        float fired = 0, closed = -1;
        if (const auto press = slot == ids.end() ? std::nullopt : SightPressAt(flash, flashPlayer, at)) {
            if (at < press->fired || at >= press->off + (sniper ? SniperMarks::ClosingSeconds : 0)) return {};
            fired = press->fired;
            if (at >= press->off) closed = at - press->off;
        } else if (const auto since = FiredAt(altStream, at)) {
            fired = *since;
        } else {
            return {};
        }

        ScopeView scope;
        if (sniper) {
            int weapon = WeaponAt(streams->shots.View(), at);
            if (!weapon) weapon = HudArt::DevicesOf(player.profile).weapon;
            if (mayLoad) ChampionAssets::RequestDeviceViews({&weapon, 1});
            scope.sniper = SniperMarksAt(flash, flashPlayer, fired, ChampionAssets::ReadDeviceView(weapon)->scopeChargeSeconds, at);
            scope.sniper->closed = closed;
            // UIHudSniper goes by this skin's number itself.
            constexpr int ValentinaSkin = 27295;
            scope.sniper->valentina = player.skin == ValentinaSkin;
            if (scope.sniper->valentina) HudArt::RequestMovieArt(MovieArt::Art::ValentinaScope);
            if (closed >= 0) return scope;
        }

        // While the device is being read, a recorded zoom still narrows the view.
        scope.fieldOfView = view->scopeFieldOfView > 0 ? view->scopeFieldOfView : sniper || !view->known ? RecordedZoom(streams->meters.View(), at) : 0;
        scope.overlay = view->overlay;
        return scope;
    }

    FightPose::Magazine HeldMagazine(const Snapshot& s, const Player& player, double clock) {
        const PlayerStreams* streams = s.StreamsOf(player.id);
        const int weapon = streams ? WeaponAt(streams->shots.View(), static_cast<float>(clock)) : 0;
        ChampionAssets::RequestDeviceViews({&weapon, 1});
        return {weapon ? ChampionAssets::ReadShotStyle(weapon, 0)->clip : 0, ChampionAssets::ReadDeviceView(weapon)};
    }

    namespace {
        constexpr std::uint8_t AltFireEquip = 16;

        float StartAmmo(const FlashRecord& event) {
            return static_cast<float>(event.packed >> LocalAnticheat::FlashEventLayout::kExtraShift);
        }

        bool AltFireOf(const FlashRecord& event, std::uint8_t player) {
            return event.player == player && event.slot == AltFireEquip;
        }

        // The most ammo a player's alternate fire started with in the whole recording, which cards can raise above its
        // clip, read once as the recording grows.
        float MostStartAmmoOf(const Streams& streams, std::uint8_t player) {
            struct Read {
                const Streams* streams = nullptr;
                float firstAt = 0;
                std::size_t read = 0;
                float most = 0;
            };

            static std::map<std::uint8_t, Read> reads;
            const auto flash = streams.Flash().View();
            if (flash.empty()) return 0;
            Read& read = reads[player];
            if (read.streams != &streams || read.firstAt != flash.front().at || read.read > flash.size()) read = {&streams, flash.front().at};
            for (; read.read < flash.size(); ++read.read) {
                const FlashRecord& event = flash[read.read];
                if (AltFireOf(event, player) && event.code == static_cast<std::uint8_t>(EventCode::Start)) read.most = (std::max)(read.most, StartAmmo(event));
            }
            return read.most;
        }

        constexpr float MostEnergy = EnergyView::PerBox * EnergyView::Boxes;

        bool OfKoga(const MeterRecord* meter) {
            return meter && static_cast<MeterKind>(meter->kind) == MeterKind::Koga;
        }

        // How the energy goes on from a reading up to the next.
        struct EnergyGlide {
            float from = 0;
            float begins = 0;
            float perSecond = 0;

            float At(float at) const {
                return std::clamp(from + perSecond * (std::max)(at - begins, 0.0f), 0.0f, MostEnergy);
            }
        };

        // It is read four times a second and kept when it changes. In between it goes on as before, up to a spend or a
        // refill, which come at once.
        EnergyGlide GlideAfter(std::span<const MeterRecord> meters, const MeterRecord* last) {
            constexpr float ReadSeconds = 0.25f;
            constexpr float FastestPerSecond = 30; // Of what comes and goes by the second.
            if (last == &meters.back()) return {last->meter, last->at};

            const auto perSecond = [&](const MeterRecord* to) -> std::optional<float> {
                if (to == meters.data()) return std::nullopt;
                const float rate = (to->meter - to[-1].meter) / std::clamp(to->at - to[-1].at, 0.01f, ReadSeconds);
                return std::abs(rate) <= FastestPerSecond ? std::optional(rate) : std::nullopt;
            };
            return {last->meter, (std::max)(last->at, last[1].at - ReadSeconds), perSecond(last + 1).value_or(perSecond(last).value_or(0.0f))};
        }

    } // namespace

    std::optional<float> EnergyOf(const PlayerStreams& streams, float at) {
        const auto meters = streams.meters.View();
        const MeterRecord* last = LastAt(meters, at);
        return OfKoga(last) ? std::optional(GlideAfter(meters, last).At(at)) : std::nullopt;
    }

    std::optional<float> EnergyReached(const PlayerStreams& streams, float amount, float from, float at) {
        const auto meters = streams.meters.View();
        float until = at;
        for (const MeterRecord* last = LastAt(meters, at); OfKoga(last) && until > from; --last) {
            const EnergyGlide glide = GlideAfter(meters, last);
            if (glide.from < amount && glide.At(until) >= amount) {
                const float reached = glide.begins + (amount - glide.from) / glide.perSecond;
                return reached > from ? std::optional(reached) : std::nullopt;
            }
            if (last == meters.data()) break;
            until = last->at;
            if (glide.from >= amount && GlideAfter(meters, last - 1).At(until) < amount) return until > from ? std::optional(until) : std::nullopt;
        }
        return std::nullopt;
    }

    std::optional<EnergyView> EnergyAt(const Snapshot& s, const Player& player, double clock) {
        const PlayerStreams* streams = s.StreamsOf(player.id);
        if (!streams) return std::nullopt;
        const auto at = static_cast<float>(clock);
        const auto energy = EnergyOf(*streams, at);
        if (!energy) return std::nullopt;
        HudArt::RequestMovieArt(MovieArt::Art::Energy);

        const auto* state = LastAt(streams->state.View(), at);
        if (*energy >= MostEnergy && state && (state->flags & StateInShop)) return std::nullopt;

        constexpr float PulseSeconds = EnergyView::PulseFrames / EnergyView::FramesPerSecond;
        EnergyView view{*energy / EnergyView::PerBox};
        for (int box = 0; box < EnergyView::Boxes; ++box)
            if (const auto full = EnergyReached(*streams, EnergyView::PerBox * static_cast<float>(box + 1), at - PulseSeconds, at)) view.pulses[static_cast<std::size_t>(box)] = 1 + static_cast<int>((at - *full) * EnergyView::FramesPerSecond);
        return view;
    }

    float MoonlightAt(const Snapshot& s, const Player& player, const ChampionAssets::DeviceView& view, float at) {
        const auto flashPlayer = static_cast<std::uint8_t>(SlotOfPlayer(s, player.id));
        // Each heal arrow's start records the Moonlight before the arrow spends it. Cards raise the most she holds and, as
        // far as recordings show, the refill alike; a refill starts about half a second after the heal stops.
        const float most = (std::max)(view.clip, MostStartAmmoOf(*s.streams, flashPlayer));
        const float perSecond = (std::max)(view.ammoPerSecond * most / view.clip, 1.0f), perShot = view.modeAmmo.front().perShot;
        constexpr float RefillWait = 0.5f;
        // Twice a refill from empty: a start further away than this says nothing about now.
        const float reach = 2 * (most / perSecond + RefillWait);

        const FlashRecord* last = nullptr;
        const FlashRecord* next = nullptr;
        float stoppedAt = -1;
        for (const FlashRecord& event : Window(s.streams->Flash().View(), at - reach, at + reach)) {
            if (!AltFireOf(event, flashPlayer)) continue;
            const auto code = static_cast<EventCode>(event.code);
            if (code == EventCode::Start) {
                if (event.at <= at) {
                    last = &event;
                    stoppedAt = -1;
                } else if (!next) {
                    next = &event;
                }
            } else if ((code == EventCode::Stop || code == EventCode::Interrupt || code == EventCode::InterruptAlternate) && last && stoppedAt < 0 && !next) {
                stoppedAt = event.at;
            }
        }

        float moonlight = most;
        if (!last) {
            if (next) moonlight = StartAmmo(*next);
        } else {
            const float spent = (std::max)(StartAmmo(*last) - perShot, 0.0f);
            if (stoppedAt < 0 || stoppedAt > at) {
                // Within a heal, down toward the next arrow's start, or what this one left at the stop.
                const bool nextInHeal = next && (stoppedAt < 0 || next->at <= stoppedAt);
                const float until = nextInHeal ? next->at : stoppedAt;
                const float to = nextInHeal ? StartAmmo(*next) : spent;
                const float share = until > last->at ? std::clamp((at - last->at) / (until - last->at), 0.0f, 1.0f) : 1.0f;
                moonlight = StartAmmo(*last) + (to - StartAmmo(*last)) * share;
            } else {
                const float filling = stoppedAt + RefillWait;
                float rate = perSecond;
                float from = filling;
                if (next && StartAmmo(*next) < most - perShot * 0.5f) {
                    // Not full again by the next heal: up at the refill's rate so as to meet the next start.
                    const float rise = (std::max)(StartAmmo(*next) - spent, 0.0f);
                    from = (std::max)(stoppedAt, next->at - rise / perSecond);
                    rate = next->at > from ? rise / (next->at - from) : 0;
                } else if (next && next->at > filling) {
                    // Full by the next heal, however much faster than the tables say the cards made it.
                    rate = (std::max)(perSecond, (most - spent) / (next->at - filling));
                }
                moonlight = spent + rate * (std::max)(at - from, 0.0f);
            }
        }
        return std::clamp(moonlight / most, 0.0f, 1.0f);
    }

    namespace {
        // TgDevice_BarrageFire.GetTargetingAim: whoever stands closest to the line of sight, in a cone that begins behind the eye.
        std::optional<Position> OpponentAimedAt(const Snapshot& s, const std::map<int, FightPose::Track>& opponents, const Position& eye, const Position& along, float clock) {
            constexpr double Behind = 12 * 16, Cone = 0.9961947; // The cosine of 5 degrees.
            const Position from{eye.x - along.x * Behind, eye.y - along.y * Behind, eye.z - along.z * Behind};
            std::optional<Position> aimedAt;
            double closest = Cone;
            for (const auto& [id, track] : opponents) {
                const PlayerStreams* streams = s.StreamsOf(id);
                const auto at = StandingAt(track, clock);
                if (!at || (streams && Playback::DeadAt(streams->state.View(), clock))) continue;
                const Position to{at->x - from.x, at->y - from.y, at->z - from.z};
                const double ahead = to.x * along.x + to.y * along.y + to.z * along.z, close = ahead / std::hypot(to.x, to.y, to.z);
                if (ahead <= Behind || close <= closest) continue;
                if (const auto world = ShotFlight::WorldCollision(); world && world->Trace(eye, *at)) continue;
                aimedAt = at;
                closest = close;
            }
            return aimedAt;
        }

        std::optional<Position> OpponentHolding(const std::map<int, FightPose::Track>& opponents, const Position& point, float clock) {
            constexpr double BodyRadius = 45, BodyHalfHeight = 100;
            for (const auto& [id, track] : opponents)
                if (const auto at = StandingAt(track, clock); at && std::hypot(point.x - at->x, point.y - at->y) <= BodyRadius && std::abs(point.z - at->z) <= BodyHalfHeight) return at;
            return std::nullopt;
        }

        BinocularsView BinocularsAt(const Snapshot& s, const Player& player, const FightPose::Track* own, const std::map<int, FightPose::Track>& opponents, const FightEyes& eyes, float shown, float clock) {
            constexpr int Shells = 3;
            constexpr float ArrowsTween = 0.1f, RadiansPerDegree = 0.017453292f;
            BinocularsView view;
            view.yaw = static_cast<int>(std::lround(eyes.yaw / 360.0f * 65536.0f)) & 0xFFFF;
            const float yaw = eyes.yaw * RadiansPerDegree, pitch = eyes.pitch * RadiansPerDegree;
            const Position along{std::cos(pitch) * std::cos(yaw), std::cos(pitch) * std::sin(yaw), std::sin(pitch)};
            if (const auto target = OpponentAimedAt(s, opponents, eyes.at, along, clock)) {
                const auto pawn = own ? StandingAt(*own, clock) : std::nullopt;
                const Position from = pawn.value_or(eyes.at);
                view.target = true;
                view.range = static_cast<float>(std::hypot(target->x - from.x, target->y - from.y, target->z - from.z));
            }

            struct Shell {
                float at, refire;
            };

            // The player's own game fires at the press.
            const float acting = clock + static_cast<float>(ActionsLead(s, player.id));
            std::vector<Shell> shells;
            const int slot = SlotOfPlayer(s, player.id);
            for (const FlashRecord& event : Window(s.streams->Flash().View(), shown, acting)) {
                const auto* point = LocalAnticheat::EquipPoints::Find(event.slot);
                if (event.player != slot || event.code != static_cast<std::uint8_t>(EventCode::Start) || !point || point->group != LocalAnticheat::EquipPoints::Group::Support) continue;
                const int left = static_cast<int>(event.packed >> LocalAnticheat::FlashEventLayout::kExtraShift);
                view.shellsUsed = std::clamp(Shells + 1 - left, 0, Shells);
                shells.push_back({event.at, event.value});
            }
            const auto refireAt = [&shells](float at) {
                const auto last = std::find_if(shells.rbegin(), shells.rend(), [at](const Shell& shell) { return shell.at <= at; });
                return last == shells.rend() || last->refire <= 0 ? 0.0f : (std::max)(0.0f, last->refire - (at - last->at)) / last->refire;
            };

            view.refire = refireAt(acting);
            // The lock changes as the scene comes up locked, at each shell and when its wait runs out; the arrows tween then.
            const auto lockedAt = [&](float at) { return at >= shown && view.target && refireAt(at) <= 0; };
            std::vector<float> changes{shown};
            for (const Shell& shell : shells) {
                changes.push_back(shell.at);
                changes.push_back(shell.at + shell.refire);
            }
            constexpr float JustBefore = 1e-3f;
            float changed = -FLT_MAX;
            for (const float at : changes)
                if (at <= acting && lockedAt(at) != lockedAt(at - JustBefore)) changed = (std::max)(changed, at);
            view.arrowsMoved = changed > -FLT_MAX ? (std::min)(1.0f, (acting - changed) / ArrowsTween) : 1.0f;
            return view;
        }

        SevenView SevenAt(const PlayerStreams& streams, const FightPose::Track* own, const std::map<int, FightPose::Track>& opponents, int ultimate, std::optional<float> fired, float clock) {
            constexpr int StartDistance = 50, Frames = 100;
            constexpr double DistanceUnit = 16;
            SevenView view;
            view.fireMode = FireModeAt(streams, clock);
            view.ult = fired.has_value();
            if (!view.ult || !own) return view;
            int distance = StartDistance;
            for (const ShotRecord& shot : Window(streams.shots.View(), *fired, clock)) {
                const auto from = shot.device == ultimate ? StandingAt(*own, shot.at) : std::nullopt;
                const auto target = from ? OpponentHolding(opponents, {shot.x, shot.y, shot.z}, shot.at) : std::nullopt;
                if (target) distance = static_cast<int>(std::hypot(target->x - from->x, target->y - from->y, target->z - from->z) / DistanceUnit);
            }
            view.circleFrame = std::clamp(Frames - 1 - distance, 0, Frames - 1);
            return view;
        }

    } // namespace

    int FireModeAt(const PlayerStreams& streams, float clock) {
        constexpr int Modes = 3;
        constexpr unsigned AltFireSlot = 16;
        const auto cycler = streams.abilities[static_cast<std::size_t>(AbilityIndex(AltFireSlot))].View();
        const auto usesBetween = [cycler](float from, float to) { return static_cast<int>(std::count_if(cycler.begin(), cycler.end(), [&](const AbilityRecord& record) { return record.at > from && record.at <= to && record.code == static_cast<std::uint8_t>(EventCode::Fire); })); };
        const auto shots = streams.shots.View();
        const auto primary = [](const ShotRecord& shot) { return shot.slot <= 1; };
        const auto upTo = std::upper_bound(shots.begin(), shots.end(), clock, [](float at, const ShotRecord& shot) { return at < shot.at; });
        if (const auto last = std::find_if(std::make_reverse_iterator(upTo), shots.rend(), primary); last != shots.rend()) return (last->mode + usesBetween(last->at, clock)) % Modes;
        if (const auto next = std::find_if(upTo, shots.end(), primary); next != shots.end()) return ((next->mode - usesBetween(clock, next->at)) % Modes + Modes) % Modes;
        return usesBetween(-FLT_MAX, clock) % Modes;
    }

    void TakeUltimateScenes(const Snapshot& s, const Fight& fight, const std::map<int, FightPose::Track>& tracks, const Player& player, const FightEyes& eyes, double moment, bool mayLoad, FightPicture& picture) {
        constexpr unsigned UltimateSlot = 2;
        constexpr std::size_t LoadoutUltimate = 1;
        const PlayerStreams* streams = s.StreamsOf(player.id);
        if (!streams) return;
        const auto clock = static_cast<float>(moment);
        const auto ult = streams->abilities[static_cast<std::size_t>(AbilityIndex(UltimateSlot))].View();
        int device = HudArt::DevicesOf(player.profile).ultimate;
        if (const auto* loadout = LastAt(streams->loadout.View(), clock); loadout && loadout->devices[LoadoutUltimate] > 0) device = loadout->devices[LoadoutUltimate];
        if (const auto* last = LastAt(ult, clock)) device = last->device;
        if (device <= 0) return;
        if (mayLoad) ChampionAssets::RequestDeviceViews({&device, 1});
        const auto view = ChampionAssets::ReadDeviceView(device);
        const auto overlay = view->overlay;
        if (overlay != MovieArt::Art::Binoculars && overlay != MovieArt::Art::SevenUlt) return;
        HudArt::RequestMovieArt(*overlay);
        const auto fired = FiredAt(ult, clock);
        if (fired && (picture.watchedDead || picture.outsideEyes)) return;
        // Opponents a running live fight hides stay out, as they do from the picture.
        std::map<int, FightPose::Track> opponents;
        for (const auto& [id, track] : tracks)
            if (const Player* other = PlayerById(s, id); other && other->team != player.team && !HiddenWhileFightRuns(s, fight, *other)) opponents.emplace(id, track);
        const auto own = tracks.find(player.id);
        const FightPose::Track* ownTrack = own != tracks.end() ? &own->second : nullptr;
        if (overlay == MovieArt::Art::Binoculars && fired) {
            picture.binoculars = BinocularsAt(s, player, ownTrack, opponents, eyes, *fired, clock);
            if (view->sightOut > 0) picture.binoculars->timeLeft = std::clamp(1 - (clock - *fired) / view->sightOut, 0.0f, 1.0f);
        }
        if (overlay == MovieArt::Art::SevenUlt) picture.seven = SevenAt(*streams, ownTrack, opponents, device, fired, clock);
    }

    namespace {
        // A change of stance counts from the server's word of it, though the hands play it from the press.
        float LensOf(const ChampionAssets::Hands& hands, const FightPose::Doings& doings, double clock) {
            return hands.swappedFieldOfView > 0 && FightPose::InSecondStance(hands.moves.abilities, doings, static_cast<float>(clock)).value_or(false) ? hands.swappedFieldOfView : hands.fieldOfView;
        }
    } // namespace

    std::optional<FightView::Hands> HandsAt(const Snapshot& s, const Player& player, const std::map<int, FightPose::Track>& tracks, double clock, bool mayLoad) {
        const ChampionAssets::Look look{player.profile, player.skin, player.weaponSkin, player.champion};
        if (mayLoad) ChampionAssets::RequestHands(look);
        const auto loaded = ChampionAssets::ReadHands(look);
        const auto track = tracks.find(player.id);
        if (!loaded.hands || track == tracks.end()) return std::nullopt;
        const double lead = ActionsLead(s, player.id), acting = clock + lead;
        const auto doings = HandDoingsOf(s, player.id, acting);
        auto pose = FightPose::ChooseHands(*loaded.hands, track->second, doings, clock, lead);
        if (!pose.count) return std::nullopt;
        AddLastHit(s, tracks, player.id, *loaded.hands, clock, pose);
        FightView::Hands hands{look, pose};
        hands.fieldOfView = LensOf(*loaded.hands, doings, clock);
        hands.settings = FightPose::ScriptedSettings(player.champion, doings, acting, true, [&] { return HeldMagazine(s, player, acting); });
        FightPose::AddStanceSettings(loaded.hands->moves.abilities, doings, clock, loaded.hands->arms.get(), loaded.hands->weapon.get(), hands.settings);
        // The clips play on the held model, or on the arms where they hold everything.
        auto& [body, weapon] = hands.settings;
        const bool apart = loaded.hands->weapon != nullptr;
        FightPose::AddClipSettings(loaded.hands->clipSettings, pose, apart ? weapon : body, apart ? body : weapon);
        if (const int ability = loaded.hands->onDemandAbility; ability >= 0) {
            const auto use = FightPose::LatestUse(doings, static_cast<std::size_t>(ability), static_cast<float>(acting));
            // The dragon's material forms over TgDeviceForm_AccursedArm's m_fActivationTime from the use's start, and unforms
            // over it again from the end, which its Form parameter follows.
            constexpr float FormsOver = 0.4f;
            const float formed = use ? std::clamp(std::min(static_cast<float>(acting - use->start), static_cast<float>(use->end - acting) + FormsOver) / FormsOver, 0.0f, 1.0f) : 0.0f;
            hands.showOnDemand = formed > 0;
            const ChampionLook::Setting form{"Form", {formed, formed, formed, formed}};
            hands.settings.body.push_back(form);
            hands.settings.weapon.push_back(form);
        }
        hands.lit = LightFadeOf(track->second, player.id, clock);
        return hands;
    }

    std::optional<Position> SocketThroughEyes(const FightView::Camera& camera, const ChampionAssets::Hands& seen, float handsFieldOfView, const ChampionModel::Pose& pose, const ChampionAssets::MeshSocket& socket, Effects::Vec3* facing, float lowered, Effects::Vec3* socketUp, bool behindEyes) {
        constexpr float UnitsPerMetre = 100, RadiansPerDegree = 0.017453292f, MostTip = 40 * RadiansPerDegree, MostSink = 0.2f;
        if (socket.joint.empty() || !camera.firstPerson) return std::nullopt;
        const auto rows = ChampionModel::JointMatrix(*seen.clips, pose, seen.clips->FindJoint(socket.joint));
        if (!rows) return std::nullopt;
        const auto& m = rows->rows;
        const auto moved = AlongJoint(m, socket.offset);
        const float tc = std::cos(lowered * MostTip), ts = std::sin(lowered * MostTip);
        const auto tipped = [&](float ahead, float up) { return std::array<float, 2>{ahead * tc + up * ts, up * tc - ahead * ts}; };
        const float held[3] = {moved[0] / UnitsPerMetre + m[0][3], moved[1] / UnitsPerMetre + m[1][3], moved[2] / UnitsPerMetre + m[2][3]};
        const auto [tippedAhead, tippedUp] = tipped(held[0], held[1]);
        const float point[3] = {tippedAhead, tippedUp - lowered * MostSink, held[2]};
        if (point[0] <= 0 && !behindEyes) return std::nullopt;
        const float handsHalf = std::tan(handsFieldOfView * RadiansPerDegree / 2);
        const float lens = handsHalf > 0 ? std::tan(camera.fieldOfView * RadiansPerDegree / 2) / handsHalf : 1;
        const float ahead = point[0], up = point[1] * lens, right = point[2] * lens;
        // The hands' model looks along +X with +Y up and +Z right, as the eye's frame does (FightView's FrameOf, in engine axes).
        const float cy = std::cos(camera.yaw), sy = std::sin(camera.yaw), cp = std::cos(camera.pitch), sp = std::sin(camera.pitch);
        const float forwardAxis[3] = {cp * cy, cp * sy, sp}, rightAxis[3] = {-sy, cy, 0}, upAxis[3] = {-sp * cy, -sp * sy, cp};
        Position at = camera.target;
        at.x += (forwardAxis[0] * ahead + rightAxis[0] * right + upAxis[0] * up) * UnitsPerMetre;
        at.y += (forwardAxis[1] * ahead + rightAxis[1] * right + upAxis[1] * up) * UnitsPerMetre;
        at.z += (forwardAxis[2] * ahead + rightAxis[2] * right + upAxis[2] * up) * UnitsPerMetre;
        const auto inWorld = [&](const std::array<float, 3>& axis) {
            auto along = AlongJoint(m, axis);
            const auto [alongAhead, alongUp] = tipped(along[0], along[1]);
            along[0] = alongAhead;
            along[1] = alongUp;
            return Effects::Vec3{forwardAxis[0] * along[0] + upAxis[0] * along[1] + rightAxis[0] * along[2], forwardAxis[1] * along[0] + upAxis[1] * along[1] + rightAxis[1] * along[2], forwardAxis[2] * along[0] + upAxis[2] * along[1] + rightAxis[2] * along[2]};
        };
        if (facing) *facing = inWorld(socket.facing);
        if (socketUp) *socketUp = inWorld(socket.up);
        return at;
    }

    std::optional<Position> OwnSocketAtMoment(const Snapshot& s, const Player& player, const std::map<int, FightPose::Track>& tracks, const std::string& socket, double moment, bool keep, bool behindEyes) {
        const auto seen = ChampionAssets::ReadHands({player.profile, player.skin, player.weaponSkin, player.champion}).hands;
        const auto track = tracks.find(player.id);
        const auto found = seen ? seen->sockets.find(socket) : ChampionAssets::MeshSockets::const_iterator();
        if (!seen || !seen->clips || track == tracks.end() || found == seen->sockets.end()) return std::nullopt;
        const double lead = ActionsLead(s, player.id), acting = moment + lead;
        const ScopeView scope = ScopeAt(s, player, acting, false);
        // Only places in front of the eyes are kept.
        return KeptSocket({seen.get(), track->second.points.data(), static_cast<float>(moment), scope.fieldOfView * scope.share, socket}, keep && !behindEyes, [&]() -> std::optional<Position> {
            FightView::Camera camera;
            if (const auto recorded = RecordedViewAt(s, tracks, player, moment); recorded && recorded->target == player.id && !recorded->outsideEyes) {
                camera = recorded->camera;
            } else {
                auto eyes = EyesAt(tracks, player, moment);
                if (!eyes) return std::nullopt;
                eyes->at.z += WhileFiringAt(s, player, acting, false).eyeShift;
                TrailPawn(s, player, track->second, moment, *eyes);
                camera = FightView::ThroughEyes(eyes->at, eyes->yaw, eyes->pitch);
                camera.fieldOfView = scope.Narrowed(camera.fieldOfView);
            }
            const auto doings = HandDoingsOf(s, player.id, acting);
            auto pose = FightPose::ChooseHands(*seen, track->second, doings, moment, lead);
            if (!pose.count) return std::nullopt;
            AddLastHit(s, tracks, player.id, *seen, moment, pose);
            return SocketThroughEyes(camera, *seen, LensOf(*seen, doings, moment) + scope.lensShift, pose, found->second, nullptr, 0, nullptr, behindEyes);
        });
    }

    FightPose::Doings DoingsOf(const Snapshot& s, int id) {
        FightPose::Doings doings;
        const PlayerStreams* streams = s.streams ? s.StreamsOf(id) : nullptr;
        if (!streams) return doings;
        for (std::size_t ability = 0; ability < ChampionMoves::AbilitySlots; ++ability)
            doings.abilities[ability] = streams->abilities[static_cast<std::size_t>(AbilityIndex(ChampionMoves::AbilityEquipSlotOf[ability]))].View();
        doings.slot = static_cast<std::uint8_t>(SlotOfPlayer(s, id));
        doings.flash = s.streams->OwnFlash(doings.slot);
        if (const auto ring = s.streams->Flash().View(); !ring.empty()) doings.ringEnd = ring.back().at;
        doings.shots = streams->shots.View();
        doings.emotes = streams->emotes.View();
        doings.states = streams->state.View();
        doings.idleMoves = streams->idleMoves.View();
        doings.meters = streams->meters.View();
        doings.deployableIndex = s.streams->DeployableIndex().View();
        doings.deployables = s.streams->Deployables().View();
        doings.points = streams->tracks.View();
        doings.recorded = doings.abilities;
        if (const OwnDoings* own = OwnDoingsOf(s, id)) {
            std::ranges::copy(own->abilities, doings.abilities.begin());
            doings.flash = own->flash;
            doings.shots = own->shots;
        }
        return doings;
    }

    double PingSeconds(std::span<const ScoresRecord> scores) {
        constexpr double PingUnit = 0.004;
        std::vector<std::int32_t> pings;
        for (const ScoresRecord& record : scores)
            if (record.ping > 0) pings.push_back(record.ping);
        if (pings.empty()) return 0;
        const auto middle = pings.begin() + static_cast<std::ptrdiff_t>(pings.size() / 2);
        std::nth_element(pings.begin(), middle, pings.end());
        return *middle * PingUnit;
    }

    // Their game fires on the click and moves their view at once; the server's word of the fire comes back a round trip and a
    // tick later, and is what the recording holds. Measured between the weapon's starts in their game and the server's, in
    // older recordings between the recoil kicks their game applied and the weapon's Fires that followed (on Androxus's
    // matches 53 to 58 ms, middle of each), or without enough of either from their ping: those matches' 36 to 44 ms came
    // within a few ms of the kicks with a tick added. The ping also tells which word answers which click, as the answer to
    // the one before can come first.
    double ActionsLead(const Snapshot& s, int id) {
        constexpr std::size_t FewestEchoes = 8;
        constexpr std::uint8_t WeaponEquip = 1;
        constexpr float UsualEcho = 0.09f, EchoSpread = 0.11f;
        constexpr double ServerTick = 0.016, LongestLead = 0.6;
        const Player* player = PlayerById(s, id);
        const PlayerStreams* streams = player && player->local && !s.replay && s.streams ? s.StreamsOf(id) : nullptr;
        const int slot = streams ? SlotOfPlayer(s, id) : -1;
        if (slot < 0) return 0;
        const auto kicks = streams->recoils.View();
        const auto actions = s.streams->OwnActions().View();
        const auto flash = s.streams->OwnFlash(static_cast<std::size_t>(slot));
        const auto scores = streams->scores.View();
        struct Kept {
            const Streams* streams = nullptr;
            int id = 0;
            std::size_t kicks = 0, actions = 0, flash = 0, scores = 0;
            double lead = 0;
        };
        static std::mutex mutex;
        static Kept kept;
        std::scoped_lock lock(mutex);
        if (kept.streams == s.streams.get() && kept.id == id && kept.kicks == kicks.size() && kept.actions == actions.size() && kept.flash == flash.size() && kept.scores == scores.size()) return kept.lead;

        std::vector<float> starts, fires;
        for (const FlashRecord& record : flash) {
            if (record.player != slot || record.slot != WeaponEquip) continue;
            const auto code = static_cast<EventCode>(record.code);
            if (code == EventCode::Start) starts.push_back(record.at);
            if (code == EventCode::Fire || code == EventCode::FireNoSim || code == EventCode::FireMulti) fires.push_back(record.at);
        }
        const double ping = PingSeconds(scores);
        const float expected = ping > 0 ? static_cast<float>(ping + ServerTick) : UsualEcho;
        std::vector<float> echoes;
        const auto listen = [&](std::span<const float> server, float did) {
            const auto after = std::ranges::lower_bound(server, did + expected);
            float off = FLT_MAX;
            if (after != server.end()) off = *after - did - expected;
            if (after != server.begin())
                if (const float before = *std::prev(after) - did - expected; -before < off) off = before;
            if (std::abs(off) <= EchoSpread) echoes.push_back(expected + off);
        };
        for (const OwnActionRecord& action : actions)
            if (action.slot == WeaponEquip && action.kind == OwnActionKind::Start) listen(starts, action.at);
        if (echoes.size() < FewestEchoes) {
            echoes.clear();
            for (const RecoilRecord& kick : kicks)
                listen(fires, kick.at);
        }
        double lead = 0;
        if (echoes.size() >= FewestEchoes) {
            const auto middle = echoes.begin() + static_cast<std::ptrdiff_t>(echoes.size() / 2);
            std::nth_element(echoes.begin(), middle, echoes.end());
            lead = *middle;
        } else if (ping > 0) {
            lead = expected;
        }
        kept = {s.streams.get(), id, kicks.size(), actions.size(), flash.size(), scores.size(), std::clamp(lead, 0.0, LongestLead)};
        return kept.lead;
    }

    namespace {
        struct Drawn {
            float at = FLT_MAX;
            bool newlyMade = false;
            float cameraBack = FLT_MAX;
            float hidden = FLT_MAX;
            FightPose::HelplessChanges helplessChanges{};
        };

        Drawn LastBackInEyes(const FightPose::Doings& doings, std::span<const HeldOut> heldOut, double moment, double lead);
        FightPose::HelplessChanges HelplessChangesAt(const Snapshot& s, int slot, const PlayerStreams& own, float clock);

        // When the weapon was last raised anew, and what held them. One picture asks for the same moment several times.
        Drawn DrawnAt(const Snapshot& s, int id, const FightPose::Doings& doings, double clock) {
            struct Kept {
                const Streams* streams = nullptr;
                int id = 0;
                double clock = 0;
                Drawn drawn;
            };
            thread_local Kept kept;
            const PlayerStreams* streams = s.streams ? s.StreamsOf(id) : nullptr;
            if (!streams) return {};
            if (kept.streams == s.streams.get() && kept.id == id && kept.clock == clock) return kept.drawn;
            const double lead = ActionsLead(s, id);
            const auto shown = static_cast<float>(clock - lead);
            std::vector<HeldOut> heldOut;
            AddForcedThirdPerson(s, doings.slot, *streams, shown, static_cast<float>(lead), false, heldOut);
            kept = {s.streams.get(), id, clock, LastBackInEyes(doings, heldOut, clock, lead)};
            kept.drawn.helplessChanges = HelplessChangesAt(s, doings.slot, *streams, shown);
            return kept.drawn;
        }
    } // namespace

    FightPose::Doings HandDoingsOf(const Snapshot& s, int id, double clock) {
        FightPose::Doings doings = DoingsOf(s, id);
        // TgDevice.StartReload gives a reload this much more anywhere but on a dedicated server.
        doings.reloadLonger = 0.1f;
        // The server's 24 ticks a second, and what the recording's moments may be off.
        doings.stopsLater = 1.0f / 24 + 0.008f;
        doings.ownGame = true;
        doings.lead = static_cast<float>(ActionsLead(s, id));
        const Drawn drawn = DrawnAt(s, id, doings, clock);
        doings.drawn = drawn.at;
        doings.newlyMade = drawn.newlyMade;
        doings.cameraBack = drawn.cameraBack;
        doings.hidden = drawn.hidden;
        doings.helplessChanges = drawn.helplessChanges;
        for (std::size_t ability = 0; ability < doings.abilities.size(); ++ability) {
            const auto* last = LastAt(doings.abilities[ability], static_cast<float>(clock));
            if (!last) continue;
            const auto device = ChampionAssets::ReadDeviceView(last->device);
            const std::uint64_t equip = std::uint64_t{1} << ChampionMoves::AbilityEquipSlotOf[ability];
            if (device->cutsReload) doings.reloadCutters |= equip;
            if (!device->whileFiring.toggles) continue;
            doings.togglingEquips |= equip;
            doings.toggleSeconds = device->whileFiring.toggleSeconds;
        }
        if (const PlayerStreams* streams = s.StreamsOf(id); streams && ChampionAssets::ReadDeviceView(WeaponAt(streams->shots.View(), static_cast<float>(clock)))->reloadsThrough) doings.reloadCutters = 0;
        return doings;
    }

    ViewWhileFiring WhileFiringAt(const Snapshot& s, const Player& player, double clock, bool mayLoad) {
        // ATgPawn::UpdateEyeHeight's 15 a second, and TgDeviceForm's m_fWhileFiringCameraAnimBlendInTime and BlendOutTime.
        constexpr float EyeRate = 15, CameraBlend = 0.2f;
        const auto eyeHeight = static_cast<float>(EyeHeight(player));
        const auto doings = DoingsOf(s, player.id);
        const auto at = static_cast<float>(clock);
        ViewWhileFiring view;
        for (std::size_t ability = 0; ability < doings.abilities.size(); ++ability) {
            const auto* last = LastAt(doings.abilities[ability], at);
            if (!last) continue;
            if (mayLoad) ChampionAssets::RequestDeviceViews({&last->device, 1});
            const auto device = ChampionAssets::ReadDeviceView(last->device);
            const auto& firing = device->whileFiring;
            if (firing.eyeShift == 0 && firing.fieldOfView == 0) continue;
            const auto use = FightPose::LatestUse(doings, ability, at);
            if (!use || at < use->start) continue;
            const float held = (std::min)(at, use->end) - use->start, after = (std::max)(0.0f, at - use->end);
            // In the eyes the shift eases and stays above the pawn's middle. For a camera on its way out it is there at once, but
            // counts only by how near to the eyes the camera still is, as in the dashes of two filmed matches.
            const float shift = device->thirdPerson ? firing.eyeShift * (std::max)(0.0f, 1 - held / device->cameraWay.out) : (std::max)(firing.eyeShift * (1 - std::exp(-EyeRate * held)), -eyeHeight);
            view.eyeShift += shift * std::exp(-EyeRate * after);
            const float blend = (std::min)(1.0f, held / CameraBlend) * (1 - (std::min)(1.0f, after / CameraBlend));
            view.fieldOfView += firing.fieldOfView * blend;
        }
        return view;
    }

    namespace {
        // Whether the use of an ability that began at start has hit someone by the clock.
        bool HasHit(const FightPose::Doings& doings, std::size_t ability, float start, float clock) {
            const std::uint8_t equip = ChampionMoves::AbilityEquipSlotOf[ability];
            return std::ranges::any_of(Window(doings.flash, start, clock), [&](const FlashRecord& record) { return record.player == doings.slot && record.slot == equip && record.code == static_cast<std::uint8_t>(EventCode::Hit); });
        }

        // Whether the hammer of Azaan's ultimate winds up, whose LastShotCancelTimer then puts the camera back into his eyes.
        // The timer isn't set while more than its five seconds are left of the ultimate's seven.
        bool WindsUpThrow(const FightPose::Doings& doings, float start, float clock) {
            constexpr float Unset = 2;
            const auto events = Window(doings.flash, start + Unset, clock);
            const auto last = std::find_if(events.rbegin(), events.rend(), [&](const FlashRecord& record) { return record.player == doings.slot && record.slot == ChampionMoves::SupportEquipSlot; });
            return last != events.rend() && last->code == static_cast<std::uint8_t>(EventCode::Start);
        }

        // Whether the server's word has an ability in use, which comes in a lead after their game did it.
        bool InUseByRecording(FightPose::Doings doings, std::size_t ability, float clock) {
            doings.abilities = doings.recorded;
            const float told = clock - doings.lead;
            const auto use = FightPose::LatestUse(doings, ability, told);
            return use && told < use->end;
        }

        bool OutsideForUse(const ChampionAssets::DeviceView& view, const FightPose::Doings& doings, std::size_t ability, const FightPose::Use& use, float clock) {
            // Their game has the effect only once the server's word of it comes in, and loses it so too.
            if (view.thirdPersonByEffect && InUseByRecording(doings, ability, clock)) return true;
            if (clock >= use.end) return clock < use.end + view.cameraWay.past;
            if (view.thirdPersonUntilHit) return !HasHit(doings, ability, use.start, clock);
            if (view.thirdPersonOnceHit) return HasHit(doings, ability, use.start, clock);
            if (view.eyesForThrow && WindsUpThrow(doings, use.start, clock)) return false;
            return view.thirdPerson || view.thirdPersonWhileAiming;
        }

        struct Away {
            Outside why = Outside::No;
            ChampionAssets::DeviceView::CameraWay way;
        };

        // Where the camera is to be at a moment.
        Away AwayFromEyesAt(const FightPose::Track* track, const FightPose::Doings& doings, double moment, bool mayLoad, std::span<const HeldOut> heldOut) {
            const Away mounted{Outside::Mount, {.back = 0.1f}};
            const auto clock = static_cast<float>(moment);
            if (FightPose::EmoteAt(doings, clock)) return {Outside::Other};
            if (const auto span = std::ranges::find_if(heldOut, [clock](const HeldOut& each) { return clock >= each.from && clock < each.until; }); span != heldOut.end()) return {Outside::Other, {.distance = span->distance}};
            if (const TrackRecord* point = track ? FightPose::PointAt(*track, moment) : nullptr) {
                if (((point->flags >> TrackPostureShift) & TrackPostureMask) == TrackPostureMounted) return mounted;
                if ((point->flags >> TrackPolymorphShift) & TrackPolymorphMask) return {Outside::Other};
            }
            if (const auto* state = LastAt(doings.states, clock); state && state->mount) return mounted;
            for (std::size_t ability = 0; ability < doings.abilities.size(); ++ability) {
                const auto& stream = doings.abilities[ability];
                if (const auto* last = LastAt(stream, clock)) {
                    if (mayLoad) ChampionAssets::RequestDeviceViews({&last->device, 1});
                    if (const auto use = FightPose::LatestUse(doings, ability, clock); use && clock < use->end + (std::max)(doings.lead, ChampionAssets::DeviceView::CameraWay::LongestPast)) {
                        const auto view = ChampionAssets::ReadDeviceView(last->device);
                        auto way = view->cameraWay;
                        if (clock >= use->end) way.distance = 1; // Its own distance ends with it.
                        if (OutsideForUse(*view, doings, ability, *use, clock)) return {Outside::Other, way};
                    }
                }
                const auto next = std::upper_bound(stream.begin(), stream.end(), clock, [](float at, const AbilityRecord& record) { return at < record.at; });
                if (next != stream.end() && next->code == static_cast<std::uint8_t>(EventCode::Start) && (next->flags & AbilityActive)) {
                    if (mayLoad) ChampionAssets::RequestDeviceViews({&next->device, 1});
                    const auto view = ChampionAssets::ReadDeviceView(next->device);
                    if (view->setupTime > 0 && (view->thirdPersonWhileAiming || view->thirdPerson) && clock >= next->at - view->setupTime) return {Outside::Other, view->cameraWay};
                }
            }
            return {};
        }

        // The camera's comings and goings are looked for in steps shorter than it ever stays out, then settled this closely.
        constexpr double CameraStep = 0.3, CameraSettled = 0.001;

        // When the camera, out of the eyes at a moment, left them, looked for from less than a step before it back to another.
        double LeftEyesBy(double out, double in, double backTo, const auto& outside) {
            while (in > backTo && outside(in))
                in -= CameraStep;
            for (double since = (std::min)(in + CameraStep, out); since - in > CameraSettled;) {
                const double middle = (in + since) / 2;
                (outside(middle) ? since : in) = middle;
            }
            return in;
        }

        // When the camera, out of the eyes at one moment and in them at another less than a step later, came back.
        double BackInEyesBy(double out, double in, const auto& outside) {
            while (in - out > CameraSettled) {
                const double middle = (out + in) / 2;
                (outside(middle) ? out : in) = middle;
            }
            return out;
        }

        // When the camera last came back into a player's eyes by a moment, also from their death, FLT_MAX for not within the
        // time a weapon takes to raise. TgWeaponMeshActor shows the hands and raises the weapon once the camera is this near
        // to them.
        Drawn LastBackInEyes(const FightPose::Doings& doings, std::span<const HeldOut> heldOut, double moment, double lead) {
            constexpr double LongestDraw = 1.8;
            constexpr float ShownFrom = 0.05f;
            const FightPose::Track track{doings.points};
            const auto dead = [&](double at) { return Playback::DeadAt(doings.states, static_cast<float>(at - lead)); };
            const auto outside = [&](double at) { return dead(at) || AwayFromEyesAt(&track, doings, at, false, heldOut).why != Outside::No; };
            if (outside(moment)) return {};
            double out = std::floor(moment / CameraStep) * CameraStep;
            for (; !outside(out); out -= CameraStep)
                if (out < moment - LongestDraw) return {};
            out = BackInEyesBy(out, (std::min)(out + CameraStep, moment), outside);
            const double hidden = LeftEyesBy(out, out, out - LongestDraw, outside);
            const CameraOut left = CameraOutAt(&track, doings, out, false, heldOut);
            const float returns = left.zoom > ShownFrom ? (1 - ShownFrom / left.zoom) * left.back : 0;
            const auto cameBack = static_cast<float>(out);
            const float raised = cameBack + returns;
            if (dead(out)) return {raised, true, FLT_MAX};
            // Nothing fires while the camera returns. A shot at once may be a few hundredths of a second too soon here, as the
            // lead is a whole match's, and would lose its clip to the raising. One from the moment the camera set off does.
            constexpr std::uint8_t WeaponEquip = 1;
            constexpr float JustBefore = 0.01f, TooSoon = 0.1f;
            const auto returning = Window(doings.flash, raised - TooSoon, raised + JustBefore);
            const auto shot = std::ranges::find_if(returning, [&](const FlashRecord& record) { return record.player == doings.slot && record.slot == WeaponEquip && record.code == static_cast<std::uint8_t>(EventCode::Start); });
            return {shot != returning.end() ? shot->at - JustBefore : raised, left.why == Outside::Mount, cameBack, static_cast<float>(hidden)};
        }

    } // namespace

    CameraOut CameraOutAt(const FightPose::Track* track, const FightPose::Doings& doings, double moment, bool mayLoad, std::span<const HeldOut> heldOut) {
        constexpr double Step = 1.0 / 60;
        // Longer than any move, so the camera has arrived where the walk starts.
        constexpr int Steps = CameraMoveSteps;
        const double last = std::floor(moment / Step);
        Away wanted = AwayFromEyesAt(track, doings, (last - Steps) * Step, false, heldOut);
        CameraOut out{wanted.why != Outside::No ? wanted.way.distance : 0, wanted.way.back, wanted.why};
        // As TgCameraModule_ThirdPerson.UpdateCameraZoom: even, and anew over the whole time wherever it is told to go elsewhere.
        float from = out.zoom, to = out.zoom, taken = 0;
        const auto follow = [&](double seconds) {
            const bool leaves = wanted.why != Outside::No;
            if (leaves) {
                out.why = wanted.why;
                out.back = wanted.way.back;
            }
            if (const float target = leaves ? wanted.way.distance : 0; target != to) {
                from = out.zoom;
                to = target;
                taken = 0;
            }
            taken += static_cast<float>(seconds);
            out.zoom = std::lerp(from, to, (std::min)(1.0f, taken / (leaves ? wanted.way.out : out.back)));
        };

        for (int step = Steps - 1; step >= 0; --step) {
            follow(Step);
            wanted = AwayFromEyesAt(track, doings, (last - step) * Step, mayLoad && step == 0, heldOut);
        }

        follow(moment - last * Step);
        out.now = wanted.why;
        return out;
    }

    float MountOffsetShare(std::span<const PlayerStateRecord> states, float clock) {
        constexpr std::uint8_t Summoning = 1;
        constexpr std::ptrdiff_t LongestWalk = 64;
        const auto next = std::upper_bound(states.begin(), states.end(), clock, [](float at, const PlayerStateRecord& record) { return at < record.at; });
        if (next == states.begin() || std::prev(next)->mount != Summoning) return 1;
        auto first = std::prev(next);
        while (first != states.begin() && std::prev(first)->mount == Summoning && next - first < LongestWalk)
            --first;
        const auto limit = next + (std::min)(states.end() - next, LongestWalk);
        const auto end = std::find_if(next, limit, [](const PlayerStateRecord& record) { return record.mount != Summoning; });
        if (end == limit || end->at <= first->at) return 0;
        const float share = std::clamp((clock - first->at) / (end->at - first->at), 0.0f, 1.0f);
        return share * share * (3 - 2 * share);
    }

    double ClearShare(const Position& pivot, const Position& eye) {
        constexpr double Clearance = 24;
        const double length = std::hypot(eye.x - pivot.x, eye.y - pivot.y, eye.z - pivot.z);
        const auto world = length > 0 ? ShotFlight::WorldCollision() : nullptr;
        const auto hit = world ? world->Trace(pivot, eye) : std::nullopt;
        return hit ? (std::max)(0.0, hit->fraction * length - Clearance) / length : 1;
    }

    namespace {
        Position PartOfWay(const Position& from, const Position& to, double share) {
            return {from.x + (to.x - from.x) * share, from.y + (to.y - from.y) * share, from.z + (to.z - from.z) * share};
        }

        // The map's script played over the whole recording, played again only as a recording still being made grows.
        const MapScript::Played& ScriptPlayed(const Snapshot& s, const std::shared_ptr<const MapScript::Script>& script) {
            constexpr float PlayAgainAfter = 2;
            static std::weak_ptr<const MapScript::Script> playedScript;
            static std::weak_ptr<const Streams> playedStreams;
            static float playedEnd = -1;
            static MapScript::Played played;
            const auto end = static_cast<float>(s.seconds);
            if (playedScript.lock() == script && playedStreams.lock() == s.streams && end >= playedEnd && end < playedEnd + PlayAgainAfter) return played;
            MapScript::Facts facts;
            facts.end = end;
            facts.objective = s.streams->Objective().View();
            const auto ids = s.streams->PlayerIds();
            for (std::size_t slot = 0; slot < ids.size(); ++slot) {
                const Player* player = PlayerById(s, ids[slot]);
                if (player && (player->team == 1 || player->team == 2)) facts.pawns.push_back({player->team, s.streams->Of(static_cast<int>(slot)).tracks.View()});
            }
            played = MapScript::Play(*script, facts);
            playedScript = script;
            playedStreams = s.streams;
            playedEnd = end;
            return played;
        }

        // A spawn gate stops everybody's camera while it is shut, and only the other side's while it is open
        // (TgSpawnGate.ShouldTrace).
        bool StopsCameraOf(const Snapshot& s, const Player& player, float clock, const ShotFlight::CameraWalls::Switched& wall) {
            if (wall.gate >= 0) {
                const Playback::GateChange* last = nullptr;
                for (const auto& change : GateChangesOf(s)) {
                    if (change.at > clock) break;
                    if (change.kind == wall.gate) last = &change;
                }
                return !last || !last->open || (last->team ? last->team : wall.team) != player.team;
            }

            const auto script = MapScript::Get(s.map);
            if (!script) return false;
            const auto own = std::ranges::find_if(script->walls, [&wall](const MapScript::Wall& each) { return each.exportIndex == wall.exportIndex && each.level == wall.level; });
            return own != script->walls.end() && MapScript::StandsAt(ScriptPlayed(s, script), static_cast<std::size_t>(own - script->walls.begin()), clock);
        }

        // How far the box TgPlayerCamera's CameraTrace moves out from the player gets before a wall stops it.
        double CameraShare(const Snapshot& s, const Player& player, double clock, const Position& pivot, const Position& eye) {
            constexpr double TraceExtent = 24; // m_fCollisionTraceExtent, half its side.
            // How often a recording reads what opens a gate, which was open for up to that long before it says so.
            constexpr float ReadEvery = 0.25f;
            const auto walls = ShotFlight::CameraCollision();
            if (!walls) return 1;
            double share = walls->always->SweepBox(pivot, eye, TraceExtent);
            const auto now = static_cast<float>(clock);
            for (const auto& wall : walls->switched)
                if (StopsCameraOf(s, player, now, wall) && StopsCameraOf(s, player, now + ReadEvery, wall)) share = (std::min)(share, wall.collision.SweepBox(pivot, eye, TraceExtent));
            return share;
        }
    } // namespace

    Position ClearOfWalls(const Position& pivot, const Position& eye) {
        return PartOfWay(pivot, eye, ClearShare(pivot, eye));
    }

    FightView::Camera CameraFrom(const Snapshot& s, const Player& player, double clock, const Position& pivot, const Position& from, float yaw, float pitch, const std::array<double, 3>& offset) {
        constexpr double RadiansPerDegree = 0.017453292519943;
        const double turn = yaw * RadiansPerDegree, tilt = pitch * RadiansPerDegree;
        const double along[3] = {std::cos(tilt) * std::cos(turn), std::cos(tilt) * std::sin(turn), std::sin(tilt)};
        const double right[3] = {-std::sin(turn), std::cos(turn), 0};
        const double upward[3] = {-std::sin(tilt) * std::cos(turn), -std::sin(tilt) * std::sin(turn), std::cos(tilt)};
        Position eye = from;
        eye.x += along[0] * offset[0] + right[0] * offset[1] + upward[0] * offset[2];
        eye.y += along[1] * offset[0] + right[1] * offset[1] + upward[1] * offset[2];
        eye.z += along[2] * offset[0] + right[2] * offset[1] + upward[2] * offset[2];
        return FightView::ThroughEyes(PartOfWay(pivot, eye, CameraShare(s, player, clock, pivot, eye)), yaw, pitch);
    }

    OutOfEyes BehindEyes(const Snapshot& s, const Player& player, double clock, const FightEyes& eyes, const CameraOut& out, const ChampionAssets::Mount* mount, float mountArrived) {
        constexpr std::array<double, 3> FirstPerson{-142, 0, 25}, Forced{-250, 0, 30};
        constexpr float MountedFieldOfView = 90;
        std::array<double, 3> target = Forced;
        float most = 1;
        if (out.why == Outside::Mount) {
            const std::array<float, 3> ridden = mount ? mount->cameraOffset : ChampionAssets::Mount{}.cameraOffset;
            for (std::size_t axis = 0; axis < target.size(); ++axis)
                target[axis] = Forced[axis] + (ridden[axis] - Forced[axis]) * mountArrived;
            most = 1 + ((mount ? mount->cameraZoom : 1) - 1) * mountArrived;
        }

        const float zoom = out.zoom * most;
        const double blend = (std::min)(zoom, 1.0f);
        std::array<double, 3> offset{};
        for (std::size_t axis = 0; axis < offset.size(); ++axis)
            offset[axis] = FirstPerson[axis] + (target[axis] - FirstPerson[axis]) * blend;
        offset[0] *= zoom;
        offset[2] *= zoom;
        // The game's camera out of the eyes goes by the pawn's mesh (TgCameraModule_ThirdPerson.Set3pCamAttachLocation).
        Position pivot = eyes.at;
        pivot.z -= ChampionAssets::MeshBelowCylinder * blend;
        OutOfEyes behind{CameraFrom(s, player, clock, pivot, pivot, eyes.yaw, eyes.pitch, offset), zoom};
        if (out.now == Outside::Mount) behind.camera.fieldOfView = MountedFieldOfView;
        return behind;
    }

    namespace {
        const Life* NextLife(const Player& p, double clock) {
            const auto next = std::find_if(p.lives.begin(), p.lives.end(), [clock](const Life& life) { return life.start > clock; });
            return next == p.lives.end() ? nullptr : &*next;
        }

        bool DeadByLives(const Player& p, double clock) {
            if (p.lives.empty() || clock < p.lives.front().start) return false;
            return std::none_of(p.lives.begin(), p.lives.end(), [clock](const Life& life) { return life.start <= clock && clock <= life.end; });
        }

        int PointsGoal(const Snapshot& s) {
            int goal = s.map.starts_with("td_") ? 40 : s.map.starts_with("on_") ? 1 : 4;
            if (!HasObjective(s)) return goal;
            const auto records = s.streams->Objective().View();
            if (!records.empty())
                for (const auto& team : records.front().teams)
                    goal = (std::max)(goal, team.score);
            return goal;
        }

    } // namespace

    TopBar TakeTop(const Snapshot& s, const Fight& fight, double moment) {
        TopBar top;
        const auto clock = static_cast<float>(moment);
        const auto rows = TeamRows(s);
        std::array<bool, 2> byPayload{};
        for (std::size_t side = 0; side < rows.size(); ++side) {
            if (!rows[side].empty()) top.teams[side] = rows[side].front()->team;
            for (const Player* p : rows[side]) {
                TeamTile tile;
                tile.player = p->id;
                tile.hidden = HiddenWhileFightRuns(s, fight, *p);
                if (!tile.hidden) {
                    const PlayerStreams* streams = s.StreamsOf(p->id);
                    const auto states = streams ? streams->state.View() : std::span<const PlayerStateRecord>{};
                    if (const auto* vitals = streams ? Playback::HealthAt(streams->vitals.View(), clock) : nullptr) {
                        tile.vitals = *vitals;
                        tile.health = Playback::CardHealthAt(streams->vitals.View(), clock);
                    }
                    if (const auto* state = LastAt(states, clock)) {
                        if (state->flags & StateNearPayload) byPayload[side] = true;
                        tile.dead = Playback::DeadAt(states, clock);
                        tile.ultReady = UltReady(*state);
                        if (state->ultRequired > 0)
                            tile.ult = state->ult;
                        else if (tile.ultReady)
                            tile.ult = 100;
                        tile.ultSince = Playback::UltSince(states, clock);
                        tile.respawnIn = Playback::RespawnInAt(states, clock);
                        tile.streak = Playback::StreakAt(states, clock);
                    } else {
                        tile.dead = DeadByLives(*p, moment);
                        const Life* next = tile.dead ? NextLife(*p, moment) : nullptr;
                        if (next) tile.respawnIn = static_cast<float>(next->start - moment);
                    }
                }
                top.sides[side].push_back(tile);
            }
        }

        const auto sideOf = [&top](int team) { return team == top.teams[0] ? 0 : team == top.teams[1] ? 1 : -1; };
        for (const auto& kill : s.killLog) {
            if (kill.at > moment) break;
            if (const auto* killer = PlayerById(s, kill.killer); killer && sideOf(killer->team) >= 0) ++top.kills[static_cast<std::size_t>(sideOf(killer->team))];
        }
        if (!s.points.empty() || HasObjective(s)) {
            top.points = {0, 0};
            top.goal = PointsGoal(s);
            for (const auto& point : s.points) {
                if (point.at > moment) break;
                if (const int side = sideOf(point.team); side >= 0) ++top.points[static_cast<std::size_t>(side)];
            }
        }
        if (!HasObjective(s)) return top;
        const auto records = s.streams->Objective().View();
        // A deathmatch's scores run down from the kills that win, and its recording begins before the game has sent them.
        const auto scored = std::ranges::find_if(records, [](const ObjectiveRecord& record) { return !Playback::DeathmatchMode(record) || (record.teams[0].score > 0 && record.teams[1].score > 0); });
        if (const auto* objective = LastAt(records, scored == records.end() ? clock : (std::max)(clock, scored->at))) {
            const auto payload = Playback::PayloadAt(records, clock);
            top.objective = Playback::WithTimersHeld(records, *objective);
            top.payload = payload ? payload->share : Playback::TrackShare(objective->payload);
        }
        top.setupSeconds = Playback::SetupSecondsAt(records, clock);
        // A round is set up for a second longer than its gates stay shut, and the capture waits for that to end.
        constexpr float SetUpAfterGates = 1;
        const auto hasPoint = [](const ObjectiveRecord& record) { return std::any_of(std::begin(record.points), std::end(record.points), [](const CapturePointRecord& point) { return point.status != 0; }); };
        top.captureShown = Playback::ObjectiveClipAt(records, clock, hasPoint) * Playback::ObjectiveClipAt(records, clock, Playback::GatesOpen, SetUpAfterGates);
        top.pushShown = Playback::ObjectiveClipAt(records, clock, [](const ObjectiveRecord& record) { return record.attackers != Playback::NoTeam || record.secondState != 0; });
        top.overtimeShown = Playback::ObjectiveClipAt(records, clock, [](const ObjectiveRecord& record) { return record.flags & (ObjectiveOvertime | ObjectivePointOvertime); });
        top.overtimeLeft = Playback::OvertimeLeftAt(records, clock);
        // The payload also creeps on with nobody beside it, which the game's bar doesn't mark.
        top.payloadContested = byPayload[0] && byPayload[1];
        const int rolls = Playback::PayloadRollsAt(records, clock);
        const bool pushers = top.objective && ((top.objective->attackers == top.teams[0] && byPayload[0]) || (top.objective->attackers == top.teams[1] && byPayload[1]));
        if (!top.payloadContested && (rolls < 0 || pushers)) top.payloadPushed = rolls;
        return top;
    }

    namespace {
        std::vector<Playback::KillNote> KillNotes(const Snapshot& s) {
            std::vector<Playback::KillNote> notes;
            const auto kills = s.streams ? s.streams->Kills().View() : std::span<const KillRecord>{};
            if (!kills.empty()) {
                const auto player = [&s](std::uint8_t slot) { return slot == NoStreamPlayer ? 0 : PlayerOfSlot(s, slot); };
                notes.reserve(kills.size());
                for (const KillRecord& kill : kills)
                    notes.push_back({kill.at, player(kill.killer), player(kill.victim), kill.combo, kill.assist != 0});
                return notes;
            }
            notes.reserve(s.killLog.size());
            for (const auto& kill : s.killLog)
                notes.push_back({static_cast<float>(kill.at), kill.killer, kill.victim});
            return notes;
        }

        std::vector<std::pair<float, Accolade>> AccoladesOf(const Snapshot& s, std::span<const Playback::KillNote> notes, const Player& eyes, float clock) {
            constexpr int LongestStreakSaid = 15, MostCombo = 6;
            std::vector<std::pair<float, Accolade>> said;
            std::map<int, int> streaks;
            bool bloodDrawn = false;
            for (const auto& note : notes) {
                if (note.at > clock) break;
                if (note.assist) continue;
                const int ended = std::exchange(streaks[note.victim], 0);
                const Player* killer = PlayerById(s, note.killer);
                if (!killer) continue;
                const int streak = ++streaks[killer->id];
                if (!std::exchange(bloodDrawn, true) && killer->team == eyes.team) said.push_back({note.at, Accolade::FirstBlood});
                if (killer->id != eyes.id) continue;
                if (note.combo >= 2) said.push_back({note.at, static_cast<Accolade>(static_cast<int>(Accolade::DoubleKill) + (std::min)(note.combo, MostCombo) - 2)});
                if (streak >= 3 && streak <= LongestStreakSaid && streak % 2) said.push_back({note.at, static_cast<Accolade>(static_cast<int>(Accolade::KillingSpree) + (streak - 3) / 2)});
                if (ended >= 3) said.push_back({note.at, Accolade::Shutdown});
            }
            return said;
        }

        struct ObjectiveAlert {
            float at = 0;
            std::string text;
            bool ours = true;
        };

        std::vector<ObjectiveAlert> ObjectiveAlerts(const Snapshot& s, int viewersTeam, float clock) {
            std::vector<ObjectiveAlert> alerts;
            if (!s.streams) return alerts;
            // An alert also ends an accolade that came up while it stood (Playback::AnnouncedAt).
            constexpr float Counts = Playback::AlertMotion.lasts + Playback::AccoladeMotion.lasts + Playback::AlertMotion.turn;
            const auto records = s.streams->Objective().View();
            const bool payloadMode = !records.empty() && Playback::PayloadMode(records.front());
            Playback::ObjectiveMoments(records, clock - Counts, clock, [&](const Playback::Moment& moment) {
                const bool ours = viewersTeam < 0 || moment.team == viewersTeam;
                if (moment.kind == Playback::MomentKind::PushStart) alerts.push_back({moment.at, payloadMode ? ours ? "ESCORT THE PAYLOAD" : "STOP THE PAYLOAD" : ours ? "OBJECTIVE CAPTURED" : "OBJECTIVE LOST", ours});
                if (moment.kind == Playback::MomentKind::Checkpoint) alerts.push_back({moment.at, "CHECKPOINT REACHED", ours});
            });
            return alerts;
        }

    } // namespace

    KillNotices TakeKillNotices(const Snapshot& s, const Fight& fight, const FightPicture& picture, int viewersTeam) {
        KillNotices notices;
        notices.viewersTeam = viewersTeam;
        const auto clock = static_cast<float>(picture.clock);
        const auto notes = KillNotes(s);
        const Player* eyes = PlayerById(s, picture.watching);
        const auto alerts = ObjectiveAlerts(s, viewersTeam, clock);
        const auto said = eyes ? AccoladesOf(s, notes, *eyes, clock) : std::vector<std::pair<float, Accolade>>{};
        const auto times = [](const auto& arrivals, auto when) {
            std::vector<float> at;
            for (const auto& arrival : arrivals)
                at.push_back(arrival.*when);
            return at;
        };

        if (const auto shown = Playback::AnnouncedAt(times(alerts, &ObjectiveAlert::at), times(said, &std::pair<float, Accolade>::first), clock)) {
            const ObjectiveAlert* alert = shown->alert ? &alerts[shown->index] : nullptr;
            notices.notify = KillNotices::NotifyLine{alert ? alert->text : AccoladeText(said[shown->index].second), shown->scale, shown->alpha, alert && !alert->ours};
        }

        std::vector<Playback::KillNote> feed;
        for (const auto& note : notes) {
            const Player* killer = PlayerById(s, note.killer);
            if (!note.assist && killer && PlayerById(s, note.victim) && !HiddenWhileFightRuns(s, fight, *killer)) feed.push_back(note);
        }
        for (const auto& row : Playback::FeedAt(feed, clock))
            notices.feed.push_back({feed[row.kill].killer, feed[row.kill].victim, row.y, row.alpha});
        if (!eyes) return notices;
        const auto rewards = RewardsOf(s, *eyes, notes);
        for (const auto& shown : Playback::RewardsAt(rewards, clock)) {
            const Playback::RewardNote& note = rewards[shown.note];
            notices.rewards.push_back({note, shown.y, shown.scale, shown.alpha});
            if (note.victim) notices.killAge = clock - note.at;
        }
        return notices;
    }

    namespace {
        ImU32 TeamColorOf(const Snapshot& s, int team, int viewersTeam = -1) {
            Player stand;
            stand.team = team;
            return ViewTeamColor(s, stand, viewersTeam);
        }

        MeshPlace PlaceBetween(const MeshPlace& a, const MeshPlace& b, float mix) {
            const auto angle = [mix](std::int16_t from, std::int16_t to) {
                const int step = ((to - from) % 360 + 540) % 360 - 180;
                return static_cast<std::int16_t>(std::lround(from + step * mix));
            };

            return {a.x + (b.x - a.x) * mix, a.y + (b.y - a.y) * mix, a.z + (b.z - a.z) * mix, a.scale + (b.scale - a.scale) * mix, angle(a.yaw, b.yaw), angle(a.pitch, b.pitch), angle(a.roll, b.roll), 0};
        }

        ChampionModel::Pose IdlePose(const ChampionAssets::Look& look, double seconds, bool running = false) {
            ChampionModel::Pose pose;
            const auto loaded = ChampionAssets::Read(look);
            if (!loaded.model) return pose;
            const int run = loaded.model->moves.stance.run[0];
            const int idle = running && run >= 0 ? run : loaded.model->moves.stance.idle;
            if (idle < 0 || static_cast<std::size_t>(idle) >= loaded.model->clips->all.size()) return pose;
            const float length = loaded.model->clips->all[static_cast<std::size_t>(idle)].seconds;
            pose.Add({idle, length > 0 ? static_cast<float>(std::fmod((std::max)(0.0, seconds), length)) : 0.0f});
            return pose;
        }

        constexpr float EffectSettled = 5;

        // How strongly the ultimate's own sheen shows. The game takes it off at the device's Stop alone: where its client missed
        // that, it stays through deaths and respawns until the next.
        float UltimateSheenStrength(const ChampionAssets::UltimateSheen& sheen, std::span<const AbilityRecord> ultimate, float clock) {
            float start = FLT_MAX, stop = FLT_MAX;
            auto next = std::upper_bound(ultimate.begin(), ultimate.end(), clock, [](float at, const AbilityRecord& record) { return at < record.at; });
            while (next != ultimate.begin()) {
                --next;
                const auto code = static_cast<EventCode>(next->code);
                if (code == EventCode::Start) start = next->at;
                if (code != EventCode::Stop) continue;
                if (start != FLT_MAX) break;
                stop = next->at;
            }
            if (start == FLT_MAX) return 0;
            const float reached = (std::min)(((std::min)(clock, stop) - start) / sheen.rise, 1.0f);
            return (std::max)(reached - (std::max)(clock - stop, 0.0f) / sheen.fall, 0.0f);
        }

    } // namespace

    std::optional<float> HeldShowsSince(ChampionAssets::HeldWhen when, const FightPose::Doings& doings, float clock, float ammoShare) {
        constexpr std::size_t Ultimate = 3;
        switch (when) {
            case ChampionAssets::HeldWhen::Always:
                return 0.0f;
            case ChampionAssets::HeldWhen::UltimateReady: {
                // The charge stays full while the ultimate runs, whose own row shows then.
                if (HeldShowsSince(ChampionAssets::HeldWhen::UltimateActive, doings, clock)) return std::nullopt;
                const auto* state = LastAt(doings.states, clock);
                if (!state || !UltReady(*state)) return std::nullopt;
                return Playback::UltSince(doings.states, clock);
            }
            case ChampionAssets::HeldWhen::UltimateActive: {
                const auto use = FightPose::LatestUse(doings, Ultimate, clock);
                if (!use || clock >= use->end) return std::nullopt;
                return use->start;
            }
            case ChampionAssets::HeldWhen::WeaponToggled: {
                constexpr std::uint8_t WeaponEquip = 1, ToggleOn = 0x56, ToggleOff = 0x57, Interrupt = 0x07, Stop = 0x08, InterruptAlternate = 0x18;
                constexpr float LongestHold = 30;
                for (const FlashRecord* event = LastAt(doings.flash, clock); event && event->at > clock - LongestHold; --event) {
                    if (event->player == doings.slot && event->slot == WeaponEquip) {
                        if (event->code == ToggleOn) return event->at;
                        if (event->code == ToggleOff || event->code == Stop || event->code == Interrupt || event->code == InterruptAlternate) return std::nullopt;
                    }
                    if (event == doings.flash.data()) break;
                }
                return std::nullopt;
            }
            case ChampionAssets::HeldWhen::AlternateLoaded: {
                // The server sends Start again while it stays loaded, so it shows from the first of a run of them.
                constexpr std::uint8_t AlternateEquip = 16, Start = 0x12, Cooldown = 0x05, Interrupt = 0x07;
                constexpr float LongestHold = 30;
                std::optional<float> since;
                for (const FlashRecord* event = LastAt(doings.flash, clock); event && event->at > clock - LongestHold; --event) {
                    if (event->player == doings.slot && event->slot == AlternateEquip) {
                        if (event->code == Start) since = event->at;
                        if (event->code == Cooldown || event->code == Interrupt) break;
                    }
                    if (event == doings.flash.data()) break;
                }
                return since;
            }
            case ChampionAssets::HeldWhen::UltimateNotReady: {
                if (HeldShowsSince(ChampionAssets::HeldWhen::UltimateReady, doings, clock)) return std::nullopt;
                return Playback::UltSince(doings.states, clock);
            }
            case ChampionAssets::HeldWhen::AmmoAbove: {
                const auto above = [ammoShare](const PlayerStateRecord& state) { return state.maxAmmo > 0 && state.ammo > ammoShare * state.maxAmmo; };
                const auto* state = LastAt(doings.states, clock);
                if (!state || !above(*state)) return std::nullopt;
                const PlayerStateRecord* first = state;
                while (first != doings.states.data() && above(*(first - 1)))
                    --first;
                return first->at;
            }
        }
        return std::nullopt;
    }

    Effects::Vec3 Facing(double yawDegrees, double pitchDegrees) {
        constexpr double Radians = 0.017453292519943295;
        const double flat = std::cos(pitchDegrees * Radians);
        return {static_cast<float>(flat * std::cos(yawDegrees * Radians)), static_cast<float>(flat * std::sin(yawDegrees * Radians)), static_cast<float>(std::sin(pitchDegrees * Radians))};
    }

    namespace {
        // A stand in the axes the engine gives an actor or mesh turned so.
        Effects::Stand Turned(const Effects::Vec3& at, double yawDegrees, double pitchDegrees, double rollDegrees) {
            constexpr double Radians = 0.017453292519943295;
            const double yaw = yawDegrees * Radians, pitch = pitchDegrees * Radians, roll = rollDegrees * Radians;
            const double low = std::cos(roll) * std::sin(pitch);
            const Effects::Vec3 up{static_cast<float>(-low * std::cos(yaw) - std::sin(roll) * std::sin(yaw)), static_cast<float>(std::sin(roll) * std::cos(yaw) - low * std::sin(yaw)), static_cast<float>(std::cos(roll) * std::cos(pitch))};
            return {at, Facing(yawDegrees, pitchDegrees), up};
        }

        std::optional<Effects::Vec3> BeamTargetOf(const Snapshot& s, int player, float clock, const std::map<int, FightWalker>& bodies) {
            constexpr float Reach = 1;
            if (!s.streams) return std::nullopt;
            const int slot = SlotOfPlayer(s, player);
            if (slot < 0) return std::nullopt;
            const auto recent = Window(s.streams->Combat().View(), clock - Reach, clock);
            const auto last = std::find_if(recent.rbegin(), recent.rend(), [slot](const CombatRecord& record) { return ((HitCode(record) && !SummonOf(record)) || record.code == static_cast<std::uint8_t>(EventCode::Healed)) && record.source == slot && record.target != NoStreamPlayer && record.target != slot; });
            if (last == recent.rend()) return std::nullopt;
            const auto body = bodies.find(PlayerOfSlot(s, last->target));
            if (body == bodies.end()) return std::nullopt;
            return Effects::Vec3{static_cast<float>(body->second.at.x), static_cast<float>(body->second.at.y), static_cast<float>(body->second.at.z)};
        }

        std::optional<Effects::Vec3> TetherEndOf(const Snapshot& s, const Player& player, std::size_t ability, const ChampionAssets::AbilityEffect& effect, const FightPose::Use& use, float clock, Effects::Vec3 start, const std::map<int, FightWalker>& bodies) {
            constexpr float Before = 0.2f, HitBefore = 0.05f;
            const int slot = SlotOfPlayer(s, player.id);
            if (!s.streams || slot < 0) return std::nullopt;
            const auto equip = ChampionMoves::AbilityEquipSlotOf[ability];
            const auto shots = Window(s.streams->Of(static_cast<std::uint8_t>(slot)).shots.View(), use.start - Before, clock);
            const auto shot = std::find_if(shots.rbegin(), shots.rend(), [equip](const ShotRecord& each) { return each.slot == equip; });
            if (shot == shots.rend()) return effect.beamNeedsTarget ? std::nullopt : BeamTargetOf(s, player.id, clock, bodies);
            std::vector<std::uint8_t> targets;
            for (const auto& record : Window(s.streams->Combat().View(), shot->at - HitBefore, clock)) {
                if (!(HitCode(record) || record.code == static_cast<std::uint8_t>(EventCode::Healed)) || record.source != slot || record.device != shot->device || record.target == NoStreamPlayer || record.target == slot) continue;
                if (std::find(targets.begin(), targets.end(), record.target) == targets.end()) targets.push_back(record.target);
            }

            std::optional<Effects::Vec3> end;
            if (effect.beamTarget < targets.size())
                if (const auto body = bodies.find(PlayerOfSlot(s, targets[effect.beamTarget])); body != bodies.end()) end = Effects::Vec3{static_cast<float>(body->second.at.x), static_cast<float>(body->second.at.y), static_cast<float>(body->second.at.z)};
            if (effect.beamNeedsTarget) return end;
            // A latch's end flies out to what its shot reached; a beam that needs a player attaches to them at once.
            const Effects::Vec3 at = end.value_or(Effects::Vec3{static_cast<float>(shot->x), static_cast<float>(shot->y), static_cast<float>(shot->z)});
            const float speed = ChampionAssets::ReadShotStyle(shot->device, shot->mode, LookOf(player))->ballistics.speed;
            const Effects::Vec3 way{at.x - start.x, at.y - start.y, at.z - start.z};
            const float length = std::sqrt(way.x * way.x + way.y * way.y + way.z * way.z), reach = speed * (clock - shot->at);
            if (!(speed > 0) || reach >= length) return at;
            const float share = (std::max)(0.0f, reach) / (std::max)(length, 1.0f);
            return Effects::Vec3{start.x + way.x * share, start.y + way.y * share, start.z + way.z * share};
        }

        struct Teleport {
            float at = 0;
            Effects::Vec3 from, to;
        };

        // The first step along a track that no body makes by moving.
        std::optional<Teleport> TeleportIn(std::span<const TrackRecord> points) {
            constexpr double Shortest = 150, Fastest = 2000;
            const auto placeOf = [](const TrackRecord& point) { return Effects::Vec3{static_cast<float>(point.x), static_cast<float>(point.y), static_cast<float>(point.z)}; };
            for (std::size_t i = 1; i < points.size(); ++i) {
                const auto &before = points[i - 1], &after = points[i];
                const double distance = std::hypot(after.x - before.x, after.y - before.y, after.z - before.z);
                if (distance > Shortest && distance > Fastest * (std::max)(0.001f, after.at - before.at)) return Teleport{after.at, placeOf(before), placeOf(after)};
            }
            return std::nullopt;
        }

        std::optional<Teleport> TeleportOf(const Snapshot& s, int player, std::size_t ability, const FightPose::Use& use, float clock) {
            constexpr float Before = 0.2f, After = 0.5f;
            const int slot = SlotOfPlayer(s, player);
            if (!s.streams || slot < 0) return std::nullopt;
            const auto& own = s.streams->Of(static_cast<std::uint8_t>(slot));
            const auto equip = ChampionMoves::AbilityEquipSlotOf[ability];
            const auto shots = Window(own.shots.View(), use.start - Before, clock);
            const auto shot = std::find_if(shots.rbegin(), shots.rend(), [equip](const ShotRecord& each) { return each.slot == equip; });
            if (shot == shots.rend()) return std::nullopt;
            return TeleportIn(Window(own.tracks.View(), shot->at, (std::min)(clock, shot->at + ShotFlight::LongestFlight + After)));
        }

        // Where an effect that a ring event leaves in the world stands: at either end of a teleport, upright, else as the
        // player stood then.
        std::optional<Effects::Stand> LeftBehindBy(const FlashRecord& event, const FightPose::Track& track, bool watched) {
            constexpr float Near = 0.25f;
            const auto stood = ShownBodyAt(track, event.at, watched);
            if (event.code != static_cast<std::uint8_t>(EventCode::Teleport)) return stood ? std::optional(Effects::Stand{EffectVector(stood->at), Facing(stood->yaw, 0)}) : std::nullopt;
            const auto teleport = TeleportIn(Window(track.points, event.at - Near, event.at + Near));
            if (!teleport && !stood) return std::nullopt;
            return Effects::Stand{!teleport ? EffectVector(stood->at) : event.slot % 2 ? teleport->from : teleport->to, {0, 0, 1}};
        }

        // The step of the clock a way over the last `reach` seconds begins at: where its length was counted anew before that.
        long long WayBegins(float clock, float reach, float step, int countedEvery) {
            return static_cast<long long>(std::floor((clock - reach) / (step * static_cast<float>(countedEvery)))) * countedEvery;
        }

        // The way to `now` through where standAt says it stood at each step, as far back as it says something. Null without
        // any.
        template<class StandAt>
        std::shared_ptr<const Effects::Way> WayThrough(float clock, float reach, float step, int countedEvery, const Effects::Stand& now, const StandAt& standAt) {
            const auto last = static_cast<long long>(std::floor(clock / step)), first = WayBegins(clock, reach, step, countedEvery);
            auto way = std::make_shared<Effects::Way>();
            way->step = step;
            way->countedEvery = countedEvery;
            way->stands.reserve(static_cast<std::size_t>(last - first + 1));
            for (long long each = last; each >= first; --each) {
                const std::optional<Effects::Stand> stood = standAt(each);
                if (!stood) break;
                way->stands.push_back(*stood);
            }
            if (way->stands.empty()) return nullptr;
            std::reverse(way->stands.begin(), way->stands.end());
            way->first = last - static_cast<long long>(way->stands.size()) + 1;
            way->since = clock - step * static_cast<float>(last);
            way->now = now;
            return way;
        }

    } // namespace

    std::shared_ptr<const Effects::Way> WayOf(const FightPose::Track& track, float clock, float reach) {
        constexpr float StoodStill = 1, KeptFacing = 1;
        constexpr float Step = 1.0f / 30;
        constexpr int CountedEvery = 60;
        const auto now = BodyAt(track, clock);
        if (!now) return nullptr;
        const auto stood = [&now](const TrackRecord& point) { return std::hypot(now->at.x - point.x, now->at.y - point.y, now->at.z - point.z) < StoodStill && std::abs(std::remainder(static_cast<float>(point.yaw) - now->yaw, 360.0f)) < KeptFacing; };
        const auto points = Window(track.points, Step * static_cast<float>(WayBegins(clock, reach, Step, CountedEvery)), clock);
        const bool fell = track.fall && clock - reach < track.fall->LandsAt();
        if (!fell && std::all_of(points.begin(), points.end(), stood)) return nullptr;
        const auto standOf = [](const FightWalker& body) { return Effects::Stand{EffectVector(body.at), Facing(body.yaw, 0)}; };
        return WayThrough(clock, reach, Step, CountedEvery, standOf(*now), [&](long long step) {
            const auto body = BodyAt(track, Step * static_cast<float>(step));
            return body ? std::optional(standOf(*body)) : std::nullopt;
        });
    }

    namespace {
        // What pictures keep for each body, looked up by several threads at once. A value itself is only ever used by the
        // thread that works on its player.
        template<class Key, class Value>
        class KeptByKey {
        public:
            std::shared_ptr<Value> Of(const Key& key, std::size_t most) {
                std::scoped_lock lock(mutex_);
                if (values_.size() >= most) values_.clear();
                auto& value = values_[key];
                if (!value) value = std::make_shared<Value>();
                return value;
            }

        private:
            std::mutex mutex_;
            std::map<Key, std::shared_ptr<Value>> values_;
        };

        // The way a socket that now stands at `now` went, in steps short enough for a swing. Each step is posed once and kept:
        // that takes microseconds, and every picture asks for all of them.
        std::shared_ptr<const Effects::Way> SocketWayOf(const Carrier& carrier, const ChampionAssets::MeshSocket& socket, const Effects::Stand& now, float reach) {
            constexpr float Step = 1.0f / 60;
            constexpr int CountedEvery = 30;
            constexpr long long KeptBeyond = 300;
            constexpr std::size_t MostSockets = 256;
            struct Steps {
                long long first = 0;
                std::deque<std::optional<Effects::Stand>> stands; // None where the body wasn't there.
                long long End() const {
                    return first + static_cast<long long>(stands.size());
                }
            };
            // Another match's track may lie where a closed one's did, but doesn't begin at the same moment.
            static KeptByKey<std::tuple<const ChampionAssets::MeshSocket*, const TrackRecord*, float>, Steps> sockets;

            const auto last = static_cast<long long>(std::floor(carrier.clock / Step)), first = WayBegins(carrier.clock, reach, Step, CountedEvery);
            const auto own = sockets.Of({&socket, carrier.track->points.data(), carrier.track->points.front().at}, MostSockets);
            Steps& kept = *own;
            if (last < kept.first || first > kept.End()) kept = {last, {}};
            const auto posed = [&](long long step) { return carrier.socketAt(socket, Step * static_cast<float>(step)); };
            auto way = WayThrough(carrier.clock, reach, Step, CountedEvery, now, [&](long long step) {
                while (kept.End() <= step)
                    kept.stands.push_back(posed(kept.End()));
                while (kept.first > step)
                    kept.stands.push_front(posed(--kept.first));
                return kept.stands[static_cast<std::size_t>(step - kept.first)];
            });
            for (; kept.first < first - KeptBeyond; ++kept.first)
                kept.stands.pop_front();
            while (kept.End() > last + KeptBeyond)
                kept.stands.pop_back();
            return way;
        }

    } // namespace

    std::uint8_t ToldBy(const FlashRecord& generic) {
        // The extra byte's lowest bit keeps the event from its own player's game, which has played it already.
        return static_cast<std::uint8_t>(generic.packed >> LocalAnticheat::FlashEventLayout::kExtraShift >> 1);
    }

    Effects::SystemId CuedSystem(const ChampionAssets::RingCue& cue, Effects::SystemId system, const FlashRecord& event) {
        if (cue.parameter.empty()) return system;
        const Effects::Parameter told{cue.parameter, static_cast<float>(ToldBy(event))};
        return Effects::WithParameters(system, {&told, 1});
    }

    bool AddEffects(std::span<const Effects::Placed> systems, const Effects::Stand& stand, float age, float activeFor, float told, std::uint32_t seed, Effects::Relation relation, std::vector<Effects::Placement>& out, Carrier* carrier, const ChampionAssets::MeshSocket* socket) {
        if (socket && carrier && carrier->socketsHidden) return false;
        const Effects::Vec3 at = stand.at;
        bool ready = !systems.empty();
        for (const Effects::Placed& placed : systems) {
            const auto loaded = Effects::Read(placed.system);
            ready = ready && loaded.status == Effects::Status::Ready && loaded.system;
            Effects::Placement placement;
            placement.system = placed.system;
            placement.at = at;
            placement.forward = stand.forward;
            placement.up = stand.up;
            if (loaded.system && loaded.system->decal) {
                Decals::LayUnder(placement);
            } else if (const float reach = carrier && (carrier->track || carrier->wayOver) && loaded.system ? Effects::WayNeeded(*loaded.system) : 0; reach > 0) {
                if (socket && carrier->socketAt) {
                    placement.carriedBy = SocketWayOf(*carrier, *socket, stand, std::clamp(age, 0.0f, reach));
                } else {
                    if (reach > carrier->reaches) {
                        carrier->way = carrier->wayOver ? carrier->wayOver(reach) : WayOf(*carrier->track, carrier->clock, reach);
                        carrier->reaches = reach;
                    }
                    placement.carriedBy = carrier->way;
                }
            }
            placement.age = (std::max)(age, 0.0f);
            placement.activeFor = activeFor;
            placement.scale = placed.scale;
            placement.told = told;
            placement.seed = seed;
            placement.relation = relation;
            out.push_back(std::move(placement));
        }
        return ready;
    }

    namespace {
        // Where a socket stood when an effect left unattached (ClipEffect::attached) went off, worked out once: every frame
        // it lasts places it there.
        std::optional<Effects::Stand> KeptStand(const SocketKey& key, const std::function<std::optional<Effects::Stand>()>& work) {
            constexpr std::size_t MostKept = 1024;
            static std::mutex mutex;
            static std::map<SocketKey, std::optional<Effects::Stand>> kept;
            std::unique_lock lock(mutex);
            if (const auto known = kept.find(key); known != kept.end()) return known->second;
            lock.unlock();
            const auto stand = work();
            lock.lock();
            if (kept.size() >= MostKept) kept.clear();
            return kept.emplace(key, stand).first->second;
        }

        // The clips a body showed at a moment: a dance's while it danced, else its model's own.
        struct BodyClips {
            std::vector<FightPose::ClipShown> shown;
            std::shared_ptr<const ChampionAssets::Emote> dance;
            int awaited = 0; // The dance it should have shown, not read yet.
        };

        // An effect one of a body's clips started as it played, by the body's own clock.
        struct ClipStart {
            const ChampionAssets::ClipEffect* effect = nullptr;
            std::shared_ptr<const ChampionAssets::Emote> dance; // Whose it is, null for the model's own.
            float at = 0, until = FLT_MAX;                      // Until is when the body stopped showing the clip.
            std::uint32_t seed = 0;
        };

        // Calls place for each effect the clips a body showed over the last `reach` seconds and up to now started, as the
        // game's animation nodes send a clip's notifies off (UAnimNodeSequence::AdvanceBy): as it plays past them, whatever has
        // the body play it. Each step of the clock is looked at once and kept, clipsAt telling what the body showed then.
        template<class ClipsAt, class Reach, class Place>
        void EachClipStart(const std::shared_ptr<const ChampionAssets::Model>& model, const ChampionAssets::Look& look, const FightPose::Track& track, float clock, const BodyClips& now, const ClipsAt& clipsAt, const Reach& reach, const Place& place) {
            constexpr float Step = 1.0f / 30;
            constexpr long long KeptBefore = 300, StartsEarlier = 60;
            constexpr std::size_t MostBodies = 64;
            struct Kept {
                std::shared_ptr<const ChampionAssets::Model> model;
                long long first = 0, last = -1;
                BodyClips clips; // At the last step.
                std::deque<ClipStart> starts;
                int awaited = 0; // As BodyClips::awaited, of any step.
            };
            // Another match's track may lie where a closed one's did, but doesn't begin at the same moment.
            static KeptByKey<std::tuple<const ChampionAssets::Model*, const TrackRecord*, float, double>, Kept> bodies;

            const auto momentOf = [](long long step) { return Step * static_cast<float>(step); };
            const auto add = [&model](const BodyClips& before, const BodyClips& after, long long step, float moment, float seconds, auto& starts) {
                const auto& effects = after.dance ? after.dance->clipEffects : model->clipEffects;
                const auto& clips = after.dance ? *after.dance->clips : *model->clips;
                const std::span<const FightPose::ClipShown> shownBefore = before.dance == after.dance ? std::span(before.shown) : std::span<const FightPose::ClipShown>();
                for (const auto& shown : after.shown)
                    for (std::size_t each = 0; each < effects.size(); ++each) {
                        if (effects[each].clip != shown.clip) continue;
                        const auto ago = FightPose::PlayedPast(shownBefore, shown, clips.all[static_cast<std::size_t>(shown.clip)].seconds, effects[each].at, seconds);
                        if (ago) starts.push_back({&effects[each], after.dance, moment - *ago, FLT_MAX, static_cast<std::uint32_t>(step) * 40503u ^ static_cast<std::uint32_t>(0x4000 + each)});
                    }
            };

            const auto own = bodies.Of({model.get(), track.points.data(), track.points.front().at, track.fall ? track.fall->killedAt : 0}, MostBodies);
            Kept& kept = *own;
            const auto step = static_cast<long long>(std::floor(clock / Step));
            const bool fresh = !kept.model || (kept.awaited && ChampionAssets::ReadEmote(look, kept.awaited));
            if (fresh || step < kept.last || step > kept.last + StartsEarlier) {
                const auto from = step - static_cast<long long>(std::ceil(reach() / Step));
                if (fresh || from < kept.first || from > kept.last) {
                    // A clock that goes back a little soon does so again.
                    const long long first = step < kept.last && kept.last - step < StartsEarlier ? from - StartsEarlier : from;
                    kept = {model, first, first, clipsAt(momentOf(first)), {}};
                }
            }
            while (kept.last < step) {
                BodyClips next = clipsAt(momentOf(++kept.last));
                add(kept.clips, next, kept.last, momentOf(kept.last), Step, kept.starts);
                for (ClipStart& start : kept.starts)
                    if (start.until == FLT_MAX && (start.dance != next.dance || std::ranges::find(next.shown, start.effect->clip, &FightPose::ClipShown::clip) == next.shown.end())) start.until = momentOf(kept.last);
                if (next.awaited) kept.awaited = next.awaited;
                kept.clips = std::move(next);
            }
            kept.first = (std::max)(kept.first, step - KeptBefore);
            while (!kept.starts.empty() && kept.starts.front().at < momentOf(kept.first))
                kept.starts.pop_front();

            // No older than a jump to this moment would find.
            for (const ClipStart& start : kept.starts)
                if (start.at <= clock && start.at > momentOf(step) - EffectsPlayOutWithin) place(start);
            // From the last step to the picture's own moment.
            std::vector<ClipStart> latest;
            if (kept.last == step) add(kept.clips, now, step + 1, clock, clock - momentOf(step), latest);
            for (const ClipStart& start : latest)
                place(start);
        }

        // On a rider's own body, which stands on the mount's joint on a seat.
        std::optional<Effects::Stand> SocketOnRider(const ChampionAssets::Mount& mount, const ChampionModel::Pose& rider, const ChampionModel::Pose& ridden, const Position& where, float yaw, float feet, const ChampionAssets::MeshSocket& socket) {
            Position seat = where;
            if (mount.seat >= 0) {
                const float scale = mount.scale * 100; // Units in a metre of the model.
                const auto joint = ChampionModel::JointPosition(*mount.clips, ridden, mount.seat);
                const Effects::Vec3 ahead = Facing(yaw, 0);
                seat.x += scale * (ahead.y * joint[0] + ahead.x * joint[2]);
                seat.y += scale * (ahead.y * joint[2] - ahead.x * joint[0]);
                seat.z += scale * joint[1];
            }
            return SocketOnBody(*mount.riderClips, rider, seat, yaw, mount.riderScale, feet, socket);
        }

        void PlaceMountEffects(const FightView::Actor& rider, const ChampionAssets::Model& model, const FightPose::Track& track, int player, float clock, bool mayLoad, Effects::Relation relation, std::vector<Effects::Placement>& out) {
            constexpr float FirstMoment = 1.0f / 60;
            const auto& mount = *rider.mount;
            const auto since = FightPose::MountedSince(track, clock);
            if (!since || !mount.clips) return;
            const auto socketNow = [&](const ChampionAssets::MeshSocket& socket) { return SocketOnBody(*mount.clips, rider.mountPose, rider.where, rider.yaw, mount.scale, model.Feet(), socket); };
            Carrier carrier{&track, clock, [&](const ChampionAssets::MeshSocket& socket, float moment) -> std::optional<Effects::Stand> {
                                const auto body = ShownBodyAt(track, moment, relation == Effects::Relation::Owner);
                                const auto riding = body ? FightPose::Ride(mount, track, moment) : std::nullopt;
                                if (!riding) return std::nullopt;
                                // The game moves the new mount down to its rider's feet (TgPawn.CreateMountMeshAndEffects), but what
                                // its effects leave in the world in their first moment stays above.
                                const float feet = moment < *since + FirstMoment ? 0 : model.Feet();
                                return SocketOnBody(*mount.clips, riding->mount, body->at, riding->yaw, mount.scale, feet, socket);
                            }};

            const auto request = [mayLoad](const Effects::Placed& placed) {
                if (mayLoad && Effects::Read(placed.system).status == Effects::Status::Loading) Effects::Request(std::span(&placed, 1));
            };

            const auto seed = static_cast<std::uint32_t>(player) * 2654435761u;
            if (!mount.clipEffects.empty())
                for (const auto& play : FightPose::MountPlays(mount, track, clock)) {
                    for (std::size_t each = 0; each < mount.clipEffects.size(); ++each) {
                        const auto& effect = mount.clipEffects[each];
                        const auto socket = mount.sockets.find(effect.effect.socket);
                        if (effect.clip != play.clip || socket == mount.sockets.end()) continue;
                        EachNotified(play, effect.at, clock, Effects::Read(effect.effect.placed.system).system.get(), [&](float started, float activeFor) {
                            request(effect.effect.placed);
                            const auto placed = effect.attached ? socketNow(socket->second) : KeptStand({&mount, track.points.data(), started, 0.0f, effect.effect.socket}, [&] { return carrier.socketAt(socket->second, started); });
                            if (placed) AddEffects(std::span(&effect.effect.placed, 1), *placed, clock - started, activeFor, 1, seed ^ static_cast<std::uint32_t>(started * 1000) ^ static_cast<std::uint32_t>(0x6000 + each), relation, out, effect.attached ? &carrier : nullptr, &socket->second);
                        });
                    }
                }
            const std::size_t rows = mount.arriving.size() + mount.ridden.size();
            for (std::size_t each = 0; each < rows; ++each) {
                const bool arriving = each < mount.arriving.size();
                const auto& effect = arriving ? mount.arriving[each] : mount.ridden[each - mount.arriving.size()];
                request(effect.placed);
                const auto socket = mount.sockets.find(effect.socket);
                const auto placed = socket != mount.sockets.end() ? socketNow(socket->second) : std::nullopt;
                AddEffects(std::span(&effect.placed, 1), placed.value_or(Effects::Stand{EffectVector(rider.where), Facing(rider.yaw, 0)}), clock - *since, arriving ? Effects::PlaysOut : UntilItGoes, 1, seed ^ static_cast<std::uint32_t>(*since * 1000) ^ static_cast<std::uint32_t>(0x6800 + each), relation, out, &carrier, placed ? &socket->second : nullptr);
            }
        }

        // What a pet's clips started on its sockets, as those stand now.
        void PlacePetClipEffects(const ChampionAssets::Model& model, const PetMoment& moment, const ChampionModel::Pose& pose, bool mayLoad, std::uint32_t seed, Effects::Relation relation, Carrier& carrier, std::vector<Effects::Placement>& out) {
            for (const auto& play : moment.plays)
                for (std::size_t each = 0; each < model.clipEffects.size(); ++each) {
                    const auto& effect = model.clipEffects[each];
                    const auto socket = model.sockets.find(effect.effect.socket);
                    if (effect.clip != play.clip || socket == model.sockets.end()) continue;
                    const std::span placed(&effect.effect.placed, 1);
                    if (mayLoad) Effects::Request(placed);
                    EachNotified(play, effect.at, carrier.clock, Effects::Read(effect.effect.placed.system).system.get(), [&](float started, float activeFor) {
                        if (const auto stand = SocketOnModel(model, *model.clips, pose, moment.where, moment.yaw, socket->second)) AddEffects(placed, *stand, carrier.clock - started, activeFor, 1, seed ^ static_cast<std::uint32_t>(started * 1000) ^ static_cast<std::uint32_t>(0x4000 + each), relation, out, &carrier);
                    });
                }
        }

        void PlaceTalentMarker(const Snapshot& s, int id, const ChampionAssets::AbilityEffects& effects, const FightPose::Doings& doings, const std::map<int, FightPose::Track>& tracks, float clock, bool mayLoad, Effects::Relation relation, std::vector<Effects::Placement>& out) {
            constexpr unsigned TalentEquipSlot = 26;
            constexpr float SetOffBefore = 0.5f;
            const int slot = SlotOfPlayer(s, id);
            const auto track = tracks.find(id);
            if (slot < 0 || track == tracks.end()) return;
            const auto records = s.streams->Of(static_cast<std::uint8_t>(slot)).abilities[static_cast<std::size_t>(AbilityIndex(TalentEquipSlot))].View();
            const auto use = FightPose::LatestUse(records, clock);
            const AbilityRecord* fired = use ? LastAt(records, use->start) : nullptr;
            if (!use || clock >= use->end || !fired) return;
            const auto marker = effects.talentMarkers.find(fired->device);
            if (marker == effects.talentMarkers.end()) return;
            float setOff = use->start;
            for (const auto& stream : doings.abilities)
                if (const auto ability = FightPose::LatestUse(stream, use->start); ability && ability->start >= use->start - SetOffBefore) setOff = (std::min)(setOff, ability->start);
            const auto at = StandingAt(track->second, setOff);
            if (!at) return;
            if (mayLoad) Effects::Request(marker->second);
            AddEffects(marker->second, {EffectVector(*at)}, clock - use->start, use->end == FLT_MAX ? UntilItGoes : use->end - use->start, 1, static_cast<std::uint32_t>(id) * 2654435761u ^ static_cast<std::uint32_t>(use->start * 1000) ^ 0x7000u, relation, out);
        }

        // Null for an effect that names nobody known.
        const Player* CauserOf(const Snapshot& s, const EffectRecord& entry) {
            // The players by their numbers, worked out again as a recording grows by a quarter.
            static std::weak_ptr<const Streams> foundIn;
            static std::size_t read = 0;
            static std::array<int, 16> players{};
            const auto numberOf = [](const EffectRecord& each) { return static_cast<std::uint32_t>(each.extra) >> 28; };
            const auto number = numberOf(entry);
            if (number == 0) return nullptr;
            static std::mutex mutex;
            std::scoped_lock lock(mutex);
            const bool known = foundIn.lock() == s.streams;
            std::size_t entries = 0;
            if (!known || !players[number])
                for (const auto& [id, player] : s.players)
                    if (const PlayerStreams* own = s.StreamsOf(id)) entries += own->effects.View().size();
            if (!known || (!players[number] && entries > read + read / 4)) {
                foundIn = s.streams;
                read = entries;
                // A recording names them only as causes. What three players or more are each under from a cause of their own, as
                // the passives every champion has, comes from themselves: the more of them, the surer.
                std::map<int, std::map<int, std::uint32_t>> holders; // By group, each with the number that caused it, 0 for several.
                for (const auto& [id, player] : s.players) {
                    const PlayerStreams* own = s.StreamsOf(id);
                    if (!own) continue;
                    for (const EffectRecord& each : own->effects.View()) {
                        const auto named = holders[each.group].try_emplace(id, numberOf(each)).first;
                        if (named->second != numberOf(each)) named->second = 0;
                    }
                }
                std::array<std::map<int, std::size_t>, 16> votes;
                for (const auto& [group, causes] : holders) {
                    std::set<std::uint32_t> numbers;
                    if (causes.size() < 3 || !std::ranges::all_of(causes, [&numbers](const auto& cause) { return cause.second && numbers.insert(cause.second).second; })) continue;
                    for (const auto& [id, cause] : causes)
                        votes[cause][id] += causes.size();
                }
                for (std::size_t each = 0; each < votes.size(); ++each) {
                    const auto surest = std::ranges::max_element(votes[each], {}, [](const auto& vote) { return vote.second; });
                    players[each] = surest == votes[each].end() ? 0 : surest->first;
                }
            }
            return PlayerById(s, players[number]);
        }

    } // namespace

    ChampionAssets::Look CauserLook(const Snapshot& s, const Player& bearer, const EffectRecord& entry) {
        const Player* causer = CauserOf(s, entry);
        return LookOf(causer ? *causer : bearer);
    }

    std::vector<StatusSpan> StatusesAround(std::span<const ListIndexRecord> index, std::span<const EffectRecord> entries, float clock) {
        std::vector<StatusSpan> spans;
        const auto later = [](float at, const ListIndexRecord& list) { return at < list.at; };
        auto list = std::upper_bound(index.begin(), index.end(), clock - EffectsPlayOutWithin, later);
        if (list != index.begin()) --list;
        const auto end = std::upper_bound(index.begin(), index.end(), clock, later);
        std::vector<float> seenUntil;
        for (; list != end; ++list) {
            if (list->offset > entries.size() || list->count > entries.size() - list->offset) continue;
            const float next = std::next(list) != end ? std::next(list)->at : FLT_MAX;
            for (const EffectRecord& entry : entries.subspan(list->offset, list->count)) {
                std::size_t known = 0;
                while (known < spans.size() && !(spans[known].entry.group == entry.group && spans[known].entry.slot == entry.slot && seenUntil[known] == list->at))
                    ++known;
                if (known == spans.size()) {
                    spans.push_back({entry, ListedSince(index, entries, list->at, [&entry](const EffectRecord& each) { return each.group == entry.group && each.slot == entry.slot; })});
                    seenUntil.push_back(next);
                } else {
                    seenUntil[known] = next;
                    spans[known].entry.endsAt = entry.endsAt;
                    spans[known].entry.length = entry.length;
                }
            }
        }
        for (std::size_t each = 0; each < spans.size(); ++each)
            if (seenUntil[each] <= clock) spans[each].lasted = seenUntil[each] - spans[each].start;
        return spans;
    }

    namespace {
        // The last hit, heal or shot between two moments of whoever caused a status on the player in a stream slot.
        std::optional<float> CausedAt(const Snapshot& s, int slot, const PlayerStreams& own, const EffectRecord& status, float after, float by) {
            constexpr std::uint8_t WeaponSlot = 1;
            const Player* causer = CauserOf(s, status);
            const int source = causer ? SlotOfPlayer(s, causer->id) : -1;
            const auto combat = Window(s.streams->Combat().View(), after, by);
            const auto did = std::find_if(combat.rbegin(), combat.rend(), [&](const CombatRecord& record) {
                constexpr std::uint8_t Latent = 16; // What a status there already does.
                return record.target == slot && (causer ? record.source == source : record.source != slot) && (HitCode(record) || record.code == static_cast<std::uint8_t>(EventCode::Healed)) && !(record.flags & Latent);
            });
            if (did != combat.rend()) return did->at;
            if (source != slot) return std::nullopt;
            const auto shots = Window(own.shots.View(), after, by);
            const auto shot = std::find_if(shots.rbegin(), shots.rend(), [](const ShotRecord& each) { return each.slot > WeaponSlot && !(each.flags & ShotRepeat); });
            return shot != shots.rend() ? std::optional(shot->at) : std::nullopt;
        }

        // From when to when a device of theirs kept a status on them as it fired. None for a status of any other kind.
        std::optional<FightPose::Use> KeptWhileFiring(const PlayerStreams& own, int group, float listed) {
            for (const auto& ability : own.abilities) {
                const auto records = ability.View();
                const AbilityRecord* last = LastAt(records, listed);
                if (!last) continue;
                const auto device = ChampionAssets::ReadDeviceView(last->device);
                const auto found = std::ranges::find(device->groupsWhileFiring, group, &ChampionAssets::DeviceView::GroupWhileFiring::group);
                const auto use = found != device->groupsWhileFiring.end() ? FightPose::LatestUse(records, listed) : std::nullopt;
                if (!use) continue;
                const float fire = found->fromFire || found->untilFire ? FightPose::FirstFireOf(records, *use, FLT_MAX) : FLT_MAX;
                const FightPose::Use kept{found->fromFire ? fire : use->start, found->untilFire ? (std::min)(fire, use->end) : use->end};
                if (kept.start <= listed && listed - kept.start <= StatusesReadApart) return kept;
            }
            return std::nullopt;
        }
    } // namespace

    StatusList StatusesOn(const Snapshot& s, const Player& player, const PlayerStreams& own, float clock) {
        constexpr float Rounding = 0.002f;
        const auto index = own.effectIndex.View();
        const int slot = SlotOfPlayer(s, player.id);
        // What is first listed at a moment came since the read before. A match server lists it as it comes.
        const auto cameAt = [&](const EffectRecord& status, float listed) {
            if (s.byServer) return listed;
            const ListIndexRecord* before = LastAt(index, listed - Rounding);
            const float after = (std::max)(listed - StatusesReadApart, before ? before->at : 0);
            // Someone else may have renewed it since.
            const auto list = ListAt(index, own.effects.View(), listed + Rounding);
            const auto first = std::ranges::find_if(list, [&status](const EffectRecord& each) { return each.group == status.group && each.slot == status.slot; });
            return CausedAt(s, slot, own, first != list.end() ? *first : status, after, listed).value_or(listed);
        };

        StatusList on{StatusesAround(index, own.effects.View(), clock + StatusesReadApart), {}};
        for (const ListIndexRecord& list : Window(index, clock - EffectsPlayOutWithin, clock + StatusesReadApart))
            on.changes.push_back(list.at);
        const auto changedAt = [&on](float listed, float really) {
            std::erase_if(on.changes, [listed](float change) { return std::abs(change - listed) < Rounding; });
            on.changes.push_back(really);
        };
        for (StatusSpan& span : on.spans) {
            const float listed = span.start, gone = span.start + span.lasted, length = span.entry.length, renewed = span.entry.endsAt - length;
            const auto firing = KeptWhileFiring(own, span.entry.group, listed);
            span.start = firing ? firing->start : cameAt(span.entry, listed);
            changedAt(listed, span.start);
            if (span.lasted == UntilItGoes) continue;
            // One that ran out or whose device stopped was gone before the list was read again.
            const float ended = firing ? firing->end : length > 0 ? cameAt(span.entry, renewed) + length : gone;
            span.lasted = (ended <= gone && gone - ended <= 2 * StatusesReadApart ? ended : gone) - span.start;
            changedAt(gone, span.start + span.lasted);
        }
        std::erase_if(on.spans, [clock](const StatusSpan& span) { return span.start > clock; });
        std::ranges::sort(on.changes);
        return on;
    }

    namespace {
        // What a status does to a body, as the track's points show it.
        constexpr std::uint32_t BodyBits = (TrackPostureMask << TrackPostureShift) | (TrackPolymorphMask << TrackPolymorphShift);

        // When the body changed between a point and the one before it. The points lie up to an eighth of a second apart, but a
        // status that holds a body comes with a hit and goes as its time runs out, so both ends of a stretch and that hit
        // tell each of them closer.
        float BodyChangedAt(const Snapshot& s, int slot, const PlayerStreams& own, std::size_t at) {
            // The longest one holds, in points, and how much later than its time it may go.
            constexpr std::size_t LongestStretch = 100;
            constexpr float Late = 0.02f;
            const auto points = own.tracks.View();
            const auto goesOn = [points](std::size_t from) { return ((points[from].flags ^ points[from + 1].flags) & BodyBits) == 0; };
            const bool over = (points[at].flags & BodyBits) == 0;
            // The last point before the stretch and its own last.
            std::size_t before = over ? at - 1 : at, last = before;
            while (before > 0 && at - before < LongestStretch && goesOn(before - 1))
                --before;
            while (last + 1 < points.size() && last < at + LongestStretch && goesOn(last))
                ++last;
            const float middle = (points[at - 1].at + points[at].at) / 2;
            if (before == 0 || last + 1 == points.size()) return middle;
            --before;

            const float after = points[before].at, by = points[before + 1].at, held = points[last].at, gone = points[last + 1].at;
            for (const StatusSpan& status : StatusesAround(own.effectIndex.View(), own.effects.View(), by + StatusesReadApart)) {
                const float length = status.entry.length, listed = status.entry.endsAt - length;
                const float earliest = (std::max)(after, held - length - Late), latest = (std::min)(by, gone - length);
                if (length <= 0 || listed <= after || earliest > latest) continue;
                const float began = CausedAt(s, slot, own, status.entry, earliest, latest).value_or((earliest + latest) / 2);
                return over ? std::clamp(began + length, held, gone) : began;
            }
            return middle;
        }

        // When a status listed or gone at a moment really came or went, by what it does to the body.
        float BodyChangedBy(const Snapshot& s, int slot, const PlayerStreams& own, float moment) {
            const auto points = own.tracks.View();
            const auto later = std::ranges::lower_bound(points, moment, {}, &TrackRecord::at);
            const auto last = static_cast<std::size_t>(later - points.begin()) + (later != points.end() ? 1 : 0);
            for (std::size_t each = last; each-- > 1 && points[each].at > moment - StatusesReadApart;)
                if ((points[each].flags ^ points[each - 1].flags) & BodyBits) return BodyChangedAt(s, slot, own, each);
            return moment;
        }

        FightPose::HelplessChanges HelplessChangesAt(const Snapshot& s, int slot, const PlayerStreams& own, float clock) {
            // Longer ago nothing of one shows any more.
            constexpr float Shows = 8;
            FightPose::HelplessChanges changes{};
            const auto points = own.tracks.View();
            const auto next = std::ranges::upper_bound(points, clock, {}, &TrackRecord::at);
            auto each = static_cast<std::size_t>(next - points.begin()) + (next != points.end() ? 1 : 0);
            for (std::size_t found = 0; found < changes.size() && each-- > 1 && points[each].at > clock - Shows;) {
                const TrackRecord &from = points[each - 1], &to = points[each];
                if (((from.flags ^ to.flags) & BodyBits) == 0 || !(FightPose::Helpless(from) || FightPose::Helpless(to))) continue;
                changes[found++] = {to.at, BodyChangedAt(s, slot, own, each)};
            }
            return changes;
        }
    } // namespace

    void AddForcedThirdPerson(const Snapshot& s, int slot, const PlayerStreams& own, float clock, float later, bool mayLoad, std::vector<HeldOut>& spans) {
        for (const StatusSpan& status : StatusesAround(own.effectIndex.View(), own.effects.View(), clock + StatusesReadApart)) {
            if (mayLoad) ChampionAssets::RequestStatusLooks({&status.entry.group, 1});
            if (ChampionAssets::ForcesThirdPerson(status.entry.group)) spans.push_back({BodyChangedBy(s, slot, own, status.start) + later, BodyChangedBy(s, slot, own, status.start + status.lasted) + later});
        }
    }

    bool ShotsShow(const FightPose::Doings& doings, const ChampionAssets::Look& look, bool own, std::uint8_t equip, float start, float end, Effects::Role role) {
        constexpr float ShotBefore = 0.2f;
        const auto shots = Window(doings.shots, start - ShotBefore, end);
        return std::any_of(shots.begin(), shots.end(), [&](const ShotRecord& shot) {
            if (shot.slot != equip) return false;
            const auto style = ChampionAssets::ReadShotStyle(shot.device, shot.mode, look);
            // An instant shot of an ability shows its beam and hits alone, and what runs along the ground no flash.
            if (role == Effects::Role::Muzzle && (style->kind != ChampionAssets::ShotKind::Flying || style->ballistics.hugsGround)) return false;
            const auto* effects = own && style->ownEffects ? style->ownEffects.get() : style->effects.get();
            return effects && !effects->Of(role).empty();
        });
    }

    void AddFiredStatuses(const PlayerStreams& own, float clock, std::vector<StatusSpan>& spans) {
        constexpr float OnceFor = 1;
        // Ability and support shots, as Koga's Skewer at EQP_SUPPORT_2: the weapon's own are left out, as they come many a second.
        constexpr std::uint8_t WeaponSlot = 1;
        for (const ShotRecord& shot : Window(own.shots.View(), clock - OnceFor - EffectsPlayOutWithin, clock)) {
            if (shot.slot <= WeaponSlot || (shot.flags & ShotRepeat)) continue;
            const auto view = ChampionAssets::ReadDeviceView(shot.device);
            if (!view->known) ChampionAssets::RequestDeviceViews({&shot.device, 1});
            if (shot.mode >= view->firedGroups.size()) continue;
            for (const int group : view->firedGroups[shot.mode]) {
                EffectRecord entry{};
                entry.group = group;
                entry.extra = EffectFromFriend;
                spans.push_back({entry, shot.at, OnceFor});
            }
        }
    }

    void AddHitStatuses(const Snapshot& s, const Player& player, float clock, std::vector<StatusSpan>& spans) {
        constexpr float OnceFor = 1, Shows = 3, LongestFlight = 5;
        const int slot = SlotOfPlayer(s, player.id);
        for (const CombatRecord& hit : Window(s.streams->Combat().View(), clock - Shows, clock)) {
            if (hit.target != slot || !HitCode(hit) || SummonOf(hit)) continue;
            const Player* shooter = PlayerById(s, PlayerOfSlot(s, hit.source));
            if (!shooter || shooter->team == player.team) continue;
            // The hit doesn't say in which mode its device was fired.
            const auto shots = Window(s.streams->Of(hit.source).shots.View(), hit.at - LongestFlight, hit.at);
            const auto shot = std::find_if(shots.rbegin(), shots.rend(), [&](const ShotRecord& each) { return each.device == hit.device; });
            const auto style = ChampionAssets::ReadShotStyle(hit.device, shot != shots.rend() ? shot->mode : 0, LookOf(*shooter));
            for (const int group : style->hitGroups) {
                EffectRecord entry{};
                entry.group = group;
                spans.push_back({entry, hit.at, OnceFor, shooter});
            }
        }
    }

    namespace {
        // The last time by the clock that a status' effect started, which starts with each change that finds it run out.
        float LastStart(const Effects::System& system, const StatusSpan& span, std::span<const float> changes, float clock) {
            const auto from = std::ranges::upper_bound(changes, span.start), to = std::ranges::lower_bound(from, changes.end(), (std::min)(std::nextafter(clock, FLT_MAX), span.start + span.lasted));
            if (from == to || !Effects::RunsOut(system)) return span.start;
            const auto over = [&system](float start, float change) { return Effects::Over(system, change - start, Effects::PlaysOut); };
            // Whatever started before, it is over at a change that follows the one before by longer than it plays.
            auto change = to - 1;
            while (change != from && !over(*(change - 1), *change))
                --change;
            float start = change != from || over(span.start, *change) ? *change : span.start;
            for (; change != to; ++change)
                if (over(start, *change)) start = *change;
            return start;
        }
    } // namespace

    void PlaceStatus(const ChampionAssets::StatusLook::System& shown, StatusSpan span, std::span<const float> changes, const Effects::Stand& stand, const ChampionAssets::MeshSocket* socket, std::uint32_t seed, Effects::Relation relation, float clock, bool mayLoad, Carrier& carrier, std::vector<Effects::Placement>& out) {
        const auto loaded = Effects::Read(shown.placed.system);
        if (mayLoad && loaded.status == Effects::Status::Loading) Effects::Request(std::span(&shown.placed, 1));
        if (const float again = loaded.system ? LastStart(*loaded.system, span, changes, clock) : span.start; again > span.start) {
            seed ^= static_cast<std::uint32_t>((again - span.start) * 1000) * 2246822519u;
            if (span.lasted < UntilItGoes) span.lasted -= again - span.start;
            span.start = again;
        }
        const float since = clock - span.start;
        if (span.lasted < UntilItGoes && (!loaded.system || Effects::Over(*loaded.system, since, span.lasted))) return;
        // A status shows the side of whoever caused it (UTgSpecialFx::GetLocalPlayerPSCChannels).
        if (!(span.entry.extra & EffectFromFriend)) {
            using Effects::Relation;
            if (relation != Relation::Owner) {
                relation = relation == Relation::Friendly ? Relation::Enemy : Relation::Friendly;
            } else if (loaded.system && !Effects::HasOwnersSide(*loaded.system)) {
                relation = Relation::Enemy;
            }
        }
        AddEffects(std::span(&shown.placed, 1), stand, since, span.lasted, 1, seed, relation, out, &carrier, socket);
    }

    namespace {
        struct HealGlow {
            float since = 0;
            float until = 0;
            float startedAway = -1; // Effects::Placement::startedAway.
        };

        // The wells heal once a second, give or take a tick of the server.
        constexpr float HealGlowsFor = 1, HealsApart = HealGlowsFor + 0.05f;

        struct Healed {
            std::weak_ptr<const Streams> foundIn;
            std::size_t read = 0;
            std::vector<float> at;
            std::vector<HealGlow> glows;
            HealGlow own; // The last that the watched player was asked for.
        };

        // When a player glows from being healed, worked out once and carried on while a recording grows: for a second from
        // each heal, one that falls into the glow of the last keeping it up (TgPawn.PlayHeal3P). Asked for one slot by one
        // thread at a time.
        Healed& HealedOf(const Snapshot& s, std::size_t slot) {
            static std::array<Healed, StreamPlayers> healed;
            Healed& own = healed[slot];
            const auto combat = s.streams->Combat().View();
            if (own.foundIn.lock() != s.streams || own.read > combat.size()) own = {s.streams};
            for (; own.read < combat.size(); ++own.read) {
                const CombatRecord& record = combat[own.read];
                if (record.code != static_cast<std::uint8_t>(EventCode::Healed) || record.target != slot) continue;
                if (own.at.empty() || record.at - own.at.back() > HealsApart) own.glows.push_back({record.at});
                own.at.push_back(record.at);
                own.glows.back().until = record.at + HealGlowsFor;
            }
            return own;
        }

        // The glow that the watched player last had round themselves: only heals that come while the camera is out of their eyes
        // start it and keep it up (TgPawn.PlaySpecialEffectEvent), and it plays on once it is back in them.
        std::optional<HealGlow> OwnGlow(const Snapshot& s, int id, FightPose::Doings doings, Healed& healed, std::span<const HeldOut> heldOut, float clock) {
            const double lead = ActionsLead(s, id);
            doings.lead = static_cast<float>(lead);
            const FightPose::Track track{doings.points};
            const auto outside = [&](double at) { return AwayFromEyesAt(&track, doings, at, false, heldOut).why != Outside::No; };
            // The lead is a whole match's, so one just after the camera left may have come just before.
            constexpr double Unsure = 0.05;
            const auto seen = [&](float heal) { return outside(heal + lead) && outside(heal + lead - Unsure); };
            const auto& heals = healed.at;
            auto last = std::upper_bound(heals.begin(), heals.end(), (std::min)(clock, static_cast<float>(doings.killedAt - lead)));
            do {
                if (last == heals.begin() || clock - *std::prev(last) > HealGlowsFor + EffectsPlayOutWithin) return std::nullopt;
                --last;
            } while (!seen(*last));
            auto first = last;
            for (auto heal = last; heal != heals.begin() && *first - *std::prev(heal) <= HealsApart;)
                if (seen(*--heal)) first = heal;

            if (healed.own.since != *first) {
                // It starts from where it last moved, as what hangs on a body does only while that is seen. Unseen for all
                // of this, it starts up close, as the films show.
                constexpr double LongestLookBack = 30;
                healed.own = {*first, 0, 0};
                const double start = *first + lead, oldest = start - LongestLookBack;
                const double left = LeftEyesBy(start, std::floor(start / CameraStep) * CameraStep, oldest, outside);
                double before = std::floor(left / CameraStep) * CameraStep;
                while (!outside(before) && before > oldest)
                    before -= CameraStep;
                const TrackRecord *there = FightPose::PointAt(track, BackInEyesBy(before, (std::min)(before + CameraStep, left), outside)), *here = FightPose::PointAt(track, start);
                if (outside(before) && there && here) healed.own.startedAway = std::hypot(here->x - there->x, here->y - there->y, here->z - there->z);
            }
            healed.own.until = *last + HealGlowsFor;
            return healed.own;
        }

        void PlaceHealGlow(const Snapshot& s, int id, const FightPose::Doings& doings, const Effects::Placed& glow, Effects::Vec3 at, Effects::Vec3 forward, float clock, bool mayLoad, Effects::Relation relation, Carrier& carrier, const FightPicture& picture, std::vector<Effects::Placement>& out) {
            const int slot = SlotOfPlayer(s, id);
            if (slot < 0 || !glow.system) return;
            Healed& healed = HealedOf(s, static_cast<std::size_t>(slot));
            const auto& glows = healed.glows;
            auto shown = std::upper_bound(glows.begin(), glows.end(), clock, [](float moment, const HealGlow& each) { return moment < each.since; });
            for (; shown != glows.begin() && std::prev(shown)->until + EffectsPlayOutWithin > clock; --shown) {
                const HealGlow& each = *std::prev(shown);
                if (mayLoad) Effects::Request(std::span(&glow, 1));
                const auto loaded = Effects::Read(glow.system);
                if (loaded.system && Effects::Over(*loaded.system, clock - each.since, each.until - each.since)) continue;
                const bool own = id == picture.watching;
                if (const auto seen = own ? OwnGlow(s, id, doings, healed, picture.heldOut, clock) : each) {
                    AddEffects(std::span(&glow, 1), {at, forward}, clock - seen->since, seen->until - seen->since, 1, static_cast<std::uint32_t>(id) * 2654435761u ^ static_cast<std::uint32_t>(seen->since * 1000) ^ 0x7800u, relation, out, &carrier);
                    out.back().startedAway = seen->startedAway;
                }
                if (own) return;
            }
        }
    } // namespace

    void PlaceGlowRoundEyes(const Snapshot& s, const FightWalker& walker, const FightPose::Track& track, const FightPicture& picture, bool mayLoad, std::vector<Effects::Placement>& out) {
        const auto effects = ChampionAssets::ReadAbilityEffects(LookOf(KnownPlayer(s, picture.watching)));
        const auto clock = static_cast<float>(picture.clock);
        Carrier carrier{&track, clock};
        if (effects) PlaceHealGlow(s, picture.watching, DoingsOf(s, picture.watching), effects->healed, EffectVector(walker.at), Facing(walker.yaw, 0), clock, mayLoad, Effects::Relation::Owner, carrier, picture, out);
    }

    namespace {
        void FindLockedHeads(const Snapshot& s, const std::map<int, FightPose::Track>& tracks, const std::map<int, FightWalker>& bodies, FightPicture& picture, float clock) {
            constexpr int HeadhunterDevice = 13250, UltimateAbility = 3;
            constexpr float TypicalHalfHeight = 55, HeadAbove = 0.85f;
            if (!picture.watching || picture.watchedDead || picture.outsideEyes) return;
            const Player& hunter = KnownPlayer(s, picture.watching);
            const auto ult = DoingsOf(s, hunter.id).abilities[UltimateAbility];
            const AbilityRecord* last = LastAt(ult, clock);
            const auto use = last && last->device == HeadhunterDevice ? FightPose::LatestUse(ult, clock) : std::nullopt;
            const auto eyes = use && clock < use->end ? EyesAt(tracks, hunter, clock) : std::nullopt;
            if (!eyes) return;
            picture.lockedFor = clock - use->start;
            const auto world = ShotFlight::WorldCollision();
            for (const auto& [target, walker] : bodies) {
                const Player& player = KnownPlayer(s, target);
                if (player.team == hunter.team || DeadByLives(player, clock)) continue;
                const auto model = ChampionAssets::Read({player.profile, player.skin, player.weaponSkin, player.champion}).model;
                const float half = model && model->halfHeight > 0 ? model->halfHeight : TypicalHalfHeight;
                Position head{walker.at.x, walker.at.y, walker.at.z + half * HeadAbove};
                // On the head joint of the body as drawn, where it is posed; the joint sits at the base of the skull.
                constexpr float JointToHeadMiddle = 8;
                const auto drawn = std::find_if(picture.actors.begin(), picture.actors.end(), [target](const FightView::Actor& actor) { return actor.player == target && actor.pose.count && !actor.body; });
                if (model && model->clips && drawn != picture.actors.end())
                    if (const auto joint = SocketOnModel(*model, drawn->clips ? *drawn->clips : *model->clips, drawn->pose, drawn->where, drawn->yaw, {"head"})) head = {joint->at.x, joint->at.y, joint->at.z + JointToHeadMiddle};
                if (!world || !world->Trace(eyes->at, head)) picture.lockedHeads.push_back(head);
            }
        }

        // The targeters that show who an ability is aimed at, by the champion whose eyes they are seen through. Heals carry
        // no ability, so a healer's targeter follows all their heals but those their summons make.
        // A targeter that also picks its ally from the aim, as the game does every `interval` seconds: an ally in sight whose
        // body meets the narrow cone along the aim within range becomes the target, and stays while it meets the wide one
        // and for `grace` seconds after. The cones' half-widths across and up, per unit along.
        struct AimedPick {
            float range = 0, interval = 0, grace = 0;
            float pickSide = 0, pickUp = 0, keepSide = 0, keepUp = 0;
        };

        // TgDevice_DruidRMBTargeting (device 24513): range 125, sampled every 0.1 s, kept 1 s (m_fPreferredTargetGracePeriod),
        // its "Io Targeting Cone" 0.76 by 1.04 across for 1.84 along, at CV2 0.04 of that to pick and CV1 0.35 to keep.
        constexpr AimedPick IoMoonlight{2000, 0.1f, 1, 0.413f * 0.04f, 0.567f * 0.04f, 0.413f * 0.35f, 0.567f * 0.35f};

        struct Targeter {
            const char* champion;
            TargetLook look;
            Playback::TargetRule rule;
            std::array<std::int32_t, 3> devices{}; // Whose hits it follows; none follows heals.
            const AimedPick* aimed = nullptr;
        };

        constexpr Targeter Targeters[] = {
            // Yokai Doll, Savage Tear and Bitter Betrayal strike her target: one attack's time before.
            {"Kasumi", TargetLook::Kasumi, {0.65f, 1.3f, 0.3f, true}, {31245, 31246, 31249}},
            // Moonlight's beam heals every 0.15 seconds while held, and its targeter is on whoever she can heal.
            {"Io", TargetLook::Healing, {0.2f, 0.45f, 0.15f, true}, {}, &IoMoonlight},
            // Kindle Soul and Astral Mark land at once and heal on over time: only the aim before the cast shows.
            {"Furia", TargetLook::Healing, {1, 2.5f, 0.3f, false}},
            {"Jenos", TargetLook::Healing, {1, 2.5f, 0.3f, false}},
            // Void Grip's bracket is on the enemy it lifts, and The Power Cosmeum's damage comes with it.
            {"Jenos", TargetLook::Jenos, {1, 2.5f, 0.3f, false}, {19187, 19190}},
        };

        struct AimedAlly {
            const Player* player = nullptr;
            const FightPose::Track* track = nullptr;
            float halfHeight = 0;
        };

        // The ally the aim picks at a sample time, keeping `kept` while it stays in the wide cone. 0 for none.
        int AimedAllyAt(const std::map<int, FightPose::Track>& tracks, const Player& caster, std::span<const AimedAlly> allies, const AimedPick& pick, float at, int kept, const ShotFlight::Collision* world) {
            constexpr float BodyRadius = 35, Radians = 0.017453292f;
            const auto eyes = EyesAt(tracks, caster, at);
            if (!eyes) return 0;
            const float yaw = eyes->yaw * Radians, pitch = eyes->pitch * Radians;
            const Position ahead{std::cos(pitch) * std::cos(yaw), std::cos(pitch) * std::sin(yaw), std::sin(pitch)};
            const Position side{-std::sin(yaw), std::cos(yaw), 0};
            const Position up{-std::sin(pitch) * std::cos(yaw), -std::sin(pitch) * std::sin(yaw), std::cos(pitch)};
            const auto dot = [](const Position& a, const Position& b) { return a.x * b.x + a.y * b.y + a.z * b.z; };
            int best = 0;
            double bestOff = DBL_MAX;
            for (const AimedAlly& ally : allies) {
                const int id = ally.player->id;
                if (DeadByLives(*ally.player, at)) continue;
                const auto body = BodyAt(*ally.track, at);
                if (!body) continue;
                const Position to{body->at.x - eyes->at.x, body->at.y - eyes->at.y, body->at.z - eyes->at.z};
                const double along = dot(to, ahead);
                if (along <= 0 || along > pick.range) continue;
                const bool keeping = id == kept;
                const double across = std::abs(dot(to, side)) - BodyRadius, above = std::abs(dot(to, up)) - ally.halfHeight;
                if (across > along * (keeping ? pick.keepSide : pick.pickSide) || above > along * (keeping ? pick.keepUp : pick.pickUp)) continue;
                if (world && world->Trace(eyes->at, body->at)) continue;
                if (keeping) return id;
                const double off = (std::max)(across, 0.0) + (std::max)(above, 0.0);
                if (off < bestOff) {
                    best = id;
                    bestOff = off;
                }
            }
            return best;
        }

        // The aim's pick at the clock as the game's samples come to it, from a few seconds back so a kept target carries
        // over, fading in and out over the targeter's own time.
        std::optional<Playback::TargetShown> AimedTargetAt(const Snapshot& s, const std::map<int, FightPose::Track>& tracks, const Player& caster, const AimedPick& pick, float clock) {
            constexpr int Samples = 30;
            constexpr float TypicalHalfHeight = 55;
            std::vector<AimedAlly> allies;
            for (const auto& [id, track] : tracks) {
                const Player* ally = PlayerById(s, id);
                if (!ally || id == caster.id || ally->team != caster.team) continue;
                const auto model = ChampionAssets::Read({ally->profile, ally->skin, ally->weaponSkin, ally->champion}).model;
                allies.push_back({ally, &track, model && model->halfHeight > 0 ? model->halfHeight : TypicalHalfHeight});
            }
            if (allies.empty()) return std::nullopt;
            const auto world = ShotFlight::WorldCollision();
            const float last = std::floor(clock / pick.interval) * pick.interval;
            int kept = 0, faded = 0;
            float since = 0, gone = 0, keptValid = 0;
            for (int sample = Samples; sample >= 0; --sample) {
                const float at = last - static_cast<float>(sample) * pick.interval;
                const int picked = AimedAllyAt(tracks, caster, allies, pick, at, kept, world.get());
                if (picked && picked == kept) keptValid = at;
                if (!picked && kept && at - keptValid < pick.grace) continue;
                if (picked != kept) {
                    if (kept) {
                        faded = kept;
                        gone = at;
                    }
                    since = at;
                    kept = picked;
                    keptValid = at;
                }
            }
            const int shown = kept ? kept : faded;
            const float alpha = kept ? std::clamp((clock - since) / Playback::TargeterFade, 0.0f, 1.0f) : std::clamp(1 - (clock - gone) / Playback::TargeterFade, 0.0f, 1.0f);
            const int slot = shown ? SlotOfPlayer(s, shown) : -1;
            if (slot < 0 || alpha <= 0) return std::nullopt;
            return Playback::TargetShown{static_cast<std::uint8_t>(slot), alpha};
        }

        void FindTargetMarks(const Snapshot& s, const std::map<int, FightPose::Track>& tracks, const std::map<int, FightWalker>& bodies, FightPicture& picture, float clock) {
            constexpr float LongestLook = 30, TypicalHalfHeight = 55;
            if (!picture.watching || picture.watchedDead || picture.outsideEyes || !s.streams) return;
            const Player& caster = KnownPlayer(s, picture.watching);
            const int slot = SlotOfPlayer(s, caster.id);
            for (const Targeter& targeter : Targeters) {
                if (caster.champion != targeter.champion) continue;
                const bool hits = targeter.devices[0] != 0;
                std::vector<Playback::Landing> landings;
                for (const CombatRecord& record : Window(s.streams->Combat().View(), clock - LongestLook, clock + targeter.rule.lead + targeter.rule.gap)) {
                    if (record.source != slot || record.target == slot || record.target == NoStreamPlayer) continue;
                    const bool lands = hits ? HitCode(record) && !SummonOf(record) && std::find(targeter.devices.begin(), targeter.devices.end(), record.device) != targeter.devices.end() : record.code == static_cast<std::uint8_t>(EventCode::Healed) && record.device == 0;
                    if (lands) landings.push_back({record.at, record.target});
                }
                auto shown = Playback::TargetAt(landings, targeter.rule, clock);
                if (targeter.aimed)
                    if (const auto aimed = AimedTargetAt(s, tracks, caster, *targeter.aimed, clock); aimed && (!shown || aimed->alpha > shown->alpha)) shown = aimed;
                if (!shown) continue;
                const Player* target = PlayerById(s, PlayerOfSlot(s, shown->target));
                const auto body = target && !DeadByLives(*target, clock) ? bodies.find(target->id) : bodies.end();
                if (body == bodies.end()) continue;
                const auto model = ChampionAssets::Read({target->profile, target->skin, target->weaponSkin, target->champion}).model;
                picture.targetMarks.push_back({body->second.at, model && model->halfHeight > 0 ? model->halfHeight : TypicalHalfHeight, shown->alpha, targeter.look});
            }
        }

        struct BagThrower {
            int type = 0;
            const Player* owner = nullptr;
            float deployed = 0;
            Effects::Relation relation = Effects::Relation::Enemy;
        };

        void PlaceBagBombs(const Snapshot& s, float clock, bool mayLoad, const std::function<std::optional<BagThrower>(float, std::int32_t)>& throwerOf, std::vector<Effects::Placement>& out) {
            // Projectiles fall at twice the world's gravity (BallisticsOf). A bag throws for a few seconds after it is written.
            constexpr float BombGravity = -1500, LookBack = 15;
            constexpr std::size_t MostKept = 2048;
            using Key = std::tuple<const void*, const void*, std::size_t>;
            // Worked out once each against the map, as every picture asks for each bomb in the air.
            static std::map<Key, std::shared_ptr<const ShotFlight::Flight>> kept;
            const auto world = ShotFlight::WorldCollision();
            for (const auto& bag : Window(s.streams->BombBags().View(), clock - LookBack, clock)) {
                const auto thrower = throwerOf(bag.at, bag.bag);
                if (!thrower || !thrower->owner) continue;
                const auto deployable = ChampionAssets::ReadDeployable(WornDeployable(thrower->type, thrower->owner));
                const auto model = ChampionAssets::Read({thrower->owner->profile, thrower->owner->skin, thrower->owner->weaponSkin, thrower->owner->champion}).model;
                if (!deployable || !(deployable->refire > 0) || !model || (model->bagBombFlight.empty() && model->bagBombBlast.empty())) continue;
                if (mayLoad) {
                    Effects::Request(model->bagBombFlight);
                    Effects::Request(model->bagBombBlast);
                }
                const float first = thrower->deployed + deployable->firstFire;
                for (std::size_t thrown = 0; thrown < BombBagBombs; ++thrown) {
                    const float launchAt = first + static_cast<float>(thrown) * deployable->refire;
                    if (launchAt > clock) break;
                    const auto& point = bag.points[BombBagBombs - 1 - thrown];
                    const Position from{point[0], point[1], point[2]};
                    std::array<double, 3> way{from.x - bag.focus[0], from.y - bag.focus[1], from.z - bag.focus[2]};
                    const double length = std::hypot(way[0], way[1], way[2]);
                    if (!(length > 0)) continue;
                    for (double& axis : way)
                        axis /= length;
                    const Key key{world.get(), &bag, thrown};
                    std::shared_ptr<const ShotFlight::Flight> flight;
                    if (const auto known = kept.find(key); known != kept.end()) flight = known->second;
                    if (!flight) {
                        ShotFlight::Ballistics ballistics;
                        ballistics.speed = bag.speed;
                        ballistics.gravity = BombGravity;
                        ballistics.bounces = -1;
                        ballistics.bounceDamping = 0;
                        ballistics.fuseSeconds = bag.fuse;
                        ballistics.stopsAtPlayers = false;
                        flight = std::make_shared<const ShotFlight::Flight>(ShotFlight::Simulate(from, {way[0] * bag.speed, way[1] * bag.speed, way[2] * bag.speed}, ballistics, launchAt, world.get(), {}, {}));
                        if (world) {
                            if (kept.size() >= MostKept) kept.clear();
                            kept.emplace(key, flight);
                        }
                    }
                    const float since = clock - launchAt;
                    if (since > flight->ends + EffectsPlayOutWithin) continue;
                    const Effects::Vec3 facing{static_cast<float>(way[0]), static_cast<float>(way[1]), static_cast<float>(way[2])};
                    Effects::Placement placed;
                    placed.relation = thrower->relation;
                    placed.seed = static_cast<std::uint32_t>(bag.bag) * 2654435761u ^ static_cast<std::uint32_t>(thrown + 1) * 0x9e3779b9u;
                    placed.at = EffectVector(from);
                    placed.forward = facing;
                    placed.age = since;
                    placed.flight = flight;
                    placed.activeFor = flight->ends;
                    PlaceSystems(model->bagBombFlight, placed, out);
                    if (since < flight->ends) continue;
                    placed.flight = nullptr;
                    placed.seed ^= 0x51ed270bu;
                    placed.at = EffectVector(flight->stop);
                    placed.age = since - flight->ends;
                    placed.activeFor = Effects::PlaysOut;
                    PlaceSystems(model->bagBombBlast, placed, out);
                }
            }
        }

        // Inara's Impasse as the game lines up its pillars (TgDeploy_GeometryBarrierTank.SpawnMeshSegments): up to two on each
        // side of the middle one, a pillar apart along the wall's right. The ends are end caps and those between them middle
        // pieces; the left side's are turned round, and the middle pieces take turns so that neighbours face apart.
        constexpr float WallPillarsApart = 102; // TgPawn_BarrierTank.m_vSegmentExtent.Y.
        // A pillar's effects stand at its foot turned with the world, not with the pillar: ActivateDisplayGroups places them
        // in world space.
        constexpr Effects::Vec3 PillarEffectsAhead{1, 0, 0};

        struct WallPillarPlace {
            int along = 0; // Pillars to the right of the middle one, negative to its left.
            bool end = false;
            bool turned = false;
        };

        struct Wall {
            Position at; // Its actor, on the ground under the middle pillar.
            float yaw = 0;
            std::array<WallPillarPlace, 5> pillars{};
            int count = 0;
        };

        Wall WallOf(const Position& at, float yaw, int left, int right) {
            Wall wall{at, yaw};
            const auto add = [&wall](int along, bool end, bool turned) { wall.pillars[static_cast<std::size_t>(wall.count++)] = {along, end, turned}; };
            if (left == 2) add(-2, true, true);
            if (left >= 1) add(-1, left == 1, true);
            if (left == 0 && right == 0)
                add(0, false, false);
            else if (left == 0 || right == 0)
                add(0, true, left == 0);
            else
                add(0, false, left == 1);
            if (right >= 1) add(1, right == 1, right == 2 && left != 1);
            if (right == 2) add(2, true, false);
            return wall;
        }

        // A recorded wall. Its box, the recorded mesh, lies halfway between its outer pillars and spans them all, its width in
        // fifths of the whole. A file without that width has the most pillars that fit how far the box lies to one side; a
        // frame without the box has all five.
        Wall WallOf(const PieceRecord* pose, const MeshPlace& at) {
            constexpr double Radians = 0.017453292519943295;
            if (!pose) return WallOf({at.x, at.y, at.z}, at.yaw, 2, 2);
            const Position actor{pose->x, pose->y, pose->z};
            if (!(pose->flags & PieceMeshRead) || !(pose->mesh.scale > 0)) return WallOf(actor, pose->yaw, 2, 2);
            const double turn = pose->yaw * Radians;
            const double side = (pose->mesh.y - pose->y) * std::cos(turn) - (pose->mesh.x - pose->x) * std::sin(turn);
            const int lean = std::clamp(static_cast<int>(std::lround(side / (WallPillarsApart / 2))), -2, 2);
            int pillars = 5 - std::abs(lean);
            if (const int recorded = static_cast<int>(std::lround(pose->mesh.widthPercent / 20.0)); recorded > std::abs(lean) && recorded <= pillars && (recorded - 1 - lean) % 2 == 0) pillars = recorded;
            return WallOf(actor, pose->yaw, (pillars - 1 - lean) / 2, (pillars - 1 + lean) / 2);
        }

        Position PillarAt(const Wall& wall, const WallPillarPlace& pillar) {
            constexpr double Radians = 0.017453292519943295;
            const double turn = wall.yaw * Radians, along = pillar.along * WallPillarsApart;
            return {wall.at.x - std::sin(turn) * along, wall.at.y + std::cos(turn) * along, wall.at.z};
        }

        struct WallPillars {
            std::shared_ptr<const ChampionAssets::WallPillar> middle, end;

            const ChampionAssets::WallPillar& Of(const WallPillarPlace& place) const {
                return place.end ? *end : *middle;
            }
        };

        float HealthShare(const DeployableRecord& entry) {
            return entry.maxHealth ? std::clamp(static_cast<float>(entry.health) / entry.maxHealth, 0.0f, 1.0f) : 1.0f;
        }

        // Where an effect's particles stay on a player's body, seen or not. Zero while that can't be posed.
        Effects::Vec3 PlaceOnBody(const Snapshot& s, const FightPicture& picture, const Player& player, const FightPose::Track& track, const Effects::System::OnActor& on) {
            const bool watched = player.id == picture.watching;
            const auto shownAt = static_cast<float>(picture.clock - (watched ? 0 : picture.othersEarlier));
            const auto model = ChampionAssets::Read(LookOf(player)).model;
            const auto body = ShownBodyAt(track, shownAt, watched);
            if (!model || !model->clips || !body) return {};
            const auto socket = model->sockets.find(on.socket);
            if (socket == model->sockets.end()) return {};
            const auto& stand = StandInPicture(*model, track, DoingsOf(s, player.id), player.id, shownAt, body->yaw, body->pitch, nullptr, ActionsLead(s, player.id));
            const auto placed = stand.pose.count ? SocketOnModel(*model, *model->clips, stand.pose, body->at, stand.yaw, socket->second) : std::nullopt;
            if (!placed) return {};
            const Math::Vec3 ahead{placed->forward.x, placed->forward.y, placed->forward.z};
            const Math::Vec3 up{placed->up.x, placed->up.y, placed->up.z};
            const Math::Vec3 beside = ahead * on.beside.x + Math::Cross(up, ahead) * on.beside.y + up * on.beside.z;
            return {placed->at.x + beside.x, placed->at.y + beside.y, placed->at.z + beside.z};
        }

    } // namespace

    std::optional<EffectSpan> SpanOf(ChampionAssets::AbilityEffect::When when, const FightPose::SupportUse& use, float fullCharge, float clock) {
        using When = ChampionAssets::AbilityEffect::When;
        const auto between = [](float from, float until) { return EffectSpan{from, until == FLT_MAX ? UntilItGoes : until - from}; };
        const float held = (std::min)(use.fired, use.end);
        const float full = use.latestStart + fullCharge;
        switch (when) {
            case When::While:
                return between(use.start, use.end);
            case When::Charge:
                return between(use.latestStart, held);
            case When::Full:
                return full <= (std::min)(clock, held) ? std::optional(between(full, held)) : std::nullopt;
            case When::Firing:
                return use.firstFire < FLT_MAX ? std::optional(between(use.firstFire, (std::min)(use.finalFire, use.end))) : std::nullopt;
            case When::Fire:
                return use.lastFire >= 0 ? std::optional(EffectSpan{use.lastFire}) : std::nullopt;
            case When::Stop:
                return use.end <= clock ? std::optional(EffectSpan{use.end}) : std::nullopt;
            default:
                return EffectSpan{use.latestStart};
        }
    }

    Effects::Relation RelationTo(const Player& player, int watching, int viewersTeam) {
        if (player.id == watching) return Effects::Relation::Owner;
        return player.team == (std::max)(viewersTeam, 0) ? Effects::Relation::Friendly : Effects::Relation::Enemy;
    }

    namespace {
        const ObjectiveRecord* PointsAt(const Snapshot& s, float clock) {
            const auto* objective = HasObjective(s) ? LastAt(s.streams->Objective().View(), clock) : nullptr;
            return objective && objective->attackers == Playback::NoTeam ? objective : nullptr;
        }

        // As FightView::PointState has it.
        int PointStatus(const CapturePointRecord& point, int viewersTeam) {
            const bool held = point.status == Playback::PointActive && (point.controlling == 1 || point.controlling == 2);
            return !held ? 0 : point.controlling == (std::max)(viewersTeam, 0) ? 1 : 2;
        }
    } // namespace

    void TakeMapState(const Snapshot& s, FightPicture& picture, int viewersTeam, bool mayLoad) {
        if (!s.streams) return;
        const auto clock = static_cast<float>(picture.clock);
        // Each point's state for the meshes on it the game recolours (TgChaosCapturePoint.Tick).
        if (const auto* objective = PointsAt(s, clock)) {
            if (mayLoad) ObjectiveMap::Request(s.map);
            const auto map = ObjectiveMap::Get(s.map);
            const std::size_t recorded = (std::min)(static_cast<std::size_t>(objective->pointCount), std::size(objective->points));
            // Points are matched by their place in each list, which only a single point makes certain.
            for (std::size_t index = 0; map && index < recorded && recorded == map->points.size(); ++index) {
                const CapturePointRecord& point = objective->points[index];
                const auto& at = map->points[index].at;
                const int status = PointStatus(point, viewersTeam);
                picture.points.push_back({{at[0], at[1], at[2]}, status, status > 0 ? (std::max)(Playback::CaptureShareOf(*objective, point.controlling), 0.0f) : 0.0f});
            }
        }

        // The gates, doors and targets the map's script has moved or hidden by now.
        if (mayLoad) MapScript::Request(s.map);
        if (const auto script = MapScript::Get(s.map); script && !script->Empty()) {
            static std::vector<MapScript::Pose> poses;
            MapScript::PosesAt(*script, ScriptPlayed(s, script), clock, poses);
            for (const MapScript::Pose& pose : poses) {
                const MapScript::Actor& actor = script->actors[static_cast<std::size_t>(pose.actor)];
                picture.movers.push_back({actor.level, actor.exportIndex, pose.hidden, pose.moved});
            }
        }
    }

    void TakePieces(const Snapshot& s, const Fight& fight, const std::map<int, FightPose::Track>& tracks, const std::map<int, FightWalker>& bodies, FightPicture& picture, int viewersTeam, Outlines& outlines, bool mayLoad, std::vector<FightView::Actor>& posed, std::vector<ChampionAssets::Look>& notLoaded) {
        // A frame comes every half second, so frames further apart than this aren't one stretch of a moving deployable.
        constexpr float LongestStep = 0.75f, EndsBeforeFrame = 0.25f, BubbleRadius = 95, BubbleOverHead = 1.3f;
        constexpr double UnitsPerMetre = 100;
        if (!s.streams) return;
        const auto clock = static_cast<float>(picture.clock);
        const auto& streams = *s.streams;
        const auto ids = streams.PlayerIds();
        const auto ownerOf = [&](std::uint8_t slot) -> const Player* { return slot < ids.size() ? PlayerById(s, ids[slot]) : nullptr; };
        const auto teamOf = [&](std::uint8_t owner, std::uint8_t team) {
            const Player* player = ownerOf(owner);
            return player ? player->team : team == 0xff ? -1 : static_cast<int>(team);
        };

        const auto hidden = [&](int team) { return FightStillRunning(s, fight) && LocalTeam(s) >= 0 && team != LocalTeam(s); };
        // As shots pick their emitters: the watched player's own, even while the game holds their camera behind them, else
        // by the team of whoever's view it is.
        const auto relationOf = [&](int team, std::uint8_t owner) {
            const Player* player = ownerOf(owner);
            if (player && player->id == picture.watching) return Effects::Relation::Owner;
            return team == (viewersTeam >= 0 ? viewersTeam : 0) ? Effects::Relation::Friendly : Effects::Relation::Enemy;
        };

        // UIWorldOverlay's over a deployable or a pet. The mask has three bits for whom the sign shows to, by whose it is, then
        // three for the bar.
        const auto addSign = [&](const ChampionAssets::PieceLook& look, Outlined kind, int id, int team, int health, int maxHealth, WorldSign sign) {
            constexpr int BarBits = 3, AnyDistance = 0x8000, SameSize = 0x10000, OnlyOutOfSight = 0x20000;
            constexpr float Farthest = 4744, GoesWithin = 0.75f;
            const int shows = look.sign.shows, side = static_cast<int>(sign.whose);
            const bool barred = shows >> (side + BarBits) & 1 && maxHealth > 0 && sign.goneFor < 0;
            sign.marked = shows >> side & 1;
            if (!picture.watching || (!sign.marked && !barred) || sign.goneFor > GoesWithin) return;
            const Position eye = FightView::EyeOf(picture.camera);
            sign.distance = static_cast<float>(std::hypot(sign.place.x - eye.x, sign.place.y - eye.y));
            const bool within = sign.whose == Effects::Relation::Enemy ? sign.distance <= look.opponentsOutlineWithin : shows & AnyDistance || sign.distance <= Farthest;
            sign.shown = outlines.SignShown(kind, id, team, sign.place, within);
            if (sign.shown <= 0) return;
            sign.icon = look.sign.icon;
            sign.scale = look.sign.scale;
            sign.sameSize = shows & SameSize;
            sign.onlyAtEdge = shows & OnlyOutOfSight && outlines.InSight(sign.place);
            if (barred) {
                VitalsRecord vitals{};
                vitals.health = static_cast<std::uint16_t>(health);
                vitals.maxHealth = static_cast<std::uint16_t>(maxHealth);
                sign.bar = Playback::BarOf(vitals, 0, false);
            }
            picture.worldSigns.push_back(sign);
        };

        std::vector<ChampionAssets::WornPiece> askedDeployables, askedPets;
        const auto ask = [](std::vector<ChampionAssets::WornPiece>& list, const ChampionAssets::WornPiece& piece) {
            if (piece.id > 0 && std::find(list.begin(), list.end(), piece) == list.end()) list.push_back(piece);
        };

        const auto index = streams.DeployableIndex().View();
        const auto entries = streams.Deployables().View();
        // Meshes are in the pieces' own frames, which come with any change of deployables or pets.
        const auto pieces = streams.Pieces().View();
        const auto piecesNow = PieceFrameAt(pieces, clock), piecesAfter = PieceFrameAfter(pieces, piecesNow);
        const auto listOf = [&](const ListIndexRecord* list) -> std::span<const DeployableRecord> {
            if (!list || list->offset > entries.size() || list->count > entries.size() - list->offset) return {};
            return entries.subspan(list->offset, list->count);
        };

        const auto poseIn = [](std::span<const PieceRecord> frame, std::int32_t id) -> const PieceRecord* {
            const auto found = std::find_if(frame.begin(), frame.end(), [id](const PieceRecord& piece) { return piece.kind == static_cast<std::uint8_t>(PieceKind::Deployable) && piece.id == id; });
            return found == frame.end() ? nullptr : std::to_address(found);
        };

        const auto hasMesh = [](const PieceRecord* pose) { return pose && pose->flags & PieceMeshRead && pose->mesh.scale > 0; };
        const auto findIn = [](std::span<const DeployableRecord> list, std::int32_t id) -> const DeployableRecord* {
            const auto found = std::find_if(list.begin(), list.end(), [id](const DeployableRecord& entry) { return entry.id == id; });
            return found == list.end() ? nullptr : std::to_address(found);
        };

        const auto distance = [](const MeshPlace& a, const MeshPlace& b) { return std::hypot(b.x - a.x, b.y - a.y, b.z - a.z); };
        const auto frameBefore = [&](std::span<const PieceRecord> frame) { return frame.empty() ? frame : PieceFrameAt(pieces, std::nextafter(frame.front().at, -FLT_MAX)); };
        // The frame from this one on that first holds the deployable's mesh. The first use of an ability can leave several frames
        // without one, as the game makes its mesh after the actor; later uses rarely do. Itself when it has one, or none is soon.
        const auto meshedFrom = [&](const PieceRecord* pose) {
            constexpr float LookAhead = 2;
            if (!pose || hasMesh(pose)) return pose;
            auto shown = PieceFrameAt(pieces, pose->at);
            for (const PieceRecord* later = pose; later && later->at - pose->at <= LookAhead; later = poseIn(shown, pose->id)) {
                if (hasMesh(later)) return later;
                shown = PieceFrameAfter(pieces, shown);
            }
            return pose;
        };

        // The first frame after a moment that holds the deployable, as meshedFrom gives it: the deployables' list can name one
        // up to a second before the pieces hold it, as Azaan's walls. None when none comes soon.
        const auto firstPoseAfter = [&](std::int32_t id, float from) -> const PieceRecord* {
            constexpr float LookAhead = 2;
            for (auto shown = PieceFrameAfter(pieces, PieceFrameAt(pieces, from)); !shown.empty() && shown.front().at - from <= LookAhead; shown = PieceFrameAfter(pieces, shown))
                if (const PieceRecord* found = poseIn(shown, id)) return meshedFrom(found);
            return nullptr;
        };

        // Where a frame has the deployable: its mesh, or without one its actor.
        const auto placeOf = [&](const PieceRecord& pose, float scale) { return hasMesh(&pose) ? pose.mesh : MeshPlace{pose.x, pose.y, pose.z, scale, pose.yaw, pose.pitch, 0, 0}; };
        // How far a deployable that falls since it was made comes down from one moment to another (AActor::physFalling).
        const auto fallOf = [](const PieceRecord& piece, float from, float to) {
            constexpr float HalfGravity = 750;
            return HalfGravity * (to - from) * (to + from - 2 * piece.bornAt);
        };

        // Whether a deployable goes on falling after a frame, and hasn't landed and rolls downhill: it fell all the way from the
        // frame before, or, in its first, it comes down further to the next than from there on.
        const auto fallsOn = [&](const PieceRecord& pose, const PieceRecord& after) {
            constexpr float LeastDrop = 15, FallsWithin = 2, MostOfFall = 0.8f;
            const auto drop = [](const PieceRecord& from, const PieceRecord& to) { return from.mesh.z - to.mesh.z; };
            const auto allTheWay = [&](const PieceRecord& from, const PieceRecord& to) { return drop(from, to) > MostOfFall * fallOf(from, from.at, to.at); };
            if (pose.at - pose.bornAt > FallsWithin || drop(pose, after) < LeastDrop) return false;
            if (const PieceRecord* before = poseIn(frameBefore(PieceFrameAt(pieces, pose.at)), pose.id); hasMesh(before)) return allTheWay(*before, pose);
            const PieceRecord* later = poseIn(PieceFrameAfter(pieces, PieceFrameAt(pieces, after.at)), pose.id);
            return !hasMesh(later) || allTheWay(pose, after) || drop(pose, after) - drop(after, *later) >= LeastDrop;
        };

        // Where one that falls is, until it lies as deep as in the later frame. Before its first frame it is where that fall and
        // its way across came from.
        const auto fallingBetween = [&](const PieceRecord& pose, const PieceRecord& after, float at) {
            const float moment = (std::max)(at, pose.bornAt), share = (moment - pose.at) / (after.at - pose.at);
            MeshPlace place = pose.mesh;
            place.x += (after.mesh.x - pose.mesh.x) * share;
            place.y += (after.mesh.y - pose.mesh.y) * share;
            place.z = (std::max)(after.mesh.z, pose.mesh.z - fallOf(pose, pose.at, moment));
            return place;
        };

        // Moving between a moment's frame of meshes and the next, when they are one stretch. A deployable standing still turns
        // only as it settles after being made, and its first frames may hold no mesh yet: either way it takes the first settled
        // turn at once, so it never turns into place from a default.
        const auto place = [&](const DeployableRecord& entry, float at, const ChampionAssets::PieceLook* look) {
            constexpr float StillWithin = 2;
            const PieceRecord* pose = poseIn(PieceFrameAt(pieces, at), entry.id);
            if (!hasMesh(pose)) {
                const PieceRecord* meshed = pose ? meshedFrom(pose) : firstPoseAfter(entry.id, at);
                if (!hasMesh(meshed)) return MeshPlace{entry.x, entry.y, entry.z, look ? look->scale : 1.0f, meshed ? meshed->yaw : std::int16_t{0}, meshed ? meshed->pitch : std::int16_t{0}, 0, 0};
                pose = meshed;
            }
            const PieceRecord* after = poseIn(PieceFrameAfter(pieces, PieceFrameAt(pieces, pose->at)), entry.id);
            if (!hasMesh(after) || after->at - pose->at > LongestStep) return pose->mesh;
            if (look && look->falls && fallsOn(*pose, *after)) return fallingBetween(*pose, *after, at);
            MeshPlace between = PlaceBetween(pose->mesh, after->mesh, std::clamp((at - pose->at) / (std::max)(0.01f, after->at - pose->at), 0.0f, 1.0f));
            if (distance(pose->mesh, after->mesh) < StillWithin) {
                between.yaw = after->mesh.yaw;
                between.pitch = after->mesh.pitch;
                between.roll = after->mesh.roll;
            }
            return between;
        };

        constexpr double Radians = 0.017453292519943295;

        // Where a frame has a deployable in its owner's own frame, as the view draws them facing: ahead, to the left, up, and
        // its turn from theirs.
        struct Beside {
            Position at;
            float yaw = 0;
        };

        // A deployable its owner carries: a shield they hold up, or one recorded beside them and moving with them from one frame
        // to the other. It keeps its place beside the body the view draws and turns with it, instead of crossing its own
        // half-second frames, and goes when the use of the ability that made it ends.
        struct Carry {
            const FightPose::Track* track = nullptr;
            bool watched = false;
            const ChampionAssets::PieceLook* held = nullptr; // A shield, which stands where the game's data says.
            MeshPlace first;                                 // Where the first frame of any other has it.
            Beside beside;
            float began = -FLT_MAX;
            float ends = FLT_MAX;
        };

        const auto placeBeside = [](const FightWalker& body, const Position& beside) {
            const double turn = body.yaw * Radians;
            return Position{body.at.x + beside.x * std::cos(turn) - beside.y * std::sin(turn), body.at.y + beside.x * std::sin(turn) + beside.y * std::cos(turn), body.at.z + beside.z};
        };

        struct HeldPlace {
            MeshPlace mesh;
            Effects::Stand actor;
        };

        const auto heldBefore = [&](const FightWalker& body, const ChampionAssets::PieceLook& look) -> HeldPlace {
            constexpr float UnitsPerTableUnit = 16;
            const ChampionAssets::PieceLook::Held& held = *look.held;
            float ahead = held.ahead, up = held.up, pitch = 0;
            if (held.aheadByPitch && held.upByPitch) {
                pitch = (std::max)(body.pitch, held.leastPitch);
                ahead = held.aheadByPitch->At(pitch) * UnitsPerTableUnit;
                up = held.upByPitch->At(pitch) * UnitsPerTableUnit;
            }
            const Position mesh = placeBeside(body, {ahead + held.mesh[0], held.mesh[1], up + held.mesh[2]});
            const auto whole = [](float degrees) { return static_cast<std::int16_t>(std::lround(std::remainder(degrees, 360.0f))); };
            return {{static_cast<float>(mesh.x), static_cast<float>(mesh.y), static_cast<float>(mesh.z), look.scale, whole(body.yaw), whole(pitch), 0, 0}, Turned(EffectVector(placeBeside(body, {ahead, 0, up})), body.yaw, pitch, 0)};
        };

        // None while the recording has no place of its owner's.
        const auto carriedTo = [&](const Carry& carry, float at) -> std::optional<MeshPlace> {
            const auto body = ShownBodyAt(*carry.track, at, carry.watched);
            if (!body) return std::nullopt;
            if (carry.held) return heldBefore(*body, *carry.held).mesh;
            const Position place = placeBeside(*body, carry.beside.at);
            MeshPlace there = carry.first;
            there.x = static_cast<float>(place.x);
            there.y = static_cast<float>(place.y);
            there.z = static_cast<float>(place.z);
            there.yaw = static_cast<std::int16_t>(std::lround(std::remainder(body->yaw + carry.beside.yaw, 360.0f)));
            return there;
        };

        // A shield its owner holds up, by the first list to name it. It is up for as long as they use the device that raises it,
        // whatever frames there are of it: one in four of Fernando's never reaches this client as an actor, and others do
        // seconds late.
        const auto heldUp = [&](const DeployableRecord& entry, const ChampionAssets::PieceLook& look, float listed) -> std::optional<Carry> {
            constexpr float SameRead = 0.05f;
            const Player* owner = ownerOf(entry.owner);
            const auto track = owner ? tracks.find(owner->id) : tracks.end();
            if (track == tracks.end()) return std::nullopt;
            Carry carry{.track = &track->second, .watched = owner->id == picture.watching, .held = &look, .began = listed};
            const auto doings = DoingsOf(s, owner->id);
            for (std::size_t ability = 0; ability < doings.abilities.size(); ++ability) {
                const AbilityRecord* last = LastAt(doings.abilities[ability], listed + SameRead);
                if (!last || std::ranges::find(look.held->devices, last->device) == look.held->devices.end()) continue;
                const auto use = FightPose::LatestUse(doings, ability, listed + SameRead);
                if (!use || use->end <= listed - LongestStep) continue;
                carry.began = use->start;
                carry.ends = use->end;
            }
            return carry;
        };

        const auto besideOwner = [&](const FightPose::Track& track, const PieceRecord& frame, float scale) -> std::optional<Beside> {
            const auto body = FacingBodyAt(track, frame.at);
            if (!body) return std::nullopt;
            const MeshPlace mesh = placeOf(frame, scale);
            const double dx = mesh.x - body->at.x, dy = mesh.y - body->at.y, turn = body->yaw * Radians;
            return Beside{{dx * std::cos(turn) + dy * std::sin(turn), dy * std::cos(turn) - dx * std::sin(turn), mesh.z - body->at.z}, std::remainder(static_cast<float>(mesh.yaw) - body->yaw, 360.0f)};
        };

        // Each frame reads a carried one off by however far the recorded body is from where the owner stood as the frame was
        // read, most while they move or turn: the middle of its first frames stands for all of them.
        const auto steadyBeside = [&](const FightPose::Track& track, const PieceRecord& first, float scale) -> std::optional<Beside> {
            constexpr int Frames = 7;
            std::array<Beside, Frames> read{};
            int count = 0;
            auto shown = PieceFrameAt(pieces, first.at);
            for (int looked = 0; looked < Frames && !shown.empty(); ++looked, shown = PieceFrameAfter(pieces, shown)) {
                const PieceRecord* frame = poseIn(shown, first.id);
                if (!frame) break;
                if (hasMesh(frame) != hasMesh(&first)) continue;
                if (const auto beside = besideOwner(track, *frame, scale)) read[static_cast<std::size_t>(count++)] = *beside;
            }
            if (!count) return std::nullopt;
            const auto middle = [&](auto valueOf) {
                std::array<double, Frames> values{};
                for (int i = 0; i < count; ++i)
                    values[static_cast<std::size_t>(i)] = valueOf(read[static_cast<std::size_t>(i)]);
                std::nth_element(values.begin(), values.begin() + count / 2, values.begin() + count);
                return values[static_cast<std::size_t>(count / 2)];
            };
            const float firstYaw = read[0].yaw;
            const Position at{middle([](const Beside& b) { return b.at.x; }), middle([](const Beside& b) { return b.at.y; }), middle([](const Beside& b) { return b.at.z; })};
            return Beside{at, firstYaw + static_cast<float>(middle([firstYaw](const Beside& b) { return std::remainder(b.yaw - firstYaw, 360.0f); }))};
        };

        // Judged from its first frame with a mesh, or from its actor while it has none, so a first use is carried from the start.
        const auto carried = [&](const DeployableRecord& entry, const PieceRecord* first, const ChampionAssets::PieceLook* look) -> std::optional<Carry> {
            constexpr float CarriedWithin = 300, CarriedDrift = 30, MovedAtLeast = 8, TurnedAtLeast = 3, MadeAfterStart = 0.3f, LongerThanCast = 0.1f;
            const Player* owner = ownerOf(entry.owner);
            const auto track = owner ? tracks.find(owner->id) : tracks.end();
            const PieceRecord* pose = meshedFrom(first);
            if (!pose || track == tracks.end()) return std::nullopt;
            const float scale = look ? look->scale : 1.0f;
            const auto then = besideOwner(track->second, *pose, scale);
            if (!then || std::hypot(then->at.x, then->at.y, then->at.z) > CarriedWithin) return std::nullopt;
            const MeshPlace placed = placeOf(*pose, scale);
            // The frame after, or before when it is the last, to tell carried from standing.
            const auto shown = PieceFrameAt(pieces, pose->at);
            const PieceRecord* other = poseIn(PieceFrameAfter(pieces, shown), pose->id);
            if (!other) other = poseIn(frameBefore(shown), pose->id);
            if (!other || hasMesh(other) != hasMesh(pose)) return std::nullopt;
            const MeshPlace otherMesh = placeOf(*other, scale);
            const bool moved = distance(placed, otherMesh) >= MovedAtLeast || std::abs(std::remainder(static_cast<float>(otherMesh.yaw - placed.yaw), 360.0f)) >= TurnedAtLeast;
            const auto otherBeside = moved ? besideOwner(track->second, *other, scale) : std::nullopt;
            if (!otherBeside || std::hypot(otherBeside->at.x - then->at.x, otherBeside->at.y - then->at.y, otherBeside->at.z - then->at.z) >= CarriedDrift) return std::nullopt;
            Carry carry{.track = &track->second, .watched = owner->id == picture.watching, .first = placed, .beside = steadyBeside(track->second, *pose, scale).value_or(*then)};
            // The newest use that was going on when it was made. An instant cast that made it says nothing about its end.
            const auto doings = DoingsOf(s, owner->id);
            float started = -FLT_MAX;
            for (std::size_t ability = 0; ability < doings.abilities.size(); ++ability) {
                const auto use = FightPose::LatestUse(doings, ability, pose->bornAt + MadeAfterStart);
                if (!use || use->end <= pose->bornAt + LongerThanCast || use->start <= started) continue;
                started = use->start;
                carry.ends = use->end;
            }
            return carry;
        };

        // The actor's place and turn, which its effects hang from, carried along with its mesh between frames. Without a mesh
        // they are the actor's already. Ash's Siege Shield turns its mesh a quarter from the actor, which faces the way the
        // shield drives.
        const auto actorOf = [&](const PieceRecord* pose, const MeshPlace& at) {
            constexpr int Steep = 80; // Pointing straight up or down, the two have no yaw to compare.
            const PieceRecord* meshed = meshedFrom(pose);
            if (!hasMesh(meshed) || std::abs(at.pitch) > Steep) return Turned({at.x, at.y, at.z}, at.yaw, at.pitch, at.roll);
            const MeshPlace& mesh = meshed->mesh;
            const double turn = (at.yaw - mesh.yaw) * Radians, x = meshed->x - mesh.x, y = meshed->y - mesh.y;
            const Effects::Vec3 there{static_cast<float>(at.x + x * std::cos(turn) - y * std::sin(turn)), static_cast<float>(at.y + x * std::sin(turn) + y * std::cos(turn)), at.z + meshed->z - mesh.z};
            return Turned(there, at.yaw + meshed->yaw - mesh.yaw, at.pitch, at.roll);
        };

        // One deployable from its birth to its end, as the lists and frames tell them together.
        struct Life {
            const DeployableRecord* entry = nullptr; // In the last list that has it standing, if one has.
            std::shared_ptr<const ChampionAssets::PieceLook> look;
            const PieceRecord* pose = nullptr; // Null where no frame near has it.
            float born = 0;
            float deployed = 0;
            float ends = FLT_MAX;
            bool killed = false; // It was brought down, rather than its time being up or its owner putting it away.
            MeshPlace at{};      // Now, or where it ended.
            Effects::Stand actor;
            std::optional<Carry> carry;
        };

        const auto placeAt = [&](const Life& life, float at) {
            const auto there = life.carry ? carriedTo(*life.carry, at) : std::nullopt;
            return there ? *there : place(*life.entry, at, life.look.get());
        };

        constexpr float ListedWithin = 2;
        const ListIndexRecord* const listEnd = index.data() + index.size();

        // What brought a deployable's end about (TgDeployable.DestroyIt): the first list to have it ended still holds its last
        // health. One that a list just leaves out was brought down if it had little left, or as little as its last blow took.
        const auto broughtDown = [&](const ListIndexRecord& last, const DeployableRecord& entry, const DeployableRecord* ended, bool timeUp) {
            constexpr float LittleLeft = 0.2f;
            if (!entry.maxHealth) return true;
            if (ended) return ended->health == 0;
            if (timeUp) return false;
            const bool justBefore = &last != index.data() && last.at - (&last - 1)->at <= LongestStep;
            const DeployableRecord* before = justBefore ? findIn(listOf(&last - 1), entry.id) : nullptr;
            const int blow = before ? before->health - entry.health : 0;
            return entry.health <= (std::max)(entry.maxHealth * LittleLeft, static_cast<float>(blow));
        };

        const auto isDestroyed = [](const DeployableRecord* entry) { return entry && entry->flags & DeployableDestroyed; };

        // Whether what a player held up until `ends` was taken from them, shot down or by their death, and not let go. The lists
        // up to that moment say so, from whichever of them it is asked.
        const auto takenAway = [&](const ListIndexRecord* list, const DeployableRecord* entry, float ends) {
            constexpr float DiesWithin = 0.1f;
            if (Playback::DeadAt(streams.Of(entry->owner).state.View(), ends + DiesWithin)) return true;
            const DeployableRecord* after = nullptr;
            for (const ListIndexRecord* next = list + 1; next < listEnd; ++next) {
                after = findIn(listOf(next), entry->id);
                if (!after || isDestroyed(after) || next->at > ends) break;
                list = next;
                entry = after;
            }
            return broughtDown(*list, *entry, isDestroyed(after) ? after : nullptr, false);
        };

        // None before it was made, and of a bomb its owner has set off: its burst comes from their press.
        const auto lifeOf = [&](const ListIndexRecord& named, const DeployableRecord& listed) -> std::optional<Life> {
            Life life;
            life.look = ChampionAssets::ReadDeployable(WornDeployable(listed.type, ownerOf(listed.owner)));
            const ChampionAssets::PieceLook* look = life.look.get();
            // The lists still hold a bomb for up to a second after that.
            if (look && look->setOffBySlot && ShotFlight::SetOffAt(streams, named, listed, look->setOffBySlot, clock)) return std::nullopt;

            const ListIndexRecord* last = &named;
            life.entry = &listed;
            while (isDestroyed(life.entry) && last != index.data()) {
                const DeployableRecord* before = findIn(listOf(last - 1), listed.id);
                if (!before) break;
                --last;
                life.entry = before;
            }
            const DeployableRecord& entry = *life.entry;
            // A list comes only when something in it changes, so the last one that has it standing holds until the next.
            const bool stood = !isDestroyed(life.entry);
            const ListIndexRecord* const next = stood ? last + 1 : last;
            const DeployableRecord* const after = next < listEnd ? findIn(listOf(next), listed.id) : nullptr;
            const float gone = next < listEnd && (!after || isDestroyed(after)) ? next->at : FLT_MAX;
            const float seen = gone <= clock ? std::nextafter(gone, -FLT_MAX) : clock;

            const bool held = look && look->held;
            const auto firstListed = [&] {
                const ListIndexRecord* first = last;
                while (first != index.data() && (held || clock - first->at < EffectSettled) && findIn(listOf(first - 1), listed.id))
                    --first;
                return first->at;
            };

            life.pose = poseIn(PieceFrameAt(pieces, seen), listed.id);
            if (!life.pose) life.pose = firstPoseAfter(listed.id, seen);
            std::optional<Carry> carry;
            if (held) {
                const float since = firstListed();
                carry = heldUp(entry, *look, since);
                // Its actor tells to the frame when it was made, unless it reached this client late.
                life.born = life.pose && life.pose->bornAt <= since ? life.pose->bornAt : carry ? carry->began : since;
                if (life.born > clock) return std::nullopt;
            } else if (life.pose && life.pose->bornAt <= clock) {
                carry = carried(entry, life.pose, look);
                life.born = life.pose->bornAt;
            } else if (life.pose || named.at > clock) {
                return std::nullopt;
            } else {
                life.born = firstListed();
            }

            // The first lists to name it may hold no deploy time yet.
            int deployCentis = entry.deployCentis;
            for (const ListIndexRecord* later = next; !deployCentis && later < listEnd && later->at <= life.born + ListedWithin; ++later) {
                const DeployableRecord* then = findIn(listOf(later), listed.id);
                if (!then) break;
                deployCentis = then->deployCentis;
            }
            life.deployed = life.born + (deployCentis || !look ? deployCentis / 100.0f : look->shellFalls);

            const bool timeUp = entry.endsAt > 0 && entry.endsAt <= gone + EndsBeforeFrame;
            // A match server has a frame of every change, so there it ends with that one.
            life.ends = timeUp ? entry.endsAt : (std::max)(stood ? last->at : life.born, s.byServer ? gone : gone - EndsBeforeFrame);
            // Fernando's own game puts his shield away as he lets go of it. One that is taken away waits for the server's word, as
            // any other one does.
            if (carry && look && look->effectOnShape)
                if (const auto lead = static_cast<float>(ActionsLead(s, ownerOf(entry.owner)->id)); lead > 0 && !takenAway(last, &entry, carry->ends)) carry->ends -= lead;
            if (carry) life.ends = (std::min)(life.ends, carry->ends);
            life.killed = broughtDown(*last, entry, isDestroyed(after) ? after : nullptr, timeUp || (carry && life.ends == carry->ends));

            life.carry = carry;
            const float shownAt = (std::min)({clock, life.ends, seen});
            life.at = placeAt(life, shownAt);
            const auto holder = carry && carry->held ? ShownBodyAt(*carry->track, shownAt, carry->watched) : std::nullopt;
            life.actor = holder ? heldBefore(*holder, *look).actor : actorOf(life.pose, life.at);
            return life;
        };

        const auto overItsArea = [&](const std::vector<Effects::Placed>& systems, const ChampionAssets::PieceLook& look, std::uint8_t ownerSlot) { return ownerSlot < ids.size() ? OverItsArea(systems, look, streams.Of(ownerSlot)) : systems; };

        // A wall's two pillars in its owner's skin, with their effects, once read.
        const auto wallPillars = [&](const ChampionAssets::PieceLook& look, std::uint8_t ownerSlot) -> std::optional<WallPillars> {
            const Player* owner = ownerOf(ownerSlot);
            const int skin = owner ? owner->skin : 0;
            WallPillars pillars{ChampionAssets::ReadWallPillar(look.wallMiddle, skin), ChampionAssets::ReadWallPillar(look.wallEnd, skin)};
            if (mayLoad) {
                if (!pillars.middle) ChampionAssets::RequestWallPillar(look.wallMiddle, skin, GameFiles::Priority::Urgent);
                if (!pillars.end) ChampionAssets::RequestWallPillar(look.wallEnd, skin, GameFiles::Priority::Urgent);
            }
            if (!pillars.middle || !pillars.end) return std::nullopt;
            if (mayLoad)
                for (const auto* pillar : {pillars.middle.get(), pillars.end.get()}) {
                    for (const auto* systems : {&pillar->deploying, &pillar->rising, &pillar->standing})
                        Effects::Request(*systems);
                    Effects::Request(pillar->broken);
                    Effects::Request(pillar->expired);
                }
            return pillars;
        };

        // Inara's Impasse: no pillar until it has deployed, then each raised out of the ground from a hundredth of its height
        // (TgDeploy_GeometryBarrierTank.TickSpecial, TgPawn_BarrierTank.m_fInitialWallScaleZ), with its effects as the game
        // turns them on. As a wall goes each pillar crumbles: in the broken effect when brought down, else in the one for a wall
        // whose time ran out or that its owner put away.
        const auto addWall = [&](const Life& life, int team, ImU32 color) {
            constexpr float RisesFrom = 0.01f;
            const DeployableRecord& entry = *life.entry;
            const auto pillars = wallPillars(*life.look, entry.owner);
            if (!pillars) return;
            const Wall wall = WallOf(meshedFrom(life.pose), life.at);
            const float up = clock - life.deployed;
            const float tall = life.look->wallRiseSeconds > 0 ? std::clamp(up / life.look->wallRiseSeconds, RisesFrom, 1.0f) : 1.0f;
            const auto relation = relationOf(team, entry.owner);
            for (int i = 0; i < wall.count; ++i) {
                const WallPillarPlace& place = wall.pillars[static_cast<std::size_t>(i)];
                const ChampionAssets::WallPillar& pillar = pillars->Of(place);
                const Position where = PillarAt(wall, place);
                const Effects::Stand stand{EffectVector(where), PillarEffectsAhead};
                const auto seed = static_cast<std::uint32_t>(entry.id) * 2654435761u ^ static_cast<std::uint32_t>(place.along + 2) * 0x9e3779b9u;
                if (clock >= life.ends) {
                    AddEffects(life.killed ? pillar.broken : pillar.expired, stand, clock - life.ends, Effects::PlaysOut, 1, seed ^ 0x5bd1e995u, relation, picture.effects);
                    continue;
                }
                if (up < 0) {
                    AddEffects(pillar.deploying, stand, clock - life.born, life.deployed - life.born, 1, seed, relation, picture.effects);
                    continue;
                }
                const float yaw = wall.yaw + (place.turned ? 180.0f : 0.0f);
                if (pillar.mesh) picture.pieces.push_back({pillar.mesh, nullptr, where, yaw, 0, 0, pillar.scale, color, HealthShare(entry), std::nullopt, tall});
                AddEffects(pillar.standing, stand, up, UntilItGoes, 1, seed ^ 0x3c6ef372u, relation, picture.effects);
                if (up < EffectsPlayOutWithin) AddEffects(pillar.rising, stand, up, Effects::PlaysOut, 1, seed ^ 0xa54ff53au, relation, picture.effects);
            }
        };

        // A creature of an effect's material, as Mal'Damba's serpent: its own model playing its arrival, its loop and its end, in
        // the version of its material this viewer sees. One with no such material is posed the same way in its own, in place
        // of its mesh at rest, as Grohk's totem: true for that one, once its model is read.
        const auto addPosed = [&](const Life& life, int team, ImU32 color, const std::optional<FightView::Outline>& outline) {
            const ChampionAssets::PieceLook& look = *life.look;
            if (!look.animated) return false;
            const auto model = ChampionAssets::AssemblyLook(look.animated);
            const auto loaded = ChampionAssets::Read(model);
            if (loaded.status == ChampionAssets::Status::Loading) notLoaded.push_back(model);
            if (!loaded.model) return false;

            const auto& clips = *loaded.model->clips;
            const int outro = clips.Find(look.outro);
            const bool goes = outro >= 0 && clock >= life.ends;
            ChampionModel::Pose played = goes ? IntroThenLoop(clips, outro, -1, clock - life.ends) : IntroThenLoop(clips, clips.Find(look.intro), clips.Find(look.loop), clock - life.born);
            if (look.intro.empty() && look.loop.empty()) played.Add({-1, 0});
            if (!played.count) return false;

            // Its mesh's origin is its feet. A model faces a quarter turn round from its mesh, as a pawn's does.
            constexpr float MeshToModel = 90;
            const MeshPlace& at = life.at;
            FightView::Actor actor{{at.x, at.y, at.z + loaded.model->Feet()}, static_cast<float>(at.yaw) + MeshToModel, 0, color, model, played, outline, false};
            actor.meshPitch = at.pitch;
            actor.meshRoll = at.roll;
            // Dredge's ultimate looks at whoever watches in place of its tree's own target (TgDeploy_DredgeUlt.GetLookAtTarget).
            if (const auto& faces = loaded.model->faces; faces && look.name != "TgDeploy_DredgeUlt") {
                constexpr double DegreesPerRadian = 180 / std::numbers::pi;
                const double x = (*faces)[0] - at.x, y = (*faces)[1] - at.y, z = (*faces)[2] - at.z;
                actor.yaw = static_cast<float>(std::atan2(y, x) * DegreesPerRadian) + MeshToModel;
                actor.meshPitch = static_cast<float>(std::atan2(z, std::hypot(x, y)) * DegreesPerRadian);
                actor.meshRoll = 0;
            }

            if (const std::string& material = look.overlay.For(relationOf(team, life.entry->owner)); !material.empty()) {
                if (mayLoad) ChampionAssets::RequestOverlay(material);
                const auto overlay = ChampionAssets::ReadOverlay(material);
                const bool drawable = overlay.look && !overlay.look->materials.empty() && overlay.look->materials[0].pixelShader >= 0;
                actor.overlay = {drawable ? overlay.look : nullptr, overlay.known ? overlay.glow : std::array<float, 3>{}, static_cast<float>(clock), clock - life.born};
            }
            FightPose::AddClipSettings(loaded.model->clipSettings, played, actor.settings.body, actor.settings.weapon, &actor.overlay.settings);
            // Its effect material, not the mesh's own solid one, is all the game shows of it.
            const bool inItsOwn = !look.overlay.Any();
            if (inItsOwn || actor.overlay.Any()) posed.push_back(std::move(actor));
            return inItsOwn;
        };

        // Since when the other one of a pair its owner set down is there too, FLT_MAX while it isn't.
        const auto connectedAt = [&](const Life& life) {
            const auto now = listOf(LastAt(index, clock));
            const auto other = std::ranges::find_if(now, [&entry = *life.entry](const DeployableRecord& each) { return each.type == entry.type && each.owner == entry.owner && each.id != entry.id && !(each.flags & DeployableDestroyed); });
            if (other == now.end()) return FLT_MAX;
            const PieceRecord* pose = poseIn(piecesNow, other->id);
            return pose ? (std::max)(life.born, pose->bornAt) : life.born;
        };

        // Since when it has had less than half its health, FLT_MAX while it has more.
        const auto hurtSince = [&](const Life& life) {
            const auto isHurt = [&](const ListIndexRecord* list) {
                const DeployableRecord* then = findIn(listOf(list), life.entry->id);
                return then && then->health * 2 < then->maxHealth;
            };
            const ListIndexRecord* since = LastAt(index, clock);
            if (!since || !isHurt(since)) return FLT_MAX;
            while (since != index.data() && isHurt(since - 1))
                --since;
            return since->at;
        };

        // When it first fires, FLT_MAX for never. A mine's hits are recorded as coming from where it lies, and a trap that goes
        // off is gone with whoever ran into it still beside it.
        const auto firstShotOf = [&](const Life& life) {
            constexpr double SamePlace = 5;
            const ChampionAssets::PieceLook& look = *life.look;
            if (look.firesOnHit) {
                const auto hits = Window(streams.Combat().View(), life.born, (std::min)(clock, life.ends + ListedWithin));
                const auto first = std::ranges::find_if(hits, [&lies = *life.entry](const CombatRecord& hit) { return hit.code == static_cast<std::uint8_t>(EventCode::DamageReceived) && std::hypot(hit.x - lies.x, hit.y - lies.y, hit.z - lies.z) < SamePlace; });
                return first == hits.end() ? FLT_MAX : first->at;
            }
            if (look.trapReach > 0) {
                const int team = teamOf(life.entry->owner, life.entry->team);
                const bool ranInto = clock >= life.ends && !life.killed && std::ranges::any_of(tracks, [&](const auto& each) {
                                         const Player* player = PlayerById(s, each.first);
                                         const auto body = player && player->team != team && !DeadByLives(*player, life.ends) ? BodyAt(each.second, life.ends) : std::nullopt;
                                         return body && std::hypot(body->at.x - life.at.x, body->at.y - life.at.y, body->at.z - life.at.z) < look.trapReach;
                                     });
                return ranInto ? life.ends : FLT_MAX;
            }
            return life.deployed + look.firstFire;
        };

        // Which way the shape of a shield faces under the place where a shot from `from` hit it (the collision's HitNormal).
        // Straight at the shot where no face of the shape is under it.
        const auto faceAt = [](const ChampionAssets::PieceMesh& shape, const MeshPlace& at, const Math::Vec3& hit, const Math::Vec3& from) {
            const Effects::Stand axes = Turned({}, at.yaw, at.pitch, at.roll);
            const Math::Vec3 ahead{axes.forward.x, axes.forward.y, axes.forward.z}, up{axes.up.x, axes.up.y, axes.up.z}, side = Math::Cross(up, ahead);
            const auto inShape = [&](const Math::Vec3& way) { return Math::Vec3{Math::Dot(way, ahead), Math::Dot(way, up), Math::Dot(way, side)}; };
            const Math::Vec3 place = inShape(hit - Math::Vec3{at.x, at.y, at.z}) * static_cast<float>(1 / (at.scale * UnitsPerMetre));
            const Math::Vec3 back = Math::Normalized(inShape(from - hit));
            const auto corner = [&shape](std::size_t index) {
                const float* position = shape.vertices[shape.indices[index]].position;
                return Math::Vec3{position[0], position[1], position[2]};
            };

            Math::Vec3 facing = back;
            float nearest = FLT_MAX;
            for (std::size_t i = 0; i + 2 < shape.indices.size(); i += 3) {
                const Math::Vec3 a = corner(i), b = corner(i + 1), c = corner(i + 2);
                const Math::Vec3 normal = Math::Normalized(Math::Cross(b - a, c - a));
                const auto inside = [&](const Math::Vec3& one, const Math::Vec3& other) { return Math::Dot(Math::Cross(other - one, place - one), normal) >= 0; };
                const float away = std::abs(Math::Dot(place - a, normal));
                if (away >= nearest || !inside(a, b) || !inside(b, c) || !inside(c, a)) continue;
                nearest = away;
                facing = Math::Dot(normal, back) < 0 ? normal * -1 : normal;
            }
            const Math::Vec3 world = ahead * facing.x + up * facing.y + side * facing.z;
            return Effects::Vec3{world.x, world.y, world.z};
        };

        // The flashes where shots hit a shield (TgDeployable.PlayGenericTakeHit), with every shot recorded as stopped by one.
        const auto addStruck = [&](const Life& life, Effects::Relation relation) {
            constexpr float FlashesFor = 2, Beside = 1;
            const ChampionAssets::PieceLook& look = *life.look;
            if (look.struck.empty() || !look.barrier) return;
            if (mayLoad) Effects::Request(look.struck);
            const Player* owner = ownerOf(life.entry->owner);
            const auto holder = owner ? tracks.find(owner->id) : tracks.end();
            std::optional<Effects::Vec3> onHolder;
            const auto combat = streams.Combat().View();
            for (const CombatRecord& hit : Window(combat, (std::max)(clock - FlashesFor, life.born), (std::min)(clock, life.ends + EndsBeforeFrame))) {
                if (hit.target != NoStreamPlayer || !(hit.flags & CombatShieldHit) || !HitCode(hit)) continue;
                const MeshPlace at = placeAt(life, hit.at);
                const auto &low = look.barrier->low, &high = look.barrier->high;
                const double reach = std::hypot(high[0] - low[0], high[1] - low[1], high[2] - low[2]) / 2 * at.scale + Beside;
                if (std::hypot(hit.x - at.x, hit.y - at.y, hit.z - at.z) > reach * UnitsPerMetre) continue;
                const Player* shooter = ownerOf(hit.source);
                const auto track = shooter ? tracks.find(shooter->id) : tracks.end();
                const auto body = track != tracks.end() ? BodyAt(track->second, hit.at) : std::nullopt;
                const Math::Vec3 place{hit.x, hit.y, hit.z};
                const Math::Vec3 from = body ? Math::Vec3{static_cast<float>(body->at.x), static_cast<float>(body->at.y), static_cast<float>(body->at.z)} : place;
                const std::size_t before = picture.effects.size();
                AddEffects(look.struck, {{hit.x, hit.y, hit.z}, faceAt(*look.barrier, at, place, from)}, clock - hit.at, Effects::PlaysOut, 1, static_cast<std::uint32_t>(&hit - combat.data()) * 2654435761u, relation, picture.effects);
                // What Terminus's field takes in lights up on his hand (TgDeploy_AbsorptionField.GetParticleParams).
                if (holder == tracks.end()) continue;
                for (Effects::Placement& flash : std::span(picture.effects).subspan(before)) {
                    const auto loaded = Effects::Read(flash.system);
                    if (!loaded.system || !loaded.system->onActor || Effects::Over(*loaded.system, flash.age, flash.activeFor)) continue;
                    if (!onHolder) onHolder = PlaceOnBody(s, picture, *owner, holder->second, *loaded.system->onActor);
                    flash.target = *onHolder;
                }
            }
        };

        // The beam to whom it holds. The recording doesn't say whom that is, only who wears its device's statuses, and of those
        // from two mines only the first one's. A mine keeps the one it has for as long as it reaches them
        // (TgDeploy_OppressorMine.TickSpecial), so the longest held is its own.
        const auto addTether = [&](const Life& life, int team, Effects::Relation relation) {
            constexpr double UnitsPerTableUnit = 16;
            const ChampionAssets::PieceLook& look = *life.look;
            if (look.tether.empty() || clock < life.deployed || clock >= life.ends) return;
            if (mayLoad) Effects::Request(look.tether);
            const auto fromMine = [&look](const EffectRecord& status) { return std::ranges::find(look.tetherGroups, status.group) != look.tetherGroups.end(); };
            std::optional<Effects::Vec3> held;
            float since = FLT_MAX;
            for (const auto& [id, track] : tracks) {
                const int slot = SlotOfPlayer(s, id);
                const auto body = slot >= 0 && KnownPlayer(s, id).team != team ? BodyAt(track, clock) : std::nullopt;
                if (!body) continue;
                const Effects::Vec3 at = EffectVector(body->at);
                if (std::hypot(at.x - life.actor.at.x, at.y - life.actor.at.y, at.z - life.actor.at.z) > look.radius * UnitsPerTableUnit) continue;
                const PlayerStreams& on = streams.Of(static_cast<std::uint8_t>(slot));
                if (std::ranges::none_of(ListAt(on.effectIndex.View(), on.effects.View(), clock), fromMine)) continue;
                const float began = ListedSince(on.effectIndex.View(), on.effects.View(), clock, fromMine);
                if (began >= since) continue;
                since = began;
                held = at;
            }
            if (!held) return;
            const std::size_t before = picture.effects.size();
            AddEffects(look.tether, life.actor, clock - (std::max)(since, life.deployed), UntilItGoes, 1, static_cast<std::uint32_t>(life.entry->id) ^ 0x7137449u, relation, picture.effects);
            for (Effects::Placement& beam : std::span(picture.effects).subspan(before))
                beam.target = *held;
        };

        // Its effects by when the game turns each group on and off. Most hang on it and go at once with its actor, or as its
        // mesh is hidden: only marks with a time of their own stay on the map. What it leaves behind plays on where it stood.
        // True once those that hang on it now are read.
        const auto addEffects = [&](const Life& life, int team, bool actorShows, bool meshShows) {
            const DeployableRecord& entry = *life.entry;
            const ChampionAssets::PieceLook& look = *life.look;
            const auto relation = relationOf(team, entry.owner);
            const auto seed = static_cast<std::uint32_t>(entry.id);
            const bool onShape = look.effectOnShape && look.barrier;
            // A stamp's hang from a socket at the foot of its skinned mesh, the others' from the actor.
            const Effects::Stand origin = look.name == "TgDeploy_DeathStamp" ? Turned({life.at.x, life.at.y, life.at.z}, life.at.yaw, life.at.pitch, life.at.roll) : life.actor;
            Effects::Stand hung = origin;
            if (onShape) {
                constexpr int Up = 1;
                hung.at.z += (look.barrier->low[Up] + look.barrier->high[Up]) / 2 * life.at.scale * UnitsPerMetre;
            }

            const auto staysOnTheMap = [](const Effects::Placed& placed) {
                const auto loaded = Effects::Read(placed.system);
                return loaded.system && loaded.system->decal && loaded.system->decal->lifetime > 0 && !loaded.system->decal->attached;
            };

            bool read = true;
            const auto hang = [&](const std::vector<Effects::Placed>& group, float size, float from, float until, bool shows, std::uint32_t salt) {
                if (group.empty() || clock < from || until <= from || clock - until >= EffectsPlayOutWithin) return;
                auto systems = overItsArea(group, look, entry.owner);
                if (mayLoad) Effects::Request(systems);
                if (!shows) std::erase_if(systems, [&](const Effects::Placed& placed) { return !staysOnTheMap(placed); });
                if (systems.empty()) return;
                for (auto& system : systems)
                    system.scale *= size;
                // What comes with its end is never told.
                const float told = look.tellsHealth && from < life.ends ? HealthShare(entry) : 1;
                if (!AddEffects(systems, hung, clock - from, until == FLT_MAX ? UntilItGoes : until - from, told, seed ^ salt, relation, picture.effects)) read = false;
            };

            // The server spreads a pool and sends its size as often as it ticks (NetServerMaxTickRate).
            constexpr float ServerTicks = 27;
            const float sentAt = std::floor((std::min)(clock, life.ends) * ServerTicks) / ServerTicks;
            const float left = entry.lifespan > 0 ? std::clamp((entry.endsAt - sentAt) / entry.lifespan, 0.0f, 1.0f) : 1.0f;
            const float size = onShape ? life.at.scale : 1.0f;
            const auto taken = look.withTalent.talent && entry.owner < ids.size() ? HeldLoadouts(streams.Of(entry.owner).loadout.View()) : std::span<const LoadoutRecord>();
            const bool withTalent = !taken.empty() && taken.back().talent == look.withTalent.talent;
            const auto ofTalent = [withTalent](const std::vector<Effects::Placed>& with, const std::vector<Effects::Placed>& without) -> const std::vector<Effects::Placed>& { return withTalent && !with.empty() ? with : without; };
            // Octavia's strike comes by the server's count, Omen's beam by the actor's own timer.
            const float second = look.secondInstead ? life.deployed + look.secondAfter : (std::max)(life.born, entry.endsAt - entry.lifespan + look.secondAfter);
            hang(look.always, size, life.born, FLT_MAX, meshShows, 0);
            hang(ofTalent(look.withTalent.alive, look.alive), size, life.born, life.ends, meshShows, 0);
            hang(look.deploying, size, life.born, (std::min)(life.deployed, life.ends), meshShows, 0x3c6ef372u);
            hang(ofTalent(look.withTalent.deployed, look.deployed), size * std::lerp(look.lastSpread, look.firstSpread, left), life.deployed, look.secondInstead ? (std::min)(second, life.ends) : life.ends, meshShows, 0xbb67ae85u);
            hang(look.second, size, second, life.ends, meshShows, 0x1f83d9abu);
            hang(look.fading, size, life.ends, FLT_MAX, actorShows, 0x510e527fu);
            if (!look.paired.empty()) {
                const float connected = connectedAt(life);
                hang(look.alone, size, life.born, (std::min)(connected, life.ends), meshShows, 0x5be0cd19u);
                hang(look.paired, size, connected, life.ends, meshShows, 0xcbbb9d5du);
            }

            if (!look.hurt.empty()) hang(look.hurt, size, hurtSince(life), life.ends, meshShows, 0x243185beu);

            if (!look.spots.empty() && meshShows) {
                const auto burning = Window(streams.FireSpots().View(), life.born - ListedWithin, clock);
                std::array<std::vector<Effects::Placed>, MostFireHeat> fire;
                std::array<float, 256> until; // When each spot burns hotter, or the fire is out.
                until.fill(life.ends);
                for (const FireSpotRecord& spot : burning | std::views::reverse) {
                    if (spot.fire != entry.id || spot.heat < 1 || spot.heat > MostFireHeat) continue;
                    const float ends = std::exchange(until[spot.spot], spot.at);
                    if (clock - ends >= EffectsPlayOutWithin) continue;
                    auto& systems = fire[static_cast<std::size_t>(spot.heat - 1)];
                    if (systems.empty()) systems = FireOf(look.spots, spot.radius, spot.heat);
                    AddEffects(systems, Turned({spot.x, spot.y, spot.z}, spot.yaw, spot.pitch, spot.roll), clock - spot.at, ends == FLT_MAX ? UntilItGoes : ends - spot.at, 1, seed ^ spot.spot * 2654435761u, relation, picture.effects);
                }
            }

            const auto leave = [&](const std::vector<Effects::Placed>& group, float from, std::uint32_t salt) {
                if (group.empty() || clock < from) return;
                const auto systems = overItsArea(group, look, entry.owner);
                if (mayLoad) Effects::Request(systems);
                AddEffects(systems, origin, clock - from, Effects::PlaysOut, 1, seed ^ salt, relation, picture.effects);
            };

            leave(look.blast, life.deployed - look.blastLead, 0xa54ff53au);
            leave(ofTalent(look.withTalent.gone, look.gone), life.ends, 0x5bd1e995u);
            leave(life.killed ? look.killed : look.timedOut, life.ends, 0x9b05688cu);
            if (!look.fired.empty()) {
                const float first = firstShotOf(life);
                for (int shot = 0; shot < look.shots; ++shot) {
                    const float at = first + static_cast<float>(shot) * look.refire;
                    if (at > clock) break;
                    if (clock - at < EffectsPlayOutWithin) leave(look.fired, at, 0x629a292au ^ static_cast<std::uint32_t>(shot) * 0x9e3779b9u);
                }
            }
            addStruck(life, relation);
            addTether(life, team, relation);
            return read;
        };

        std::vector<std::int32_t> ownDrones;
        // Vivian's weapon hides her own Deflector Shield from her view (TgWeaponMeshActor_ChurchillInhand.
        // SetDeployablesHidden): her gun's own effect draws it there instead.
        int hidesOwnShield = -1;
        if (picture.watching && !picture.outsideEyes && !picture.watchedDead) {
            const Player& own = KnownPlayer(s, picture.watching);
            if (const auto seen = ChampionAssets::ReadHands({own.profile, own.skin, own.weaponSkin, own.champion}).hands) ownDrones = FightPose::OwnDrones(*seen, DoingsOf(s, own.id), clock);
            const auto pawn = std::find_if(std::begin(ChampionNames::kPawnChampions), std::end(ChampionNames::kPawnChampions), [&own](const auto& entry) { return entry.champion == own.champion; });
            if (pawn != std::end(ChampionNames::kPawnChampions) && std::string_view(pawn->pawnClass) == "TgPawn_Churchill") hidesOwnShield = SlotOfPlayer(s, own.id);
        }

        const auto hiddenFromOwner = [&](const Life& life) {
            if (std::find(ownDrones.begin(), ownDrones.end(), life.entry->id) != ownDrones.end()) return true;
            return static_cast<int>(life.entry->owner) == hidesOwnShield && life.look->name == "TgDeploy_ChurchillShield";
        };

        const auto draw = [&](const Life& life, int team) {
            const DeployableRecord& entry = *life.entry;
            const MeshPlace& at = life.at;
            const bool stands = clock < life.ends;
            const ImU32 color = TeamColorOf(s, team, viewersTeam);
            FightView::Piece piece{nullptr, nullptr, {at.x, at.y, at.z}, static_cast<float>(at.yaw), static_cast<float>(at.pitch), static_cast<float>(at.roll), at.scale, color};
            // A marker for one that isn't read yet or can't be.
            if (!life.look || life.look->Empty()) {
                if (stands) picture.pieces.push_back(std::move(piece));
                return;
            }

            const ChampionAssets::PieceLook& look = *life.look;
            // Dredge's mine is only marked until it has deployed (TgDeploy_ProxyMine.DeployComplete).
            if (!look.name.starts_with("TgDeploy_ProxyMine") || clock < life.deployed) {
                constexpr std::uint8_t Active = 1;
                WorldSign sign;
                sign.place = look.sign.onMesh ? Position{at.x, at.y, at.z} : Position{life.actor.at.x, life.actor.at.y, life.actor.at.z};
                sign.place.z += look.sign.raised;
                sign.whose = relationOf(team, entry.owner);
                sign.lit = entry.state == Active;
                sign.age = clock - life.born;
                sign.goneFor = stands ? -1 : clock - life.ends;
                sign.broughtDown = life.killed;
                if (look.shellFalls > 0) {
                    sign.shellLeft = std::clamp((life.deployed - clock) / (life.deployed - life.born), 0.0f, 1.0f);
                    sign.goneFor = clock < life.deployed ? -1 : clock - life.deployed;
                    sign.broughtDown = false;
                }
                addSign(look, Outlined::DeployableSign, entry.id, team, entry.health, entry.maxHealth, sign);
            }

            // UIHudCenter's tick (client rva 0x1521af0).
            constexpr int WarnsOpponents = 0x400, Flickers = 0x800;
            if (stands && look.sign.shows & WarnsOpponents && relationOf(team, entry.owner) == Effects::Relation::Enemy) {
                constexpr float UnitsPerTableUnit = 16;
                const float larger = look.name == "TgDeploy_ToxicTimeBomb" ? 1.5f : 1.0f;
                const auto& where = life.actor.at;
                picture.threats.push_back({{where.x, where.y, where.z}, look.sign.icon, look.radius * UnitsPerTableUnit, look.sign.scale * larger, (look.sign.shows & Flickers) != 0});
            }

            if (look.wallMiddle) return addWall(life, team, color);
            if (stands && look.tellsHealth && static_cast<int>(entry.owner) == hidesOwnShield) picture.ownShieldLeft = HealthShare(entry);
            const bool actorShows = !hiddenFromOwner(life) && (stands || clock < life.ends + look.afterlife);
            const bool meshShows = actorShows && (stands || !look.hiddenAtEnd);
            const bool read = addEffects(life, team, actorShows, meshShows);
            if (!meshShows) return;

            const auto outline = stands ? outlines.OfDeployable(entry.id, team, {entry.x, entry.y, entry.z}, entry.maxHealth > 0, &look) : std::nullopt;
            if (const Player* owner = ownerOf(entry.owner); look.illusion && owner) {
                if (!stands) return;
                FightView::Actor actor{{entry.x, entry.y, entry.z}, static_cast<float>(at.yaw), 0, color, LookOf(*owner), {}, outline};
                actor.pose = IdlePose(actor.look, clock - life.born);
                if (ChampionAssets::Read(actor.look).status == ChampionAssets::Status::Loading) notLoaded.push_back(actor.look);
                posed.push_back(std::move(actor));
                return;
            }

            if (addPosed(life, team, color, outline)) return;
            if (!look.bodyInEffect || !read) piece.body = look.body;
            // The game's own look of a shield is its effect: the flat collision shape stands in only until that is read. One with
            // no effect of its own is drawn by nothing in the game: Androxus's Reversal shows only as the effects on his hands
            // and body while the device fires.
            if (stands && (look.ShowsEffects() ? !read : look.barrierSeen)) piece.barrier = look.barrier;
            if (!piece.body && !piece.barrier) return;
            piece.strength = HealthShare(entry);
            piece.outline = outline;
            picture.pieces.push_back(std::move(piece));
        };

        std::vector<std::int32_t> drawn;
        const auto drawListed = [&](const ListIndexRecord& list) {
            for (const auto& entry : listOf(&list)) {
                const int team = teamOf(entry.owner, entry.team);
                if (hidden(team) || std::find(drawn.begin(), drawn.end(), entry.id) != drawn.end()) continue;
                drawn.push_back(entry.id);
                if (mayLoad) ask(askedDeployables, WornDeployable(entry.type, ownerOf(entry.owner)));
                if (const auto life = lifeOf(list, entry)) draw(*life, team);
            }
        };

        // Those listed now and those gone from the last lists, whose ends still play. Then those made already but listed only
        // later: frames come every half second, and the several deployables of one use can reach this client over a second or
        // more (Azaan's five walls), so each shows from its own creation.
        const ListIndexRecord* const later = std::upper_bound(index.data(), listEnd, clock, [](float at, const ListIndexRecord& list) { return at < list.at; });
        for (const ListIndexRecord* list = later; list != index.data() && (list == later || clock - list->at < EffectsPlayOutWithin);)
            drawListed(*--list);
        for (const ListIndexRecord* list = later; list < listEnd && list->at - clock <= ListedWithin; ++list)
            drawListed(*list);

        for (const SetOffBomb& bomb : BombsSetOff(s, clock - EffectsPlayOutWithin, std::nextafter(clock, FLT_MAX)).bombs) {
            const int team = teamOf(bomb.owner, 0xff);
            if (hidden(team)) continue;
            AddEffects(bomb.effects->Of(Effects::Role::Detonated), {EffectVector(bomb.where), bomb.normal}, clock - bomb.at, Effects::PlaysOut, 1, static_cast<std::uint32_t>(bomb.id) ^ 0x5bd1e995u, relationOf(team, bomb.owner), picture.effects);
        }

        const auto bagThrower = [&](float at, std::int32_t bag) -> std::optional<BagThrower> {
            const DeployableRecord* entry = findIn(listOf(LastAt(index, at)), bag);
            if (!entry) return std::nullopt;
            const int team = teamOf(entry->owner, entry->team);
            if (hidden(team)) return std::nullopt;
            const PieceRecord* pose = poseIn(PieceFrameAt(pieces, at), bag);
            return BagThrower{entry->type, ownerOf(entry->owner), (pose ? pose->bornAt : at) + entry->deployCentis / 100.0f, relationOf(team, entry->owner)};
        };

        PlaceBagBombs(s, clock, mayLoad, bagThrower, picture.effects);

        const auto samePet = [](const PieceRecord& a) { return [&a](const PieceRecord& b) { return b.kind == a.kind && b.id == a.id; }; };
        // Pets of this frame, then those made before the next one.
        std::vector<const PieceRecord*> pets;
        for (const auto& pet : piecesNow)
            pets.push_back(&pet);
        for (const auto& pet : piecesAfter)
            if (pet.bornAt <= clock && std::none_of(piecesNow.begin(), piecesNow.end(), samePet(pet))) pets.push_back(&pet);
        // A pet's shot is recorded as its owner's hit through that bot. The one of the owner's pets of the bot nearest to
        // where a hit landed plays its tree's fire clip from it: the pawn's fire node's own, or the stance's shots in turn
        // while one volley goes on, as the fire slot's chain plays them.
        const auto combat = streams.Combat().View();
        const auto fire = [&](const PieceRecord& pet, const ChampionAssets::PieceLook& look, const ChampionAssets::Model& model, PetMoment& moment) {
            constexpr float LookBack = 6, NextVolleyAfter = 2, SameShot = 0.05f;
            const auto& tree = model.moves.tree;
            const auto& stance = model.moves.stance;
            const int shots = tree.pawnFire >= 0 ? 1 : stance.fires;
            if (shots <= 0) return;
            const auto away = [](const PieceRecord& from, const CombatRecord& hit) { return std::hypot(hit.x - from.x, hit.y - from.y, hit.z - from.z); };
            int inVolley = 0;
            float last = -FLT_MAX;
            for (const CombatRecord& hit : Window(combat, (std::max)(clock - LookBack, pet.bornAt), clock)) {
                if (!HitCode(hit) || hit.source != pet.owner || SummonOf(hit) != pet.bot || hit.at - last < SameShot) continue;
                if (look.rushDevice && hit.device == look.rushDevice) continue;
                const bool nearest = std::none_of(pets.begin(), pets.end(), [&](const PieceRecord* other) { return other->id != pet.id && other->kind == pet.kind && other->bot == pet.bot && other->owner == pet.owner && !(other->flags & PieceDead) && away(*other, hit) < away(pet, hit); });
                if (!nearest) continue;
                inVolley = hit.at - last > NextVolleyAfter ? 0 : inVolley + 1;
                last = hit.at;
                const int clip = tree.pawnFire >= 0 ? tree.pawnFire : stance.fire[static_cast<std::size_t>(inVolley % shots)];
                moment.Play(*model.clips, clip, hit.at, tree.pawnFire >= 0 ? tree.pawnFireRate : 1.0f);
            }
        };

        const bool dropShadows = Quality::Effective().dropShadows;
        for (const PieceRecord* each : pets) {
            const PieceRecord& pet = *each;
            const int team = teamOf(pet.owner, pet.team);
            if (pet.kind < static_cast<std::uint8_t>(PieceKind::Pet) || pet.bornAt > clock || hidden(team)) continue;
            const ChampionAssets::WornPiece worn{pet.bot, pet.skin};
            if (mayLoad) ask(askedPets, worn);
            const auto look = ChampionAssets::ReadPet(worn);
            const ImU32 color = TeamColorOf(s, team, viewersTeam);
            const ChampionAssets::Look petLook{pet.bot, pet.skin, 0, {}};
            const auto model = look && look->champion ? ChampionAssets::Read(petLook).model : nullptr;
            const auto relation = relationOf(team, pet.owner);
            const auto seed = static_cast<std::uint32_t>(pet.id) ^ 0x2545f491u;
            const auto standOf = [](const PetMoment& at) { return Effects::Stand{EffectVector(at.where), Facing(at.yaw, 0)}; };
            const bool illusion = look && look->fadeSeconds > 0;
            const auto end = illusion && pet.owner < ids.size() ? EndOfIllusion(pieces, streams.Of(pet.owner), pet, look->shatterSeconds, clock) : std::nullopt;
            const bool ended = end && clock >= end->at;
            // Destroyed, a pet with a clip for that plays it once where it stood and is gone, as Barik's turret folds up and
            // Luna dissolves; any other is gone at once.
            float diedAt = ended ? end->at : pet.at;
            int dying = -1;
            if (ended) {
                // Under this alpha its material discards everything, and only a shadow would be left.
                constexpr float LeastAlpha = 1.0f / 3;
                const float since = clock - diedAt;
                const auto& systems = end->goesOff ? look->blast : look->gone;
                if (mayLoad) Effects::Request(systems);
                if (since < EffectsPlayOutWithin) AddEffects(systems, standOf(PetAt(pieces, combat, *end->alive, look.get(), model.get(), diedAt)), since, Effects::PlaysOut, 1, seed ^ static_cast<std::uint32_t>(diedAt * 1000), relation, picture.effects);
                if (end->goesOff || since >= look->fadeSeconds * (1 - LeastAlpha)) continue;
            } else if (illusion && (pet.flags & PieceDead)) {
                continue;
            } else if (pet.flags & PieceDead) {
                constexpr int MostFramesBack = 16;
                if (model) dying = model->moves.tree.destroyed >= 0 ? model->moves.tree.destroyed : model->moves.stance.death;
                if (dying < 0) continue;
                // A dead one out of sight for a while is recorded again later, and hasn't died a second time.
                bool sawAlive = false;
                auto earlier = frameBefore(PieceFrameAt(pieces, pet.at));
                for (int step = 0; step < MostFramesBack && !earlier.empty() && !sawAlive; ++step, earlier = frameBefore(earlier)) {
                    const auto same = std::find_if(earlier.begin(), earlier.end(), samePet(pet));
                    if (same == earlier.end()) continue;
                    if (same->flags & PieceDead)
                        diedAt = same->at;
                    else
                        sawAlive = true;
                }
                if (!sawAlive || clock - diedAt >= model->clips->all[static_cast<std::size_t>(dying)].seconds) continue;
            }
            if (look && look->champion) {
                // Between frames it goes on to where the next one has it.
                PetMoment moment = PetAt(pieces, combat, pet, look.get(), model.get(), clock);
                const bool gone = ended || dying >= 0;
                if (model && dying >= 0) moment.Play(*model->clips, dying, diedAt);
                if (model && !gone) fire(pet, *look, *model, moment);
                const Effects::Stand stands = standOf(moment);
                Carrier carrier{.clock = clock, .wayOver = [&](float reach) {
                                    constexpr float Step = 1.0f / 30;
                                    constexpr int CountedEvery = 60;
                                    if (clock - moment.arrives > reach) return std::shared_ptr<const Effects::Way>();
                                    return WayThrough(clock, reach, Step, CountedEvery, stands, [&](long long step) -> std::optional<Effects::Stand> {
                                        const float then = Step * static_cast<float>(step);
                                        const auto frame = PieceFrameAt(pieces, then);
                                        const auto there = std::find_if(frame.begin(), frame.end(), samePet(pet));
                                        return there != frame.end() ? std::optional(standOf(PetAt(pieces, combat, *there, look.get(), model.get(), then))) : std::nullopt;
                                    });
                                }};
                // A pet with no skeleton of its own wears its body's always-on effects, as Luna's glow.
                const auto wear = [&](const std::vector<Effects::Placed>& systems, float since, float until) {
                    constexpr float LivesOn = 2;
                    if (systems.empty() || clock > until + LivesOn) return;
                    if (mayLoad) Effects::Request(systems);
                    AddEffects(systems, stands, clock - since, until == FLT_MAX ? UntilItGoes : until - since, 1, seed ^ static_cast<std::uint32_t>(since * 1000), relation, picture.effects, &carrier);
                };
                if (!gone) wear(look->always, pet.bornAt, FLT_MAX);
                if (moment.wispSince) wear(look->wisp, *moment.wispSince, moment.arrives);
                WorldSign sign;
                // On top of its collision cylinder, at whose foot its mesh is.
                sign.place = {moment.where.x, moment.where.y, moment.where.z + (hasMesh(&pet) ? pet.z - pet.mesh.z : model ? model->halfHeight : 0) + look->sign.raised};
                sign.whose = relation;
                sign.age = clock - pet.bornAt;
                sign.goneFor = gone ? clock - diedAt : -1;
                sign.broughtDown = true;
                addSign(*look, Outlined::PetSign, pet.id, team, pet.health, pet.maxHealth, sign);
                // A body with no collision height of its own (Luna's) has its feet put a capsule's half below the middle;
                // its recorded mesh says where they really are.
                if (model && !(model->halfHeight > 0) && hasMesh(&pet)) moment.where.z += pet.mesh.z + model->Feet() - pet.z;
                FightView::Actor actor{moment.where, moment.yaw, static_cast<float>(pet.pitch), color, petLook};
                actor.outline = outlines.OfPet(pet.id, team, moment.where, look.get(), gone ? clock - diedAt : -1);
                if (model) actor.pose = moment.PoseAt(*model->clips, clock);
                if (!actor.pose.count) actor.pose = IdlePose(petLook, clock - pet.bornAt, moment.runs);
                if (model) {
                    PlacePetClipEffects(*model, moment, actor.pose, mayLoad, seed, relation, carrier, picture.effects);
                    FightPose::AddClipSettings(model->clipSettings, actor.pose, actor.settings.body, actor.settings.weapon);
                }

                const bool sent = !ended && end && end->sentAt && clock >= *end->sentAt;
                if (sent) wear(look->shatterTrail, *end->sentAt, end->at);
                if (illusion && (ended || sent || relation == Effects::Relation::Friendly)) {
                    const std::string& material = (sent ? look->pulsing : look->seeThrough).For(relation);
                    if (mayLoad) ChampionAssets::RequestOverlay(material);
                    const auto worn = ChampionAssets::ReadOverlay(material).look;
                    if (!worn && ended) continue;
                    if (worn) {
                        const float value = sent ? (clock - *end->sentAt) / look->shatterSeconds : ended ? 1 - (clock - diedAt) / look->fadeSeconds : 1;
                        const ChampionLook::Setting changed{sent ? "speed" : "alpha", {value, value, value, value}, ChampionLook::Setting::Everywhere, std::make_shared<ChampionLook::Replacement>(worn, std::vector<std::string>{"normal", "diffuse", "specular"})};
                        actor.settings.body.push_back(changed);
                        actor.settings.weapon.push_back(changed);
                    }
                }

                if (ChampionAssets::Read(petLook).status == ChampionAssets::Status::Loading) notLoaded.push_back(petLook);
                if (!moment.wispSince || clock >= moment.arrives) {
                    if (dropShadows && model && !gone) PlaceDropShadow(moment.where, moment.where.z - model->Feet(), mayLoad, picture.effects);
                    posed.push_back(std::move(actor));
                }
                continue;
            }
            MeshPlace at = hasMesh(&pet) ? pet.mesh : MeshPlace{pet.x, pet.y, pet.z, look ? look->scale : 1.0f, pet.yaw, 0, 0, 0};
            const auto after = std::find_if(piecesAfter.begin(), piecesAfter.end(), samePet(pet));
            if (hasMesh(&pet) && after != piecesAfter.end() && &*after != &pet && hasMesh(std::to_address(after)) && after->at - pet.at <= LongestStep) at = PlaceBetween(pet.mesh, after->mesh, std::clamp((clock - pet.at) / (std::max)(0.01f, after->at - pet.at), 0.0f, 1.0f));
            FightView::Piece piece{look ? look->body : nullptr, nullptr, {at.x, at.y, at.z}, static_cast<float>(at.yaw), static_cast<float>(at.pitch), static_cast<float>(at.roll), at.scale, color};
            piece.outline = outlines.OfPet(pet.id, team, piece.where, look.get());
            if (dropShadows) PlaceDropShadow(piece.where, piece.where.z, mayLoad, picture.effects);
            picture.pieces.push_back(std::move(piece));
        }

        // The payload, on its route by the progress the game sends, which is the route's distance as a share of its length,
        // as the bot the map's factory for the attackers makes. A cart's mesh whose length lies along its own Y is turned a
        // quarter to lie along the route. It faces along the route over a stretch, as one step of the route turns too sharply.
        constexpr float FacingReach = 150;
        if (const auto payload = Playback::PayloadAt(s.streams->Objective().View(), clock); payload && (payload->attackers == 1 || payload->attackers == 2)) {
            if (mayLoad) ObjectiveMap::Request(s.map);
            const auto map = ObjectiveMap::Get(s.map);
            const ObjectiveMap::CapturePoint* point = map && !map->points.empty() ? &map->points.front() : nullptr;
            const ObjectiveMap::Route* route = point ? &point->routes[payload->attackers - 1] : nullptr;
            if (route && route->points.size() >= 2) {
                const int bot = point->payloadBots[payload->attackers - 1];
                if (mayLoad) ask(askedPets, {bot});
                const auto look = bot ? ChampionAssets::ReadPet({bot}) : nullptr;
                const auto body = look ? look->body : nullptr;
                const float meshYaw = body && body->high[2] - body->low[2] > body->high[0] - body->low[0] ? -90.0f : 0.0f;
                const float distance = payload->share * route->Length();
                const auto place = route->At(distance);
                const auto behind = route->At(distance - FacingReach).at, ahead = route->At(distance + FacingReach).at;
                const float yaw = ahead == behind ? place.yaw : static_cast<float>(std::atan2(ahead[1] - behind[1], ahead[0] - behind[0]) * 180 / IM_PI);
                // The game's own body and shaders once read, standing still as the game never animates it; until then, or
                // when it can't be read, the mesh as a piece.
                const ChampionAssets::Look resting{bot, 0, 0, {}};
                const auto model = bot ? ChampionAssets::Read(resting) : ChampionAssets::Loaded{};
                if (bot && model.status == ChampionAssets::Status::Loading) notLoaded.push_back(resting);
                if (model.model) {
                    // A body faces along its own Y, a quarter turn on from a piece's X, with its feet where a piece's origin goes.
                    FightView::Actor cart{{place.at[0], place.at[1], place.at[2] + model.model->Feet()}, yaw + meshYaw + 90, 0, TeamColorOf(s, payload->attackers, viewersTeam), resting};
                    cart.pose.Add({-1, 0});
                    cart.outline = outlines.OfPayload(payload->attackers);
                    cart.ring = false;
                    cart.skyLight = true;
                    posed.push_back(std::move(cart));
                } else {
                    FightView::Piece cart{body, nullptr, {place.at[0], place.at[1], place.at[2]}, yaw + meshYaw, 0, 0, look ? look->scale : 1.0f, TeamColorOf(s, payload->attackers, viewersTeam)};
                    cart.outline = outlines.OfPayload(payload->attackers);
                    picture.pieces.push_back(std::move(cart));
                }
                if (look && !look->always.empty()) {
                    if (mayLoad) Effects::Request(look->always);
                    AddEffects(look->always, {{place.at[0], place.at[1], place.at[2]}, Facing(yaw, 0)}, EffectSettled, UntilItGoes, 1, static_cast<std::uint32_t>(bot), relationOf(payload->attackers, NoStreamPlayer), picture.effects);
                }
                constexpr float MarkOverPayload = 200;
                if (picture.watching) picture.objectiveMarks.push_back({{place.at[0], place.at[1], place.at[2] + MarkOverPayload}, payload->attackers == viewersTeam ? 1 : 2, true});
            }
        }

        // An active point wears the game's ring effect (ATgObjective::TickSpecial), from when that began: neutral while nobody
        // holds it, defend while the viewer's side does and attack while the other side does. One about to open wears a warning.
        if (const auto* objective = PointsAt(s, clock)) {
            static const std::array<Effects::Placed, 4> Rings = {{
                {Effects::Intern("FX_NPC_CapturePoint.Particles.FX_Neutral_Active_A"), 1},
                {Effects::Intern("FX_NPC_CapturePoint.Particles.FX_Defend_Active_A"), 1},
                {Effects::Intern("FX_NPC_CapturePoint.Particles.FX_Attack_Active_A"), 1},
                {Effects::Intern("FX_NPC_CapturePoint.Particles.FX_Warning_Active_A"), 1},
            }};
            const auto ringOf = [viewersTeam](const CapturePointRecord& point) -> const Effects::Placed* {
                if (point.status == Playback::PointUnlocking) return &Rings[3];
                return point.status == Playback::PointActive ? &Rings[static_cast<std::size_t>(PointStatus(point, viewersTeam))] : nullptr;
            };

            const auto records = s.streams->Objective().View();
            for (std::size_t index = 0; index < picture.points.size(); ++index) {
                const CapturePointRecord& point = objective->points[index];
                const auto& [at, status, share] = picture.points[index];
                constexpr float MarkOverPoint = 100; // TgChaosCapturePoint.m_vIndicatorOffset.
                if (picture.watching && point.status != 0) picture.objectiveMarks.push_back({{at.x, at.y, at.z + MarkOverPoint}, status});
                const Effects::Placed* ring = ringOf(point);
                if (!ring) continue;
                float since = objective->at;
                for (auto record = objective; record != records.data() && index < (record - 1)->pointCount && ringOf((record - 1)->points[index]) == ring; --record)
                    since = (record - 1)->at;
                if (mayLoad) Effects::Request(std::span(ring, 1));
                // At the point itself, which stands about 150 units over its floor: the systems' own offsets bring them down to it.
                AddEffects(std::span(ring, 1), {EffectVector(at)}, clock - since, UntilItGoes, 1, static_cast<std::uint32_t>(index) * 2654435761u, status > 0 ? relationOf(point.controlling, NoStreamPlayer) : Effects::Relation::Friendly, picture.effects);
            }
        }

        // Whatever shield a player holds, from their vitals: Torvald's, a heal's overshield, their own, fading with what is left.
        for (const auto& [id, walker] : bodies) {
            const PlayerStreams* own = s.StreamsOf(id);
            const VitalsRecord* vitals = own ? Playback::HealthAt(own->vitals.View(), clock) : nullptr;
            if (!vitals || !vitals->shield || !vitals->health) continue;
            const Player& player = KnownPlayer(s, id);
            const float most = vitals->maxShield ? vitals->maxShield : (std::max)(vitals->maxHealth, std::uint16_t{1});
            const float left = std::clamp(vitals->shield / most, 0.0f, 1.0f);
            const auto look = LookOf(player);
            if (mayLoad) ChampionAssets::RequestAbilityEffects(look);
            const auto effects = ChampionAssets::ReadAbilityEffects(look);
            if (mayLoad && effects) Effects::Request(std::span(&effects->shielded, 1));
            // From the first record of this unbroken stretch of shield, so the effect opens as it began.
            const auto all = own->vitals.View();
            const VitalsRecord* first = vitals;
            while (first != all.data() && (first - 1)->shield && (first - 1)->health)
                --first;
            if (effects && AddEffects(std::span(&effects->shielded, 1), {EffectVector(walker.at)}, clock - first->at, UntilItGoes, left, static_cast<std::uint32_t>(id) * 2654435761u, RelationTo(player, picture.watching, viewersTeam), picture.effects)) continue;
            const auto model = ChampionAssets::Read(look).model;
            const float radius = (std::max)(BubbleRadius, model && model->halfHeight > 0 ? model->halfHeight * BubbleOverHead : 0.0f);
            picture.bubbles.push_back({walker.at, radius, ViewTeamColor(s, player, viewersTeam), left});
        }

        FindLockedHeads(s, tracks, bodies, picture, clock);
        FindTargetMarks(s, tracks, bodies, picture, clock);
        if (!askedDeployables.empty()) ChampionAssets::RequestDeployables(askedDeployables);
        if (!askedPets.empty()) ChampionAssets::RequestPets(askedPets);
    }

    // What the game hangs on a champion while an ability is in use, as it starts and as it stops: Vatu's ultimate aura,
    // Androxus's Reversal, Makoa's shell, Khan's shield tethers. On the socket's joint of the champion as drawn in this
    // picture, turning with it; about the recorded centre while the model isn't posed or lacks the joint.
    void PlaceWorn(const Snapshot& s, int id, const FightWalker& walker, const std::map<int, FightPose::Track>& tracks, const std::map<int, FightPose::Track>& dead, const std::map<int, FightWalker>& bodies, FightPicture& picture, int viewersTeam, bool mayLoad, std::vector<Effects::Placement>& out) {
        constexpr float TypicalHalfHeight = 55;
        const auto clock = static_cast<float>(picture.clock);
        const Player& player = KnownPlayer(s, id);
        const auto look = LookOf(player);
        if (mayLoad) ChampionAssets::RequestAbilityEffects(look);
        const auto effects = ChampionAssets::ReadAbilityEffects(look);
        const auto fallen = dead.find(id);
        const bool died = fallen != dead.end();
        const auto lives = tracks.find(id);
        const FightPose::Track* ownTrack = died ? &fallen->second : lives != tracks.end() ? &lives->second : nullptr;
        const auto doings = died ? DoingsOfDead(s, *ownTrack) : DoingsOf(s, id);
        const auto covered = died && ownTrack->fall->death == FightPose::Death::Covered ? ChampionAssets::ReadAbilityEffects(LookOf(KnownPlayer(s, ownTrack->fall->killer))) : nullptr;
        const float coveredAt = covered ? static_cast<float>(ownTrack->fall->LandsAt()) : FLT_MAX;
        // An effect on the watched player shows its owner's side, whoever put it there (UTgSpecialFx::IsLocal).
        const auto relation = RelationTo(player, picture.watching, viewersTeam);
        // Their uses and shots at acting; where they stood, what hit them and what is on them at the clock.
        const auto lead = static_cast<float>(ActionsLead(s, id));
        const float acting = clock + lead;
        const auto model = ChampionAssets::Read(look).model;
        const float half = model && model->halfHeight > 0 ? model->halfHeight : TypicalHalfHeight;
        const Effects::Vec3 forward = Facing(walker.yaw, 0), right{-forward.y, forward.x, 0};
        const auto drawn = std::find_if(picture.actors.begin(), picture.actors.end(), [id](const FightView::Actor& actor) { return actor.player == id && actor.pose.count; });
        const FightView::Actor* body = model && drawn != picture.actors.end() ? &*drawn : nullptr;
        // The dance going on at a moment, once its clips are read.
        const auto danceAt = [&](float moment) {
            const auto dance = FightPose::EmoteAt(doings, moment + lead);
            return dance && dance->emote ? ChampionAssets::ReadEmote(look, dance->emote) : nullptr;
        };
        const auto ownMount = ChampionAssets::ReadMount(look, player.mountSkin);
        const auto socketAt = [&](const ChampionAssets::MeshSocket& socket, float moment) -> std::optional<Effects::Stand> {
            const auto stood = ShownBodyAt(*ownTrack, moment, id == picture.watching);
            if (!stood) return std::nullopt;
            if (const auto riding = ownMount ? FightPose::Ride(*ownMount, *ownTrack, moment) : std::nullopt) return SocketOnRider(*ownMount, riding->rider, riding->mount, stood->at, riding->yaw, model->Feet(), socket);
            const auto dance = danceAt(moment);
            const auto& stand = StandInPicture(*model, *ownTrack, doings, id, moment, stood->yaw, stood->pitch, dance.get(), lead);
            const auto& clips = stand.danced ? *dance->clips : stand.inUltimateForm ? *model->ultimateForm->clips : *model->clips;
            return stand.pose.count ? SocketOnModel(*model, clips, stand.pose, stood->at, stand.yaw, socket) : std::nullopt;
        };
        const float shownAt = id == picture.watching ? clock : clock - static_cast<float>(picture.othersEarlier);
        Carrier carrier{ownTrack, shownAt};
        if (carrier.track && body) carrier.socketAt = socketAt;
        carrier.socketsHidden = id == picture.watching && picture.ownSocketsHidden;
        const auto onSocket = [&](const ChampionAssets::MeshSocket& socket) -> std::optional<Effects::Stand> {
            if (!body) return std::nullopt;
            if (body->mount) return SocketOnRider(*body->mount, body->pose, body->mountPose, body->where, body->yaw, model->Feet(), socket);
            return SocketOnModel(*model, body->clips ? *body->clips : *model->clips, body->pose, body->where, body->yaw, socket);
        };

        const auto guessedAt = [&](ChampionAssets::Socket socket) {
            float ahead = 0, side = 0, up = 0;
            switch (socket) {
                case ChampionAssets::Socket::Feet:
                    up = -half;
                    break;
                case ChampionAssets::Socket::Head:
                    up = half * 0.8f;
                    break;
                case ChampionAssets::Socket::Back:
                    ahead = -half * 0.3f, up = half * 0.3f;
                    break;
                case ChampionAssets::Socket::LeftHand:
                    ahead = half * 0.45f, side = -half * 0.35f, up = half * 0.1f;
                    break;
                case ChampionAssets::Socket::RightHand:
                    ahead = half * 0.45f, side = half * 0.35f, up = half * 0.1f;
                    break;
                case ChampionAssets::Socket::Centre:
                    break;
            }
            return Effects::Stand{{static_cast<float>(walker.at.x) + forward.x * ahead + right.x * side, static_cast<float>(walker.at.y) + forward.y * ahead + right.y * side, static_cast<float>(walker.at.z) + up}, forward};
        };

        // Where an effect hangs, and the socket if it is one's place.
        const auto hangs = [&](const ChampionAssets::MeshSocket& socket, ChampionAssets::Socket otherwise) -> std::pair<Effects::Stand, const ChampionAssets::MeshSocket*> {
            if (const auto placed = onSocket(socket)) return {*placed, &socket};
            return {guessedAt(otherwise), nullptr};
        };

        // A beam, as Seris's heal or Vora's latch, reaches what endOf finds from where it starts, and isn't drawn without it.
        const auto placeEffect = [&](const ChampionAssets::AbilityEffect& effect, float age, float activeFor, std::uint32_t seed, std::optional<Effects::Vec3> beamEnd, const auto& endOf) {
            const auto loaded = Effects::Read(effect.placed.system);
            if (mayLoad && loaded.status == Effects::Status::Loading) Effects::Request(std::span(&effect.placed, 1));
            if (loaded.system && Effects::Over(*loaded.system, age, activeFor)) return;
            const auto [stand, socket] = hangs(effect.onMesh, effect.socket);
            if (!beamEnd && loaded.system && Effects::ReachesTarget(*loaded.system)) {
                beamEnd = endOf(stand.at);
                if (!beamEnd) return;
            }
            const std::size_t placed = out.size();
            AddEffects(std::span(&effect.placed, 1), stand, age, activeFor, 1, seed, relation, out, &carrier, socket);
            if (out.size() == placed) return;
            if (beamEnd) out.back().target = *beamEnd;
        };

        // Spawned where they stood, along their aim as the ability started or fired its shot, its beam the reach along it.
        const auto placeAimed = [&](const ChampionAssets::AbilityEffect& effect, std::size_t ability, const FightPose::Use& use, std::uint32_t seed) {
            float at = use.start;
            if (effect.when == ChampionAssets::AbilityEffect::When::Fire) {
                const auto shots = Window(doings.shots, use.start, acting);
                const auto shot = std::find_if(shots.rbegin(), shots.rend(), [ability](const ShotRecord& each) { return each.slot == ChampionMoves::AbilityEquipSlotOf[ability]; });
                if (shot == shots.rend() || shot->at > use.end) return;
                at = shot->at;
            }
            const auto loaded = Effects::Read(effect.placed.system);
            if (mayLoad && loaded.status == Effects::Status::Loading) Effects::Request(std::span(&effect.placed, 1));
            if (loaded.system && Effects::Over(*loaded.system, acting - at, Effects::PlaysOut)) return;
            const auto aiming = ownTrack ? AimingBodyAt(*ownTrack, at) : std::nullopt;
            if (!aiming) return;
            const Effects::Vec3 from{static_cast<float>(aiming->at.x), static_cast<float>(aiming->at.y), static_cast<float>(aiming->at.z)}, aim = Facing(aiming->yaw, aiming->pitch);
            const std::size_t placed = out.size();
            AddEffects(std::span(&effect.placed, 1), {from, aim}, acting - at, Effects::PlaysOut, 1, seed, relation, out);
            if (out.size() > placed) out.back().target = {from.x + aim.x * effect.aimedReach, from.y + aim.y * effect.aimedReach, from.z + aim.z * effect.aimedReach};
        };

        // A material over the whole of them in place of their own, in the version this viewer sees: an effect's on them, as
        // Mal'Damba's Slither, or an ability's while it fires, as Grohk's Ghost Walk.
        const auto overlaidWith = [&](const ChampionAssets::OverlayMaterials& materials, float age) {
            const std::string& material = materials.For(relation);
            if (material.empty()) return;
            if (mayLoad) ChampionAssets::RequestOverlay(material);
            const auto overlay = ChampionAssets::ReadOverlay(material);
            if (!overlay.known) return;
            const bool drawable = overlay.look && !overlay.look->materials.empty() && overlay.look->materials[0].pixelShader >= 0;
            const FightView::Overlay laid{drawable ? overlay.look : nullptr, overlay.glow, static_cast<float>(clock), age};
            for (auto& actor : picture.actors)
                if (actor.player == id && actor.stealth.look == FightView::StealthLook::None) actor.overlay = laid;
            // Their own arms and weapon through their own eyes too.
            if (id == picture.watching && picture.hands && picture.hands->stealth.look == FightView::StealthLook::None) picture.hands->overlay = laid;
        };

        for (std::size_t ability = 0; effects && ability < effects->bySlot.size(); ++ability) {
            const auto& list = effects->bySlot[ability];
            const auto& stream = doings.abilities[ability];
            if (list.empty() || stream.empty()) continue;
            const auto use = FightPose::LatestUse(doings, ability, acting);
            if (!use) continue;
            if (use->start <= acting && acting < use->end) overlaidWith(effects->overlays[ability], acting - use->start);
            for (std::size_t each = 0; each < list.size(); ++each) {
                const auto& effect = list[each];
                if (effect.aimedReach > 0) {
                    placeAimed(effect, ability, *use, static_cast<std::uint32_t>(id) * 2654435761u ^ static_cast<std::uint32_t>(use->start * 1000) ^ static_cast<std::uint32_t>(ability * 16 + each));
                    continue;
                }
                float age = acting - use->start, activeFor = Effects::PlaysOut;
                if (effect.when == ChampionAssets::AbilityEffect::When::While) activeFor = use->end == FLT_MAX ? UntilItGoes : use->end - use->start;
                if (effect.when == ChampionAssets::AbilityEffect::When::Fire || effect.when == ChampionAssets::AbilityEffect::When::Firing) {
                    const float fired = FightPose::FirstFireOf(stream, *use, acting);
                    if (fired == FLT_MAX) continue;
                    age = acting - fired;
                    if (effect.when == ChampionAssets::AbilityEffect::When::Firing) activeFor = use->end == FLT_MAX ? UntilItGoes : use->end - fired;
                }
                if (effect.when == ChampionAssets::AbilityEffect::When::Stop) {
                    if (use->end == FLT_MAX || acting < use->end) continue;
                    age = acting - use->end;
                }
                std::optional<Effects::Vec3> beamEnd;
                if (effect.when == ChampionAssets::AbilityEffect::When::Teleport) {
                    const auto teleport = TeleportOf(s, id, ability, *use, acting);
                    if (!teleport) continue;
                    age = acting - teleport->at;
                    beamEnd = teleport->from;
                }
                if (effect.ofShots && ShotsShow(doings, look, false, ChampionMoves::AbilityEquipSlotOf[ability], use->start, (std::min)(acting, use->end), *effect.ofShots)) continue;
                const auto seed = static_cast<std::uint32_t>(id) * 2654435761u ^ static_cast<std::uint32_t>(use->start * 1000) ^ static_cast<std::uint32_t>(ability * 16 + each);
                placeEffect(effect, age, activeFor, seed, beamEnd, [&](const Effects::Vec3& where) { return TetherEndOf(s, player, ability, effect, *use, acting, where, bodies); });
            }
        }

        // What the devices their abilities fire show, by those devices' own ring events: Nyx's chains, Makoa's smash
        // building up, Imani's flame cannon.
        static const std::map<std::uint8_t, ChampionAssets::SupportDevice> NoSupport;
        for (const auto& entry : effects ? effects->support : NoSupport) {
            const auto& support = entry.second;
            const auto use = support.effects.empty() ? std::nullopt : FightPose::SupportUseOf(doings, entry.first, acting);
            if (!use) continue;
            for (std::size_t each = 0; each < support.effects.size(); ++each) {
                const auto& effect = support.effects[each];
                const float gunFired = effect.gun ? use->gunFired[(effect.gun - 1u) % use->gunFired.size()] : -1;
                const auto span = !effect.gun ? SpanOf(effect.when, *use, support.chargeSeconds, acting) : gunFired >= 0 ? std::optional(EffectSpan{gunFired}) : std::nullopt;
                if (!span) continue;
                if (effect.ofShots && ShotsShow(doings, look, false, entry.first, use->start, (std::min)(acting, use->end), *effect.ofShots)) continue;
                // Nyx's chains go the mode's range along where she aimed as she fired, from where she stood
                // (TgDeviceForm_NyxMovementSubdevice.Fire).
                const auto aimedEnd = [&](const Effects::Vec3&) -> std::optional<Effects::Vec3> {
                    const float range = use->mode < support.ranges.size() ? support.ranges[use->mode] : 0;
                    const auto fired = range > 0 && use->lastFire >= 0 && ownTrack ? AimingBodyAt(*ownTrack, use->lastFire) : std::nullopt;
                    if (!fired) return std::nullopt;
                    const auto aim = Facing(fired->yaw, fired->pitch);
                    return Effects::Vec3{static_cast<float>(fired->at.x) + aim.x * range, static_cast<float>(fired->at.y) + aim.y * range, static_cast<float>(fired->at.z) + aim.z * range};
                };
                const auto seed = static_cast<std::uint32_t>(id) * 2654435761u ^ static_cast<std::uint32_t>(span->since * 1000) ^ static_cast<std::uint32_t>(0x6000 + entry.first * 16 + each);
                placeEffect(effect, acting - span->since, span->activeFor, seed, std::nullopt, aimedEnd);
            }
        }

        // Only the server sends these, so the watched player's come as late as recorded.
        if (effects && ownTrack)
            EachCued(effects->cued, doings, clock, [&](std::size_t each, const FlashRecord& event, float activeFor) {
                const auto& cued = effects->cued[each];
                auto effect = cued.effect;
                effect.placed.system = CuedSystem(cued.cue, effect.placed.system, event);
                const auto seed = static_cast<std::uint32_t>(id) * 2654435761u ^ static_cast<std::uint32_t>(event.at * 1000) ^ static_cast<std::uint32_t>(0x4000 + each);
                if (!cued.leftBehind) {
                    placeEffect(effect, clock - event.at, activeFor, seed, std::nullopt, [](const Effects::Vec3&) { return std::optional<Effects::Vec3>(); });
                    return;
                }
                if (mayLoad && Effects::Read(effect.placed.system).status == Effects::Status::Loading) Effects::Request(std::span(&effect.placed, 1));
                if (const auto stand = LeftBehindBy(event, *ownTrack, id == picture.watching)) AddEffects(std::span(&effect.placed, 1), *stand, clock - event.at, activeFor, 1, seed, relation, out);
            });

        // What they show the same at any moment: until they die, as the ring around Grover that his healing reaches, or always.
        const auto placeWorn = [&](const std::vector<ChampionAssets::AbilityEffect>& list, float until) {
            for (std::size_t each = 0; each < list.size(); ++each) {
                const auto& effect = list[each];
                const auto loaded = Effects::Read(effect.placed.system);
                if (mayLoad && loaded.status == Effects::Status::Loading) Effects::Request(std::span(&effect.placed, 1));
                if (loaded.system && Effects::Over(*loaded.system, clock, until)) continue;
                const auto [stand, socket] = hangs(effect.onMesh, effect.socket);
                AddEffects(std::span(&effect.placed, 1), stand, clock, until, 1, static_cast<std::uint32_t>(id) * 2654435761u ^ static_cast<std::uint32_t>(0x1000 + each), relation, out, &carrier, socket);
            }
        };
        if (effects) {
            placeWorn(effects->alive, died ? static_cast<float>(ownTrack->fall->killedAt) : UntilItGoes);
            // A kill's own effect takes the place of these (ATgPawn::AttachDeathAnimationFX).
            placeWorn(effects->always, covered ? coveredAt : UntilItGoes);
        }

        // What they play when hurt, never on whoever's view this is, as the game shows no player their own.
        if (effects && !effects->takeHit.empty() && id != picture.watching)
            for (const float at : TakeHitsShown(s, id, clock)) {
                for (std::size_t each = 0; each < effects->takeHit.size(); ++each) {
                    const auto& effect = effects->takeHit[each];
                    const auto loaded = Effects::Read(effect.placed.system);
                    if (mayLoad && loaded.status == Effects::Status::Loading) Effects::Request(std::span(&effect.placed, 1));
                    if (loaded.system && Effects::Over(*loaded.system, clock - at, Effects::PlaysOut)) continue;
                    const auto seed = static_cast<std::uint32_t>(id) * 2654435761u ^ static_cast<std::uint32_t>(at * 1000) ^ static_cast<std::uint32_t>(0x5000 + each);
                    const auto [stand, socket] = hangs(effect.onMesh, effect.socket);
                    AddEffects(std::span(&effect.placed, 1), stand, clock - at, Effects::PlaysOut, 1, seed, relation, out, &carrier, socket);
                }
            }
        if (effects) PlaceHealGlow(s, id, doings, effects->healed, EffectVector(walker.at), forward, clock, mayLoad, relation, carrier, picture, out);
        if (effects && !died && !effects->talentMarkers.empty()) PlaceTalentMarker(s, id, *effects, doings, tracks, acting, mayLoad, relation, out);
        // The weapon's glow rides its socket, and nowhere while the model isn't posed: a guess beside the body would float.
        for (std::size_t each = 0; effects && each < effects->held.size(); ++each) {
            const auto& effect = effects->held[each];
            if (mayLoad && Effects::Read(effect.placed.system).status == Effects::Status::Loading) Effects::Request(std::span(&effect.placed, 1));
            const auto since = HeldShowsSince(effect.heldWhen, doings, acting);
            const auto placed = since ? onSocket(effect.onMesh) : std::nullopt;
            if (!placed) continue;
            const auto& clips = body->clips ? *body->clips : *model->clips;
            if (ChampionModel::Hidden(clips, body->pose, clips.FindJoint(effect.onMesh.joint))) continue;
            AddEffects(std::span(&effect.placed, 1), *placed, acting - *since, UntilItGoes, 1, static_cast<std::uint32_t>(id) * 2654435761u ^ static_cast<std::uint32_t>(0x3000 + each), relation, out, &carrier, &effect.onMesh);
        }

        // What the clips it shows start, its dance's too: on its sockets as it stands now, or where they stood when the
        // notify went off for one left unattached.
        if (body && !body->mount && ownTrack) {
            const auto clipsAt = [&](float moment) {
                BodyClips clips;
                const auto stood = ShownBodyAt(*ownTrack, moment, id == picture.watching);
                if (!stood || FightPose::MountedSince(*ownTrack, moment)) return clips;
                clips.dance = danceAt(moment);
                const auto& stand = StandInPicture(*model, *ownTrack, doings, id, moment, stood->yaw, stood->pitch, clips.dance.get(), lead);
                if (!stand.danced) {
                    const auto unread = clips.dance ? std::nullopt : FightPose::EmoteAt(doings, moment + lead);
                    clips.awaited = unread ? unread->emote : 0;
                    clips.dance = nullptr;
                }
                if (!stand.inUltimateForm) clips.shown = FightPose::ClipsShown(stand.pose, stand.danced ? nullptr : &model->moves);
                return clips;
            };
            // How far back something the clips started may still show. A dance's effects aren't looked through for that.
            const auto reach = [&] {
                constexpr float Every = 0.5f;
                const auto events = Window(doings.flash, shownAt - EffectsPlayOutWithin, acting);
                if (body->clips || std::ranges::any_of(events, [&](const FlashRecord& event) { return event.player == doings.slot && event.slot == FightPose::EmoteSlot; })) return EffectsPlayOutWithin;
                float longest = 0;
                for (const auto& effect : model->clipEffects) {
                    const auto system = Effects::Read(effect.effect.placed.system).system;
                    while (longest < EffectsPlayOutWithin && (!system || !Effects::Over(*system, longest, Effects::PlaysOut)))
                        longest += Every;
                }
                return longest;
            };
            BodyClips now;
            if (body->clips) now.dance = danceAt(shownAt);
            if (!body->clips || (now.dance && now.dance->clips == body->clips)) now.shown = FightPose::ClipsShown(body->pose, body->clips ? nullptr : &model->moves);
            EachClipStart(model, look, *ownTrack, shownAt, now, clipsAt, reach, [&](const ClipStart& start) {
                const auto& effect = *start.effect;
                const auto socket = model->sockets.find(effect.effect.socket);
                if (socket == model->sockets.end()) return;
                const auto loaded = Effects::Read(effect.effect.placed.system);
                if (mayLoad && loaded.status == Effects::Status::Loading) Effects::Request(std::span(&effect.effect.placed, 1));
                // The game leaves one to run out by itself, whatever they play by then. What never would stops with its clip here.
                const float activeFor = !loaded.system || Effects::RunsOut(*loaded.system) ? Effects::PlaysOut : start.until == FLT_MAX ? UntilItGoes : start.until - start.at;
                if (loaded.system && Effects::Over(*loaded.system, shownAt - start.at, activeFor)) return;
                const auto placed = effect.attached ? onSocket(socket->second) : KeptStand({model.get(), ownTrack->points.data(), start.at, 0.0f, effect.effect.socket}, [&] { return socketAt(socket->second, start.at); });
                if (placed) AddEffects(std::span(&effect.effect.placed, 1), *placed, shownAt - start.at, activeFor, 1, static_cast<std::uint32_t>(id) * 2654435761u ^ start.seed, relation, out, effect.attached ? &carrier : nullptr, &socket->second);
            });
        }
        if (body && body->mount && ownTrack) {
            PlaceMountEffects(*body, *model, *ownTrack, id, shownAt, mayLoad, relation, out);
            if (const auto since = effects ? FightPose::MountedSince(*ownTrack, shownAt) : std::nullopt) {
                const auto loaded = Effects::Read(effects->mounted.system);
                if (mayLoad && loaded.status == Effects::Status::Loading) Effects::Request(std::span(&effects->mounted, 1));
                if (loaded.system && !Effects::Over(*loaded.system, shownAt - *since, Effects::PlaysOut)) AddEffects(std::span(&effects->mounted, 1), {EffectVector(walker.at), forward}, shownAt - *since, Effects::PlaysOut, 1, static_cast<std::uint32_t>(id) * 2654435761u ^ static_cast<std::uint32_t>(*since * 1000) ^ 0x6700u, relation, out, &carrier);
            }
        }
        // What the effects on them show while they last, from the recorded list: stuns, burning, curses, marks, glows,
        // at the champion's own size once that is read.
        const PlayerStreams* own = s.StreamsOf(id);
        if (!own || !effects) return;
        const auto show = [&](const StatusSpan& span, std::span<const float> changes) {
            if (mayLoad) ChampionAssets::RequestStatusLooks({&span.entry.group, 1});
            const auto status = ChampionAssets::ReadStatusLook(span.entry.group, effects->effectSize, span.causer ? LookOf(*span.causer) : CauserLook(s, player, span.entry));
            if (span.start <= clock && clock < span.start + span.lasted) overlaidWith(status->overlay, clock - span.start);
            for (std::size_t each = 0; each < status->systems.size(); ++each) {
                const auto& system = status->systems[each];
                const auto seed = static_cast<std::uint32_t>(id) * 2654435761u ^ static_cast<std::uint32_t>(span.entry.group) * 40503u ^ static_cast<std::uint32_t>(each);
                // On the joint the champion's assemblies put its origin on, turning with it, as the game attaches it.
                auto origin = effects->origins.find(system.origin);
                if (origin == effects->origins.end()) origin = effects->origins.find(system.instead);
                const auto placed = origin != effects->origins.end() ? onSocket(origin->second) : std::nullopt;
                PlaceStatus(system, span, changes, placed ? *placed : guessedAt(system.socket), placed ? &origin->second : nullptr, seed, relation, clock, mayLoad, carrier, out);
            }
        };
        // Through their own eyes nobody saw their statuses from outside, so none of those plays out over their body.
        if (!died || id != picture.watching) {
            const StatusList on = StatusesOn(s, player, *own, clock);
            for (const StatusSpan& span : on.spans)
                show(span, on.changes);
            std::vector<StatusSpan> once;
            AddFiredStatuses(*own, clock, once);
            AddHitStatuses(s, player, clock, once);
            for (const StatusSpan& span : once)
                show(span, {});
            // One sheen at a time (ATgPawn::HandleBodyOverlaySwap).
            const TrackRecord* stands = body && ownTrack && !died ? FightPose::PointAt(*ownTrack, shownAt) : nullptr;
            if (stands && !((stands->flags >> TrackPolymorphShift) & TrackPolymorphMask)) {
                const bool resists = effects->showsControlImmunity && std::ranges::any_of(on.spans, [clock](const StatusSpan& span) { return clock < span.start + span.lasted && ChampionAssets::KindOfStatus(span.entry.group).resistsControl; });
                const VitalsRecord* vitals = Playback::HealthAt(own->vitals.View(), clock);
                const float left = resists ? 1 : vitals && vitals->maxShield ? (std::min)(static_cast<float>(vitals->shield) / vitals->maxShield, 1.0f) : 0;
                if (const float strength = effects->ultimateSheen.material.empty() ? 0 : UltimateSheenStrength(effects->ultimateSheen, doings.abilities.back(), acting); strength > 0) {
                    const auto look = ChampionAssets::ReadOverlay(effects->ultimateSheen.material).look;
                    drawn->sheen = {look, look, strength, "alpha"};
                } else if (left > 0) {
                    // The game makes a body before it knows whose it is, so an opponent's keeps the colours of a friend.
                    // Ruckus's alone gets its materials anew later (TgPawn_Ruckus.InstanceBodyMaterials).
                    const auto& sheen = resists ? ControlImmunitySheen : ShieldSheen;
                    const std::string& onWeapon = sheen.For(relation);
                    const std::string& onBody = player.champion == "Ruckus" ? onWeapon : sheen.everyone;
                    drawn->sheen = {ChampionAssets::ReadOverlay(onBody).look, ChampionAssets::ReadOverlay(onWeapon).look, left};
                }
            }
        }

        // What their killer's weapon skin lays over them, over anything else.
        if (!covered || shownAt < coveredAt) return;
        overlaidWith(covered->kill.overlay, shownAt - coveredAt);
        const auto centre = effects->origins.find("fxorigin_cog");
        const auto placed = centre != effects->origins.end() ? onSocket(centre->second) : std::nullopt;
        const auto seed = static_cast<std::uint32_t>(id) * 2654435761u ^ static_cast<std::uint32_t>(coveredAt * 1000) ^ 0x7000u;
        if (mayLoad) Effects::Request(covered->kill.systems);
        AddEffects(covered->kill.systems, placed ? *placed : guessedAt(ChampionAssets::Socket::Centre), shownAt - coveredAt, Effects::PlaysOut, 1, seed, relation, out, &carrier, placed ? &centre->second : nullptr);
    }

    float RespawnIn(const Snapshot& s, const Player& player, double clock) {
        // The game counts down to the moment it planned, which is read shortly after the death, also where they were back sooner.
        constexpr float ReadWithin = 1;
        const auto at = static_cast<float>(clock);
        if (const PlayerStreams* streams = s.streams ? s.StreamsOf(player.id) : nullptr) {
            const auto states = streams->state.View();
            if (const float left = Playback::RespawnInAt(states, at); left >= 0) return left;
            for (const auto& state : Window(states, at, at + ReadWithin))
                if (state.flags & StateDead && state.respawnAt > at) return state.respawnAt - at;
        }
        for (const auto& life : player.lives)
            if (life.start > clock) return static_cast<float>(life.start - clock);
        return -1;
    }

} // namespace MatchLedger::Ui::Detail
