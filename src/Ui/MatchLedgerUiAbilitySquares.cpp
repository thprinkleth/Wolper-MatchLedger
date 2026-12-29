#include "Ui/MatchLedgerUiAbilitySquares.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <functional>
#include <iterator>
#include <numbers>
#include <optional>
#include <vector>

#include "Anticheat/FlashEventLayout.h"

namespace MatchLedger::Ui::Detail {
    namespace {
        namespace Layout = LocalAnticheat::FlashEventLayout;
        using Square = FightHud::Square;
        using DeviceView = ChampionAssets::DeviceView;

        // By square, then the other stance's weapon and alternate fire and the mount, which locks them all as it is called
        // and ridden.
        constexpr std::uint8_t SecondAltFire = 12;
        constexpr std::array<std::uint8_t, 8> Equips{1, 16, 2, 3, 4, 18, SecondAltFire, 23};
        constexpr std::array<std::uint8_t, 8> SecondEquips{18, SecondAltFire, 2, 3, 4, 1, 16, 23}; // In the second of two stances.
        constexpr std::size_t Weapon = 0, AltFire = 1, Ult = 2, OtherWeapon = 5, OtherAltFire = 6, Mount = 7;
        constexpr float MountLockPast = 0.3f;  // TgDevice_Mount's outro lockout.
        constexpr float CameraBackLock = 0.2f; // TgPawn.m_f1PTransitionFireDelay.
        // Shadow Step, Agility and Dragon Stance ask for a box (custom value 1 or 2 of their rows).
        constexpr float EnergyNeeded = EnergyView::PerBox;

        // Of a FlashRecord or an AbilityRecord.
        bool Is(const auto& record, EventCode code) {
            return record.code == static_cast<std::uint8_t>(code);
        }

        bool Fires(const auto& record) {
            return Is(record, EventCode::Fire) || Is(record, EventCode::FireNoSim) || Is(record, EventCode::FireMulti);
        }

        bool Stops(const FlashRecord& record) {
            return Is(record, EventCode::Stop) || Is(record, EventCode::Interrupt) || Is(record, EventCode::InterruptAlternate);
        }

        struct WeaponReload {
            float at = 0, length = 0, until = 0;
        };

        // The newest one begun by a moment, until it was done or a shot or an ability cut it short.
        std::optional<WeaponReload> LastReload(const FightPose::Doings& doings, float clock) {
            constexpr float LongestReload = 5;
            const auto recent = Window(doings.flash, clock - LongestReload, clock);
            float cut = FLT_MAX;
            for (auto event = recent.rbegin(); event != recent.rend(); ++event) {
                if (event->player != doings.slot) continue;
                if ((Is(*event, EventCode::BuildUp) || Is(*event, EventCode::Start)) && (event->slot == Equips[Weapon] || (event->slot < 64 && doings.reloadCutters >> event->slot & 1))) cut = event->at;
                if (!Is(*event, EventCode::Reload)) continue;
                if (event->value <= 0 || event->value >= LongestReload) return std::nullopt;
                const float length = event->value + doings.reloadLonger;
                return WeaponReload{event->at, length, (std::min)(cut, event->at + length)};
            }
            return std::nullopt;
        }

        // The uses an ability has left in a recording without ChargesRecords, 0 for one that holds a single one. Only its starts
        // are recorded with their number, so in between one is gone from its fire on, and those that came back until the next
        // start did so one after another, chargeSeconds apart at most.
        int ChargesAt(std::span<const AbilityRecord> stream, const DeviceView& device, float acting, float lead) {
            constexpr float Around = 60;
            const auto starts = [](const AbilityRecord& record) { return Is(record, EventCode::Start); };
            const auto after = std::upper_bound(stream.begin(), stream.end(), acting, [](float at, const AbilityRecord& record) { return at < record.at; });
            const auto last = std::find_if(std::reverse_iterator(after), stream.rend(), starts);
            const auto next = std::find_if(after, stream.end(), starts);
            // Cards and talents change how many it holds, or give it more than one at all. The last uses can be minutes ago.
            int most = device.charges;
            const float lastAt = last != stream.rend() ? last->at : acting, nextAt = next != stream.end() ? next->at : acting;
            for (const AbilityRecord& record : Window(stream, lastAt - Around, nextAt + Around))
                if (starts(record)) most = (std::max<int>)(most, record.charges);
            if (!most || last == stream.rend()) return most;
            const auto start = std::prev(last.base());
            // A use without wind-up can have its fire told before its start, at the same moment. A start without either was
            // refused.
            const auto from = std::find_if(std::reverse_iterator(start), stream.rend(), [&](const AbilityRecord& record) { return record.at < start->at; }).base();
            auto spent = std::find_if(from, after, [](const AbilityRecord& record) { return Fires(record); });
            if (spent == after) spent = std::find_if(start, after, [](const AbilityRecord& record) { return Is(record, EventCode::Stop); });

            const int left = (std::max)(start->charges - (spent != after ? 1 : 0), 0);
            const int back = (next != stream.end() ? next->charges : most) - left;
            if (back <= 0 || device.chargeSeconds <= 0) return left;
            // With none left it is on cooldown until one is back.
            float begins = spent != after ? (std::max)(spent->at, start->at) : start->at, every = device.chargeSeconds;
            int counted = 0;
            if (const auto* told = LastAt(stream, acting - lead); !left && told && told->cooldownEnds > begins) {
                if (acting - lead < told->cooldownEnds) return 0;
                begins = told->cooldownEnds + lead;
                counted = 1;
            }
            if (next != stream.end() && back > counted) every = (std::min)(every, (next->at - begins) / static_cast<float>(back - counted));
            return left + (std::min)(counted + (every > 0 ? static_cast<int>((acting - begins) / every) : back), back);
        }

        class Squares {
        public:
            Squares(const PlayerStreams& streams, const FightPose::Doings& doings, const FightHud& hud, int champion, SquaresStance stance, float acting, float lead) : streams_(streams), doings_(doings), magazine_(hud.magazine), stance_(stance), equips_(stance.second ? SecondEquips : Equips), acting_(acting), lead_(lead) {
                const HudArt::ChampionDevices table = HudArt::DevicesOf(champion);
                std::array<int, Mount> known{hud.weapon, hud.abilities[0].device, hud.abilities[1].device, hud.abilities[2].device, hud.abilities[3].device};
                if (stance.second) {
                    known[Weapon] = table.secondWeapon;
                    known[AltFire] = table.secondAltFire;
                }
                // What the stance in hand does locks the squares of the one that isn't.
                if (stance.second != hud.secondStance) {
                    known[OtherWeapon] = stance.second ? table.weapon : table.secondWeapon;
                    known[OtherAltFire] = stance.second ? table.altFire : table.secondAltFire;
                }
                const std::array<int, Mount> usual{table.weapon, table.altFire, table.ultimate, table.q, table.f};
                for (std::size_t square = 0; square < devices_.size(); ++square) {
                    devices_[square] = known[square] ? known[square] : usual[square];
                    views_[square] = *ChampionAssets::ReadDeviceView(devices_[square]);
                }
                ChampionAssets::RequestDeviceViews(devices_);
                if (const auto* loadout = LastAt(streams.loadout.View(), acting); loadout && loadout->talent) {
                    ChampionAssets::RequestDeviceViews({&loadout->talent, 1});
                    const auto talent = ChampionAssets::ReadDeviceView(loadout->talent);
                    const auto device = std::ranges::find(devices_, talent->setsCostOf);
                    if (talent->setsCostOf && device != devices_.end()) views_[static_cast<std::size_t>(device - devices_.begin())].manaCost = talent->manaCost;
                }
                views_[Weapon].inHand = views_[OtherWeapon].inHand = true;
                onlyForward_ = std::ranges::any_of(views_, &DeviceView::onlyForward);
                events_ = Window(doings.flash, acting - LongestUse, acting);

                for (const FlashRecord& event : events_) {
                    const bool cools = Is(event, EventCode::Cooldown);
                    if (event.player != doings.slot || event.slot != SecondAltFire || !(cools || Is(event, EventCode::CooldownComplete))) continue;
                    const float seconds = cools ? static_cast<float>(event.packed >> Layout::kExtraShift) * Layout::kCooldownRangeSeconds / 255 : 0;
                    secondCooldowns_.push_back({.at = event.at, .cooldownStart = event.at, .cooldownEnds = event.at + seconds});
                }
            }

            std::array<Square, 5> Read() const {
                constexpr float FlashSeconds = 0.5f, JustBefore = 0.001f;
                std::array<Square, 5> squares;
                const Moment now = At(acting_);
                std::size_t waiting = 0;
                for (std::size_t square = 0; square < squares.size(); ++square) {
                    const Playback::AbilityState shown = Playback::AbilityShownAt(AbilityOf(square), acting_, lead_);
                    squares[square].cooldownLeft = shown.cooldownLeft;
                    squares[square].cooldownLength = shown.cooldownLength;
                    squares[square].state = StateOf(square, now, acting_);
                    // Io's heal holds her Moonlight that way, which her crescent shows, not a count.
                    if (square != Weapon && square != Ult && !views_[square].moonlight) squares[square].charges = ChargesOf(square);
                    waiting += Flashes(square, squares[square]);
                }
                if (!waiting) return squares;
                static std::vector<float> changes;
                changes.clear();
                FindChanges(changes, acting_ - FlashSeconds);
                std::sort(changes.begin(), changes.end(), std::greater{});
                for (const float at : changes) {
                    const Moment before = At(at - JustBefore);
                    for (std::size_t square = 0; square < squares.size(); ++square) {
                        if (!Flashes(square, squares[square]) || StateOf(square, before, at - JustBefore) == Square::State::Ready) continue;
                        squares[square].readyFor = acting_ - at;
                        --waiting;
                    }
                    if (!waiting) break;
                }
                return squares;
            }

        private:
            static constexpr float LongestUse = 30;

            struct Use {
                bool running = false;
                bool buildsUp = false; // Before its start (TgDevice's state DeviceBuildup), which ends as one that runs does.
                float fired = -1, stopped = 0;
                int generics = 0; // Its Generic1 so far, by the server's word.
            };

            struct Moment {
                std::array<Use, Equips.size()> uses{};
                std::uint8_t locks = 0;
                bool dead = false, held = false, mounted = false, charged = false, empty = false;
                float reloadLeft = 0; // Seconds the weapon goes on reloading.
                bool forward = false; // Only for a champion who has something that asks for it.
                bool spent = false;   // Koga, with less energy than his abilities need.
                float mana = FLT_MAX; // Of a champion whose abilities cost some.
                bool ultimateTaken = false;
            };

            // The ultimate's own flash follows its charge alone (FightHud::ultAge).
            static bool Flashes(std::size_t square, const Square& shown) {
                return square != Ult && shown.state == Square::State::Ready && shown.readyFor < 0;
            }

            std::size_t SquareOf(const FlashRecord& record) const {
                return static_cast<std::size_t>(std::find(equips_.begin(), equips_.end(), record.slot) - equips_.begin());
            }

            // Nothing is recorded of the second stance's devices but their events.
            std::span<const AbilityRecord> AbilityOf(std::size_t square) const {
                if (equips_[square] == SecondAltFire) return secondCooldowns_;
                const int index = AbilityIndex(equips_[square]);
                if (index < 0) return {};
                return streams_.abilities[static_cast<std::size_t>(index)].View();
            }

            int ChargesOf(std::size_t square) const {
                const int index = AbilityIndex(equips_[square]);
                if (index < 0) return 0;
                const ChargesRecord* told = LastAt(streams_.charges.View(), acting_ - lead_);
                return told ? told->left[static_cast<std::size_t>(index)] : ChargesAt(AbilityOf(square), views_[square], acting_, lead_);
            }

            // The stop of a weapon's last shot comes up to half a second into the reload, but some are never told.
            bool ReloadsUnstopped(const FlashRecord& event) const {
                constexpr float LatestStop = 1;
                if (!Is(event, EventCode::Reload)) return false;
                for (const FlashRecord& next : Window(doings_.flash, event.at, event.at + LatestStop)) {
                    if (&next <= &event || next.player != event.player || next.slot != event.slot) continue;
                    if (Stops(next)) return false;
                    if (Is(next, EventCode::Start) || Is(next, EventCode::Reload)) return true;
                }
                return true;
            }

            // Whether the server has just taken the ultimate's charge, which the square shows up to a second later.
            bool UltimateTaken(float told) const {
                constexpr float ShownWithin = 1.5f;
                return std::ranges::any_of(Window(AbilityOf(Ult), told - ShownWithin, told), [this](const AbilityRecord& record) { return Fires(record) || (views_[Ult].spentAtStart && Is(record, EventCode::Start)); });
            }

            // Stunned, grabbed, thrown to a place or polymorphed, as TgDevice.CanDeviceFireNow asks the pawn. One lifted can
            // still use everything (IsTweenBreakable).
            static bool HeldBack(const PlayerStateRecord& state, const TrackRecord* point) {
                constexpr std::uint8_t Disoriented = 5; // EStunType.
                constexpr std::uint32_t Tweening = 15;  // EPhysics.
                if ((state.stun && state.stun != Disoriented) || state.flags & StateGrabbed) return true;
                if (!point) return false;
                if (point->flags >> TrackPolymorphShift & TrackPolymorphMask) return true;
                return (point->flags >> TrackPhysicsShift & TrackPhysicsMask) == Tweening && !(state.flags & StateLifted);
            }

            // TgDevice_Hustle.CanSprint, of the way between two points of the track.
            static bool RunsForward(const TrackRecord& from, const TrackRecord& to) {
                constexpr float LeastSpeed = 10, LeastShare = 0.5f;
                const float x = to.x - from.x, y = to.y - from.y, way = std::hypot(x, y), yaw = static_cast<float>(from.yaw * std::numbers::pi / 180);
                return way > LeastSpeed * (to.at - from.at) && x * std::cos(yaw) + y * std::sin(yaw) > LeastShare * way;
            }

            // Whether a use that has started but not fired yet still runs. One followed by another start was refused.
            bool StillRuns(std::uint8_t slot, float at) const {
                for (const FlashRecord& next : Window(doings_.flash, at, at + LongestUse)) {
                    if (next.player != doings_.slot || next.slot != slot || next.at <= at) continue;
                    if (Fires(next) || Stops(next)) return true;
                    if (Is(next, EventCode::Start) || Is(next, EventCode::BuildUp)) return false;
                }
                return false;
            }

            Moment At(float at) const {
                Moment moment;
                std::array<bool, Equips.size()> found{};
                std::size_t left = Equips.size();
                for (auto event = std::upper_bound(events_.begin(), events_.end(), at, [](float when, const FlashRecord& record) { return when < record.at; }); left && event != events_.begin();) {
                    --event;
                    const std::size_t square = SquareOf(*event);
                    if (event->player != doings_.slot || square >= Equips.size() || found[square]) continue;
                    Use& use = moment.uses[square];
                    if (Fires(*event)) use.fired = event->at;
                    if (Is(*event, EventCode::Generic1) && event->at <= at - lead_) ++use.generics;
                    use.buildsUp = Is(*event, EventCode::BuildUp);
                    const bool starts = use.buildsUp || Is(*event, EventCode::Start);
                    if (!starts && !Stops(*event) && !ReloadsUnstopped(*event)) continue;
                    use.running = starts;
                    if (!starts) use.stopped = event->at;
                    found[square] = true;
                    --left;
                }
                for (std::size_t square = Weapon + 1; square < Mount; ++square) {
                    if (AbilityIndex(equips_[square]) < 0) continue;
                    Use& use = moment.uses[square];
                    // One goes on until its stop, whatever time its start gave it.
                    use.running = (use.running && (use.buildsUp || use.fired >= 0 || StillRuns(equips_[square], at))) || Playback::AbilityAt(AbilityOf(square), at).active;
                    if (const auto* record = LastAt(AbilityOf(square), at)) use.stopped = record->activeEnds;
                }

                if (const auto* state = LastAt(streams_.state.View(), at - lead_)) {
                    moment.dead = (state->flags & StateDead) != 0;
                    moment.held = HeldBack(*state, LastAt(doings_.points, at - lead_));
                    moment.mounted = state->mount != 0;
                    moment.charged = UltReady(*state);
                }
                constexpr std::int32_t Active = 1 << 25;
                for (const EffectRecord& effect : ListAt(streams_.effectIndex.View(), streams_.effects.View(), at - lead_))
                    if (const auto locks = ChampionAssets::KindOfStatus(effect.group).locks; locks && effect.extra & Active && (effect.length <= 0 || StatusLeft(streams_, effect, at - lead_) > 0)) moment.locks |= locks;
                moment.spent = EnergyOf(streams_, at - lead_).value_or(EnergyNeeded) < EnergyNeeded;
                if (const auto* mana = LastAt(streams_.mana.View(), at - lead_); mana && mana->most > 0) moment.mana = mana->mana;
                moment.ultimateTaken = UltimateTaken(at - lead_);
                if (onlyForward_) {
                    const auto next = std::ranges::upper_bound(doings_.points, at - lead_, {}, &TrackRecord::at);
                    moment.forward = next == doings_.points.begin() || next == doings_.points.end() || RunsForward(next[-1], next[0]);
                }
                if (stance_.second) return moment; // The rounds are the first weapon's.
                if (const auto reload = LastReload(doings_, at); reload && at < reload->until) moment.reloadLeft = reload->at + reload->length - at;
                moment.empty = moment.reloadLeft > 0 || (magazine_ > 0 && FightPose::AmmoAt(doings_, at, magazine_, views_[Weapon].modeAmmo) == 0);
                return moment;
            }

            Square::State StateOf(std::size_t square, const Moment& moment, float at) const {
                if (square == Ult) {
                    if (!moment.charged) return Square::State::Cooling;
                    return moment.ultimateTaken || Locked(square, moment, at) ? Square::State::Locked : Square::State::Ready;
                }
                if (square != Weapon && Playback::AbilityShownAt(AbilityOf(square), at, lead_).cooldownLeft > 0) return Square::State::Cooling;
                if (stance_.refused && square <= AltFire) return Square::State::Locked;
                if (moment.uses[square].running) return Square::State::InUse;
                return Locked(square, moment, at) ? Square::State::Locked : Square::State::Ready;
            }

            bool Locked(std::size_t square, const Moment& moment, float at) const {
                const DeviceView& device = views_[square];
                if (device.neverLocked) return false;
                if (moment.dead || moment.held || moment.mounted || moment.uses[Mount].running || at < moment.uses[Mount].stopped + MountLockPast) return true;
                if (at >= doings_.cameraBack && at < doings_.cameraBack + CameraBackLock) return true;
                if ((moment.locks & ChampionAssets::LocksAbilities) && square != Weapon) return true;
                if ((moment.locks & ChampionAssets::LocksMovement) && device.kind == DeviceView::Movement) return true;
                if (square == Weapon && (moment.empty || (moment.locks & ChampionAssets::LocksWeapon))) return true;
                // Skewer spends what is left, so it stays free (TgDevice_NinjaRMB2 has no IsDeviceFiringLockedForUI of its own).
                if (moment.spent && square != Weapon && square != Ult && !(square == AltFire && stance_.second)) return true;
                if (square != Weapon && moment.mana < device.manaCost) return true;
                if ((device.onlyForward && !moment.forward) || moment.reloadLeft > device.mostReloadLeft) return true;
                if (device.setsOffShots && LastShotAt(at) <= moment.uses[square].stopped) return true;
                for (std::size_t other = 0; other < Mount; ++other)
                    if ((other != square || device.locksItself) && devices_[other] && LockedBy(other, square, moment.uses[other], at)) return true;
                return false;
            }

            // Of the weapon, 0 before any.
            float LastShotAt(float at) const {
                const auto shots = streams_.shots.View();
                const auto after = std::upper_bound(shots.begin(), shots.end(), at, [](float when, const ShotRecord& shot) { return when < shot.at; });
                const auto last = std::find_if(std::reverse_iterator(after), shots.rend(), [this](const ShotRecord& shot) { return shot.slot == equips_[Weapon]; });
                return last == shots.rend() ? 0 : last->at;
            }

            bool LockedBy(std::size_t other, std::size_t square, const Use& use, float at) const {
                using Until = DeviceView::LockRule::Until;
                const DeviceView &user = views_[other], &device = views_[square];
                for (const DeviceView::LockRule& rule : user.lockRules) {
                    if (rule.device && rule.device != devices_[square]) continue;
                    if (rule.kind && !(rule.kind == DeviceView::WeaponKind ? device.inHand : device.kind == rule.kind)) continue;
                    if (rule.until == Until::Fired) return (use.running && use.fired < 0) || at < use.fired + rule.past;
                    if (rule.until == Until::ShotGone) return use.running && use.generics < 2;
                    return rule.until == Until::Stopped && (use.running || at < use.stopped + rule.past);
                }
                if (user.inHand) return use.running && device.inHand;
                return use.running || at < use.stopped + user.lockPast;
            }

            // Every moment since `from` at which a square may have changed.
            void FindChanges(std::vector<float>& changes, float from) const {
                const auto add = [&](float at) {
                    if (at > from && at <= acting_) changes.push_back(at);
                };
                constexpr float LongestLockPast = 1.6f; // Of a rule: Ying's ultimate's.
                for (const FlashRecord& event : Window(events_, from - LongestLockPast, acting_)) {
                    const std::size_t square = SquareOf(event);
                    if (Is(event, EventCode::Generic1)) add(event.at + lead_);
                    if (event.player != doings_.slot || square >= Equips.size() || !(Is(event, EventCode::BuildUp) || Is(event, EventCode::Start) || Fires(event) || Stops(event) || Is(event, EventCode::Reload))) continue;
                    add(event.at);
                    if (square == Mount) {
                        add(event.at + MountLockPast);
                    } else if (Fires(event) || Stops(event)) {
                        for (const DeviceView::LockRule& rule : views_[square].lockRules)
                            add(event.at + rule.past);
                    }
                }
                for (std::size_t square = Weapon + 1; square < Mount; ++square) {
                    const auto addEnds = [&](const AbilityRecord& record) {
                        add(record.cooldownEnds + lead_);
                        add(record.activeEnds);
                        add(record.activeEnds + views_[square].lockPast);
                    };
                    if (const auto* before = LastAt(AbilityOf(square), from - lead_)) addEnds(*before);
                    for (const AbilityRecord& record : Window(AbilityOf(square), from - lead_, acting_)) {
                        add(record.at);
                        addEnds(record);
                    }
                }
                for (const PlayerStateRecord& state : Window(streams_.state.View(), from - lead_, acting_ - lead_))
                    add(state.at + lead_);
                std::uint32_t held = 0;
                const auto points = Window(doings_.points, from - lead_, acting_ - lead_ + LongestTrackGap);
                for (std::size_t index = 0; index < points.size(); ++index) {
                    constexpr std::uint32_t Holding = TrackPhysicsMask << TrackPhysicsShift | TrackPolymorphMask << TrackPolymorphShift;
                    const TrackRecord& point = points[index];
                    const bool begins = onlyForward_ && index > 0 && index + 1 < points.size() && !RunsForward(points[index - 1], point) && RunsForward(point, points[index + 1]);
                    if ((point.flags & Holding) != held || begins) add(point.at + lead_);
                    held = point.flags & Holding;
                }
                const auto addList = [&](const ListIndexRecord& list) {
                    add(list.at + lead_);
                    for (const EffectRecord& effect : EntriesOf(list, streams_.effects.View()))
                        if (effect.length > 0) add(list.at + StatusLeft(streams_, effect, list.at) * effect.length + lead_);
                };
                if (const auto* before = LastAt(streams_.effectIndex.View(), from - lead_)) addList(*before);
                for (const ListIndexRecord& list : Window(streams_.effectIndex.View(), from - lead_, acting_ - lead_))
                    addList(list);
                add(doings_.cameraBack + CameraBackLock);
                if (const auto enough = EnergyReached(streams_, EnergyNeeded, from - lead_, acting_ - lead_)) add(*enough + lead_);
                if (const auto* before = LastAt(streams_.mana.View(), from - lead_)) {
                    for (const ManaRecord& mana : Window(streams_.mana.View(), from - lead_, acting_ - lead_)) {
                        const auto reaches = [&](const DeviceView& device) { return before->mana < device.manaCost && mana.mana >= device.manaCost; };
                        if (std::ranges::any_of(views_, reaches)) add(mana.at + lead_);
                        before = &mana;
                    }
                }
                constexpr float LongestReload = 5;
                for (const FlashRecord& event : Window(events_, from - LongestReload, acting_)) {
                    if (event.player != doings_.slot || !Is(event, EventCode::Reload)) continue;
                    const float done = event.at + event.value + doings_.reloadLonger;
                    add(done);
                    for (const DeviceView& device : views_)
                        add(done - device.mostReloadLeft);
                }
            }

            const PlayerStreams& streams_;
            const FightPose::Doings& doings_;
            int magazine_;
            SquaresStance stance_;
            const std::array<std::uint8_t, Equips.size()>& equips_;
            float acting_, lead_;
            std::array<int, Mount> devices_{};
            std::array<DeviceView, Mount> views_;
            bool onlyForward_ = false; // One of them asks for it.
            std::span<const FlashRecord> events_;
            std::vector<AbilityRecord> secondCooldowns_;
        };
    } // namespace

    FightHud::Reload ReloadShownAt(const FightPose::Doings& doings, float clock) {
        constexpr float RingFade = 0.25f, RoundsFade = 0.05f;
        const auto reload = LastReload(doings, clock);
        if (!reload) return {};
        const bool over = clock >= reload->until;
        const float since = clock - (over ? reload->until : reload->at), ring = (std::min)(since / RingFade, 1.0f), rounds = (std::min)(since / RoundsFade, 1.0f);
        return {((std::min)(clock, reload->until) - reload->at) / reload->length, over ? 1 - ring : ring, over ? 1 + ring : 1, over ? rounds : 1 - rounds};
    }

    std::array<FightHud::Square, 5> AbilitySquaresAt(const PlayerStreams& streams, const FightPose::Doings& doings, const FightHud& hud, int champion, SquaresStance stance, float acting, float lead) {
        return Squares(streams, doings, hud, champion, stance, acting, lead).Read();
    }

} // namespace MatchLedger::Ui::Detail
