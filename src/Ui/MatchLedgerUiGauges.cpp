#include "Ui/MatchLedgerUiFightScene.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <optional>
#include <ranges>
#include <span>
#include <utility>
#include <vector>

#include "Hud/MatchLedgerHudArt.h"

namespace MatchLedger::Ui::Detail {
    namespace {
        using ChampionAssets::DeviceView;
        using ManaShield = DeviceView::ManaShield;

        constexpr float Whole = 0.99f; // As good as full, where the scenes take a gauge away.

        // Something that sets a shield's mana or how it comes back.
        struct ManaChange {
            // As they count where several share a moment: the hit that shoots a shield down is recorded with its lowering.
            enum class Kind : std::uint8_t {
                Struck,
                Read,
                Recorded,
                Lowered,
                Raised
            };

            float at = 0;
            Kind kind = Kind::Read;
            float share = 0; // Of the most mana: what is left, or what a hit took.
            const DeployableRecord* shield = nullptr;
            std::uint8_t mode = 0;
        };

        // How far the white behind a shield's bar still reaches some seconds on, by UIComponent_ShieldBar's m_fDamageInterpSpeed
        // and m_fMinDamageInterpSpeed.
        float WhiteAfter(float white, float share, float seconds) {
            constexpr float Falls = 4.5f, FallsLeast = 0.1f, Beyond = FallsLeast / Falls;
            return (std::max)(share, share + (white - share + Beyond) * std::exp(-Falls * seconds) - Beyond);
        }

        // Its masks stand at frame 211 empty and 329 full, a degree a frame clockwise from 12 o'clock.
        GaugeView::Wedge ShieldWedge(float share) {
            constexpr float X = 946.4f, Y = 540.2f, Reach = 75, Empty = 210, Full = 328;
            return {X, Y, Reach, 180, Empty + std::round((Full - Empty) * share)};
        }

        // The mana of a shield's owner and what their gauge shows of it, from one change to the next. None comes back by itself
        // where the mana is recorded.
        class ShieldMana {
        public:
            ShieldMana(const DeviceView& device, float perSecond, float from) : device_(device), perSecond_(perSecond), at_(from) {}

            void Go(float to) {
                while (at_ < to) {
                    const auto [rate, until] = Refill();
                    const float end = (std::min)(to, until), before = share;
                    share = (std::min)(share + rate * (end - at_), 1.0f);
                    white = WhiteAfter(white, share, end - at_);
                    if (before <= Whole && share > Whole) Settle(at_ + (Whole - before) / rate);
                    at_ = end;
                    if (broken && (device_.manaShield == ManaShield::Khan ? share >= KhanMended : at_ >= brokenAt + device_.brokenSeconds)) broken = false;
                }
            }

            void Take(const ManaChange& change) {
                Go(change.at);
                switch (change.kind) {
                    case ManaChange::Kind::Raised:
                        up_ = true;
                        mode_ = change.mode;
                        break;
                    case ManaChange::Kind::Lowered:
                        if (up_ || loweredAt_ < 0) loweredAt_ = change.at;
                        up_ = false;
                        break;
                    case ManaChange::Kind::Read:
                        // One raised before the first change is up until it is lowered.
                        if (!up_ && loweredAt_ > 0) break;
                        up_ = true;
                        if (perSecond_ > 0) share = change.share;
                        break;
                    case ManaChange::Kind::Recorded:
                        if (change.share <= 0 && share > 0) Break(change.at);
                        share = change.share;
                        break;
                    case ManaChange::Kind::Struck:
                        if (!up_) break;
                        share = (std::max)(share - change.share, 0.0f);
                        if (share <= 0) Break(change.at);
                        break;
                }
                white = (std::max)(white, share);
                Settle(change.at);
            }

            float share = 1;
            float white = 1; // How far the white behind the bar still reaches.
            bool broken = false;
            float brokenAt = -FLT_MAX;
            // Whether the shield is down and as good as full, and since when.
            bool atRest = true;
            float restChanged = -FLT_MAX;

        private:
            static constexpr float KhanMended = 0.5f;

            // The share that comes back in a second, and until when.
            std::pair<float, float> Refill() const {
                if (at_ < brokenAt + device_.brokenSeconds) return {0.0f, brokenAt + device_.brokenSeconds};
                if (mode_ >= device_.modeMana.size()) return {perSecond_, FLT_MAX};
                const auto& mode = device_.modeMana[mode_];
                if (up_) return {perSecond_ * mode.lockedShare, FLT_MAX};
                return at_ < loweredAt_ + mode.lockFor ? std::pair(perSecond_ * mode.lockedShare, loweredAt_ + mode.lockFor) : std::pair(perSecond_, FLT_MAX);
            }

            void Break(float at) {
                broken = true;
                brokenAt = at;
            }

            void Settle(float at) {
                if (atRest == (!up_ && share > Whole)) return;
                atRest = !atRest;
                restChanged = at;
            }

            const DeviceView& device_;
            float perSecond_;
            float at_;
            bool up_ = false;
            std::size_t mode_ = 0;
            float loweredAt_ = -FLT_MAX;
        };

        constexpr std::uint8_t UltimateEquip = 2, AltFireEquip = 16;

        std::span<const AbilityRecord> UsesOf(const PlayerStreams& streams, std::uint8_t equip) {
            return streams.abilities[static_cast<std::size_t>(AbilityIndex(equip))].View();
        }

        // When the life they are in at a moment began, nothing while they are dead.
        std::optional<float> LifeStart(const Snapshot& s, const Player& player, const PlayerStreams& streams, float at) {
            const auto life = std::ranges::find_if(player.lives, [at](const Life& each) { return each.start <= at && at <= each.end; });
            if (life != player.lives.end()) return static_cast<float>(life->start);
            // The lives of a followed match reach only as far as its last summary.
            const auto states = streams.state.View();
            if (!s.following || player.lives.empty() || at < player.lives.back().end || Playback::DeadAt(states, at)) return std::nullopt;
            return (std::max)(static_cast<float>(player.lives.back().start), Playback::DeadOrAliveSince(states, at));
        }

        // Since when the readings up to a moment all say something, nothing where the last one doesn't.
        std::optional<float> Since(std::span<const MeterRecord> meters, bool (*says)(const MeterRecord&)) {
            std::optional<float> since;
            for (const MeterRecord& record : meters | std::views::reverse) {
                if (!says(record)) break;
                since = record.at;
            }
            return since;
        }

        // The device a player has in one of their places at a moment, by its last use, else their loadout, else `otherwise`.
        DeviceView DeviceAt(const PlayerStreams& streams, std::uint8_t equip, std::size_t inLoadout, int otherwise, float at, bool mayLoad) {
            int device = otherwise;
            if (const auto* loadout = LastAt(streams.loadout.View(), at); loadout && loadout->devices[inLoadout] > 0) device = loadout->devices[inLoadout];
            if (const auto* use = LastAt(UsesOf(streams, equip), at)) device = use->device;
            if (device <= 0) return {};
            if (mayLoad) ChampionAssets::RequestDeviceViews({&device, 1});
            return *ChampionAssets::ReadDeviceView(device);
        }

        // The share of their most mana that comes back in a second, with their cards and talent.
        float ManaPerSecond(const Player& player, const PlayerStreams& streams, float at, bool mayLoad) {
            const float plain = HudArt::DevicesOf(player.profile).manaPerSecond;
            const auto* loadout = LastAt(streams.loadout.View(), at);
            if (!loadout) return plain;
            if (mayLoad) ChampionAssets::RequestDeviceViews(loadout->cards);
            if (mayLoad) ChampionAssets::RequestDeviceViews({&loadout->talent, 1});
            float refill = 1, most = 1;
            const auto add = [&](int device, int levels) {
                const auto view = ChampionAssets::ReadDeviceView(device);
                refill += view->manaRefill * static_cast<float>(levels) / 100;
                most += view->mostMana * static_cast<float>(levels) / 100;
            };
            for (std::size_t card = 0; card < std::size(loadout->cards); ++card)
                add(loadout->cards[card], loadout->cardLevels[card]);
            add(loadout->talent, 1);
            return plain * refill / most;
        }

        // The hits on the shield whose readings changes holds. The recording doesn't say which shield one struck.
        void FindShieldHits(const Snapshot& s, const Player& player, float from, float to, std::vector<ManaChange>& changes) {
            constexpr double Near = 250; // Half of a shield's diagonal, and what it moves until it is listed again.
            const std::size_t readings = changes.size();
            for (const CombatRecord& hit : Window(s.streams->Combat().View(), from, to)) {
                if (hit.target != NoStreamPlayer || !(hit.flags & CombatShieldHit) || !HitCode(hit) || KnownPlayer(s, PlayerOfSlot(s, hit.source)).team == player.team) continue;
                const auto next = static_cast<std::size_t>(std::ranges::lower_bound(changes.begin(), changes.begin() + static_cast<std::ptrdiff_t>(readings), hit.at, {}, &ManaChange::at) - changes.begin());
                for (std::size_t reading = next ? next - 1 : 0; reading < (std::min)(next + 1, readings); ++reading) {
                    const DeployableRecord& at = *changes[reading].shield;
                    if (std::hypot(hit.x - at.x, hit.y - at.y, hit.z - at.z) > Near) continue;
                    changes.push_back({hit.at, ManaChange::Kind::Struck, hit.amount / static_cast<float>(at.maxHealth)});
                    break;
                }
            }
        }

        // What happened to a player's shield and its mana from a moment of the life that began at `alive` on until another, the
        // oldest first.
        void FindManaChanges(const Snapshot& s, const Player& player, int slot, int shield, std::span<const ManaRecord> recorded, float alive, float from, float to, std::vector<ManaChange>& changes) {
            constexpr float ListLate = 0.5f; // A list can still name a shield just lowered, and counts only beside that lowering.
            using Kind = ManaChange::Kind;
            const Streams& streams = *s.streams;
            changes.clear();
            const auto entries = streams.Deployables().View();
            for (const ListIndexRecord& list : Window(streams.DeployableIndex().View(), from + ListLate, to)) {
                const auto listed = EntriesOf(list, entries);
                const auto found = std::ranges::find_if(listed, [&](const DeployableRecord& entry) { return entry.type == shield && entry.owner == slot && entry.maxHealth > 0; });
                if (found != listed.end()) changes.push_back({list.at, Kind::Read, static_cast<float>(found->health) / static_cast<float>(found->maxHealth), &*found});
            }

            if (recorded.empty()) FindShieldHits(s, player, from, to, changes);
            const auto add = [&](const ManaRecord& record) {
                if (record.most > 0) changes.push_back({(std::max)(record.at, from), Kind::Recorded, record.mana / record.most});
            };
            if (const auto* before = LastAt(recorded, from); before && before->at >= alive) add(*before);
            std::ranges::for_each(Window(recorded, from, to), add);

            for (const FlashRecord& event : Window(streams.OwnFlash(static_cast<std::uint8_t>(slot)), from, to)) {
                if (event.player != slot || event.slot != AltFireEquip) continue;
                const auto code = static_cast<EventCode>(event.code);
                if (code == EventCode::Start) changes.push_back({event.at, Kind::Raised, 0, nullptr, event.mode});
                if (code == EventCode::Stop || code == EventCode::Interrupt || code == EventCode::InterruptAlternate) changes.push_back({event.at, Kind::Lowered});
            }
            std::ranges::sort(changes, {}, [](const ManaChange& change) { return std::pair(change.at, change.kind); });
        }

        // The hits between two readings of a shield say when it lost health, the readings how much.
        void FitHits(std::span<ManaChange> changes, float refill) {
            ManaChange* last = nullptr;
            for (ManaChange& change : changes) {
                if (change.kind != ManaChange::Kind::Read) continue;
                if (last && last->shield->id == change.shield->id) {
                    const std::span<ManaChange> between(last, &change);
                    float taken = 0;
                    for (const ManaChange& each : between)
                        if (each.kind == ManaChange::Kind::Struck) taken += each.share;
                    const float lost = (std::max)((std::min)(last->share + refill * (change.at - last->at), 1.0f) - change.share, 0.0f);
                    for (ManaChange& each : between)
                        if (each.kind == ManaChange::Kind::Struck && taken > 0) each.share *= lost / taken;
                }
                last = &change;
            }
        }

        std::optional<GaugeView> ShieldGauge(const Snapshot& s, const Player& player, const PlayerStreams& streams, const DeviceView& device, float at, bool mayLoad) {
            namespace Parts = MovieArt::ShieldBarParts;
            constexpr float LookBack = 30, NextReading = 2.5f; // Any shield is whole again after the one, and read again within the other.
            HudArt::RequestMovieArt(MovieArt::Art::ShieldBar);
            // UIHudCenter goes with the eyes at a death, and all of the mana is back with the next life.
            const auto alive = LifeStart(s, player, streams, at);
            if (!alive) return std::nullopt;
            const auto recorded = streams.mana.View();
            const float from = (std::max)(*alive, at - LookBack), perSecond = recorded.empty() ? ManaPerSecond(player, streams, at, mayLoad) : 0;
            static std::vector<ManaChange> changes;
            FindManaChanges(s, player, SlotOfPlayer(s, player.id), device.deployable, recorded, *alive, from, at + NextReading, changes);
            FitHits(changes, perSecond * (device.modeMana.empty() ? 1 : device.modeMana.front().lockedShare));
            ShieldMana mana(device, perSecond, from);
            for (const ManaChange& change : changes) {
                if (change.at > at) break;
                mana.Take(change);
            }
            mana.Go(at);

            GaugeView gauge{MovieArt::Art::ShieldBar};
            const bool khan = device.manaShield == ManaShield::Khan;
            if (khan && !recorded.empty()) {
                const auto shotDown = Since(Window(streams.meters.View(), from, at), [](const MeterRecord& each) { return each.meter > 0; });
                mana.broken = shotDown.has_value();
                mana.brokenAt = shotDown.value_or(-FLT_MAX);
            }
            const int look = khan && mana.broken ? 1 : 0;
            if (khan) {
                constexpr float FadeSeconds = 0.1f;
                const float turned = Playback::EaseOut(std::clamp((at - mana.restChanged) / FadeSeconds, 0.0f, 1.0f));
                gauge.alpha = mana.atRest ? 1 - turned : turned;
                if (gauge.alpha <= 0) return std::nullopt;
            }
            gauge.Show({Parts::Frame, look});
            if (mana.broken) gauge.Show({Parts::BrokenSign});
            gauge.Show({Parts::Damage, 0, 1, ShieldWedge(mana.white)});
            float glow = 1;
            if (look) {
                // The broken bar's own clip: 20 frames at 30 a second from 0.8 down to 0.5 and back, 0.8 of it in the picture.
                constexpr float Seconds = 20.0f / 30, Low = 0.5f / 0.8f, Slope = 2.5f;
                const float phase = std::fmod(at - mana.brokenAt, Seconds) / Seconds;
                glow = (std::max)(Low, 1 - (1 - Low) * Slope * (std::min)(phase, 1 - phase));
            }
            gauge.Show({Parts::Shield, look, glow, ShieldWedge(mana.share)});
            return gauge;
        }

        // UIComponent_TorvaldShieldBar, there for all of his life and filled by the shield he wears.
        std::optional<GaugeView> WornShieldGauge(const Snapshot& s, const Player& player, const PlayerStreams& streams, float at) {
            namespace Parts = MovieArt::ShieldBarParts;
            constexpr float WhiteLasts = 2;
            HudArt::RequestMovieArt(MovieArt::Art::ShieldBar);
            const auto alive = LifeStart(s, player, streams, at);
            if (!alive) return std::nullopt;
            const auto shareOf = [](const VitalsRecord& vitals) { return vitals.maxShield ? (std::min)(static_cast<float>(vitals.shield) / static_cast<float>(vitals.maxShield), 1.0f) : 0.0f; };
            const auto vitals = streams.vitals.View();
            float since = (std::max)(*alive, at - WhiteLasts);
            const auto* before = LastAt(vitals, since);
            float share = before ? shareOf(*before) : 0, white = share;
            for (const VitalsRecord& record : Window(vitals, since, at)) {
                white = WhiteAfter(white, share, record.at - since);
                share = shareOf(record);
                since = record.at;
            }
            GaugeView gauge{MovieArt::Art::ShieldBar};
            gauge.Show({Parts::TorvaldFrame});
            gauge.Show({Parts::TorvaldDamage, 0, 1, ShieldWedge(WhiteAfter(white, share, at - since))});
            gauge.Show({Parts::TorvaldShield, 0, 1, ShieldWedge(share)});
            return gauge;
        }

        // UIComponent_DruidMoonJuiceBar: Bar1's mask, hudoverlays' wedge of one degree a frame clockwise from 12 o'clock
        // about the crosshair, stands at frame 192 empty and 350 full, so the crescent fills from its foot up.
        std::optional<GaugeView> MoonlightGauge(const Snapshot& s, const Player& player, const DeviceView& heal, float acting) {
            namespace Parts = MovieArt::MoonlightParts;
            // TgDevice_DruidRMB.m_fMinMoonJuiceToFire; below it the threshold pulses white over its 48 frames at 24 a second.
            constexpr float Least = 0.25f, PulseSeconds = 2, PulseLow = 0.52f;
            constexpr float FadeSeconds = 0.15f;
            const auto wedge = [](float share) {
                constexpr float X = 961, Y = 539, Reach = 160, EmptyFrame = 192, FullFrame = 350;
                return GaugeView::Wedge{X, Y, Reach, 180, EmptyFrame - 1 + (FullFrame - EmptyFrame) * share};
            };
            HudArt::RequestMovieArt(MovieArt::Art::Moonlight);
            const float moonlight = MoonlightAt(s, player, heal, acting);
            GaugeView gauge{MovieArt::Art::Moonlight};
            if (moonlight > Whole) {
                const float missing = (std::max)(Whole - MoonlightAt(s, player, heal, acting - FadeSeconds), 0.0f), filledIn = missing * heal.clip / heal.ammoPerSecond;
                gauge.alpha = 1 - Playback::EaseOut(std::clamp(1 - filledIn / FadeSeconds, 0.0f, 1.0f));
                if (gauge.alpha <= 0) return std::nullopt;
            }
            gauge.Show({Parts::Bar, 0, 1, wedge(moonlight)});
            if (moonlight < Least) {
                const float phase = std::fmod(acting, PulseSeconds) / PulseSeconds;
                gauge.Show({Parts::Threshold, 0, 1 - (1 - PulseLow) * (1 - std::abs(2 * phase - 1)), wedge(Least)});
            }
            return gauge;
        }

        // UIComponent_ShadowUltBar, there for as long as the button is held: the fire comes a pre-hit delay after it is let go.
        std::optional<GaugeView> HoldGauge(const Snapshot& s, const Player& player, const PlayerStreams& streams, const DeviceView& device, float at, float acting) {
            HudArt::RequestMovieArt(MovieArt::Art::HoldBar);
            const auto uses = UsesOf(streams, UltimateEquip);
            const auto next = std::ranges::upper_bound(uses, acting, {}, &AbilityRecord::at);
            if (next == uses.begin()) return std::nullopt;
            const AbilityRecord& use = *std::prev(next);
            // Nothing is recorded of one that a death ends.
            const auto alive = LifeStart(s, player, streams, at);
            if (static_cast<EventCode>(use.code) != EventCode::Start || !alive || use.at < *alive) return std::nullopt;
            if (next != uses.end() && static_cast<EventCode>(next->code) == EventCode::FireNoSim && next->at - device.sightIn <= acting) return std::nullopt;
            constexpr float Left = 796.2f, Width = 318.9f; // The movie's mask over the bar.
            GaugeView gauge{MovieArt::Art::HoldBar};
            gauge.Show({.part = MovieArt::HoldBarParts::Fill, .span = GaugeView::Span{Left, Left + Width * (std::min)((acting - use.at) / device.holdSeconds, 1.0f)}});
            return gauge;
        }

        // UIScene_UIHudVora, by the corruption stacks up to a moment.
        GaugeView StacksGauge(std::span<const MeterRecord> meters, float at) {
            namespace Parts = MovieArt::StackPipsParts;
            constexpr int Most = 5, PartsPerPip = Parts::Pip1 - Parts::Pip0, LastOfPop = 9, ActivatedFrames = 18;
            constexpr float FramesPerSecond = 24, PopSeconds = LastOfPop / FramesPerSecond;
            HudArt::RequestMovieArt(MovieArt::Art::StackPips);
            GaugeView gauge{MovieArt::Art::StackPips};
            const float stacks = meters.back().meter;
            if (stacks >= Most) gauge.Show({Parts::Activated, static_cast<int>(at * FramesPerSecond) % ActivatedFrames});
            for (int pip = 0; pip < Most; ++pip) {
                const bool full = static_cast<float>(pip) < stacks;
                gauge.Show({Parts::Pip0 + PartsPerPip * pip, full ? 1 : 0});
                if (!full) continue;
                float since = 0;
                for (const MeterRecord& record : meters | std::views::reverse) {
                    if (record.meter <= static_cast<float>(pip) || since >= PopSeconds) break;
                    since = (std::min)(at - record.at, PopSeconds);
                }
                gauge.Show({Parts::Pop0 + PartsPerPip * pip, static_cast<int>(since * FramesPerSecond)});
            }
            return gauge;
        }

        // A reading that runs down between two records.
        float RunningAt(std::span<const MeterRecord> meters, float at, float MeterRecord::* value) {
            const auto next = std::ranges::upper_bound(meters, at, {}, &MeterRecord::at);
            const MeterRecord& last = *std::prev(next);
            if (next == meters.end() || (*next).*value <= 0 || (*next).*value > last.*value) return last.*value;
            return std::lerp(last.*value, (*next).*value, (at - last.at) / (next->at - last.at));
        }

        // UIHudImani: her mana, white while her next shot is free, and in its place the time left while she is her dragon.
        std::optional<GaugeView> ManaGauge(const PlayerStreams& streams, std::span<const MeterRecord> meters, float at) {
            namespace Parts = MovieArt::ManaBarParts;
            HudArt::RequestMovieArt(MovieArt::Art::ManaBar);
            GaugeView gauge{MovieArt::Art::ManaBar};
            if (const auto dragonSince = Since(meters, [](const MeterRecord& each) { return each.meter > 0; })) {
                // Its mask, turned by half, stands at frame 26 empty and 155 full.
                constexpr float X = 960, Y = 535, Reach = 237, Empty = 205, Full = 334;
                const float share = RunningAt(streams.meters.View(), at, &MeterRecord::meter) / LastAt(meters, *dragonSince)->meter;
                gauge.Show({Parts::DragonTrough});
                gauge.Show({Parts::Dragon, 0, 1, GaugeView::Wedge{X, Y, Reach, 180, Empty + (Full - Empty) * share}});
                return gauge;
            }

            const auto* mana = LastAt(streams.mana.View(), at);
            if (!mana) return std::nullopt;
            // Bar1's mask, turned back by a quarter, goes to frame 220 and one on for each of her 100 mana. The free shot
            // (TgPawn_Imani.m_fClearcastDuration) takes the bar down in as many steps.
            constexpr float X = 960.1f, Y = 542.5f, Reach = 160, Empty = 129, Steps = 100, FreeSeconds = 20;
            const auto freeSince = Since(meters, [](const MeterRecord& each) { return each.meter2 > 0; });
            const float filled = freeSince ? Steps * (std::max)(1 - (at - *freeSince) / FreeSeconds, 0.0f) : mana->mana;
            gauge.Show({Parts::Trough});
            if (filled > 0) gauge.Show({freeSince ? Parts::Free : Parts::Mana, 0, 1, GaugeView::Wedge{X, Y, Reach, 90, Empty + filled}});
            return gauge;
        }

        constexpr float MovieFrames = 24;   // A second of hud.hudoverlays.
        constexpr std::size_t Ultimate = 3; // As ChampionMoves::AbilityChains.
        constexpr int UltimateShots = 3;

        // When the shots of an ultimate left that a device of its own fires, FLT_MAX for those still to come.
        std::array<float, UltimateShots> UltimateShotsFired(const FightPose::Doings& doings, float from, float to) {
            std::array<float, UltimateShots> fired;
            fired.fill(FLT_MAX);
            std::size_t shots = 0;
            bool started = false; // A shot's fire can be recorded twice.
            for (const FlashRecord& event : Window(doings.flash, from, to)) {
                if (event.player != doings.slot || event.slot != ChampionMoves::SupportEquipSlot) continue;
                const auto code = static_cast<EventCode>(event.code);
                if (code == EventCode::Start) started = true;
                if (code != EventCode::Fire && code != EventCode::FireNoSim) continue;
                if (started && shots < fired.size()) fired[shots++] = event.at;
                started = false;
            }
            return fired;
        }

        // UIHudSaati: a pip for every ten of her mana, and in her ultimate (TgDevice_WallBang) its three shots.
        GaugeView PipsGauge(const Snapshot& s, const Player& player, std::span<const ManaRecord> mana, float at, float acting) {
            namespace Parts = MovieArt::ManaPipsParts;
            constexpr int Pips = 8, PartsPerPip = Parts::Pip1 - Parts::Pip0, LastOfPop = 19;
            constexpr float PerPip = 10;
            constexpr int PartsPerShot = Parts::Shot1 - Parts::Shot0, LastOfMove = 11, LastOfFired = 14;
            HudArt::RequestMovieArt(MovieArt::Art::ManaPips);
            GaugeView gauge{MovieArt::Art::ManaPips};

            const auto doings = DoingsOf(s, player.id);
            const auto use = FightPose::LatestUse(doings, Ultimate, acting);
            const float shown = use ? FightPose::FirstFireOf(doings.abilities[Ultimate], *use, acting) : FLT_MAX;
            const bool fires = shown <= acting, over = fires && acting >= use->end;
            const auto frameSince = [acting](float since) { return static_cast<int>((acting - since) * MovieFrames); };

            // SaatiPips fades out over its frames 1 to 5 as the shots come, and in again likewise.
            float pipsAlpha = 1;
            if (fires) {
                const float faded = std::clamp(static_cast<float>(frameSince(over ? use->end : shown) - 1) / 4, 0.0f, 1.0f);
                pipsAlpha = over ? faded : 1 - faded;
            }
            const auto upTo = Window(mana, 0, at);
            for (int pip = 0; pip < Pips && pipsAlpha > 0; ++pip) {
                const float fullAt = PerPip * static_cast<float>(pip + 1);
                const bool full = !upTo.empty() && upTo.back().mana >= fullAt;
                gauge.Show({Parts::Pip0 + PartsPerPip * pip, full ? 1 : 0, pipsAlpha});
                if (!full) continue;
                float since = 0;
                for (const ManaRecord& record : upTo | std::views::reverse) {
                    if (record.mana < fullAt || since >= LastOfPop / MovieFrames) break;
                    since = at - record.at;
                }
                gauge.Show({Parts::Pop0 + PartsPerPip * pip, (std::min)(static_cast<int>(since * MovieFrames), LastOfPop), pipsAlpha});
            }

            if (!fires || (over && frameSince(use->end) > LastOfMove)) return gauge;
            const auto fired = UltimateShotsFired(doings, shown, acting);
            for (int shot = 0; shot < UltimateShots; ++shot) {
                const auto part = [&](int which, int frame = 0) { gauge.Show({which + PartsPerShot * shot, frame}); };
                // The last one goes first.
                const float spent = fired[static_cast<std::size_t>(UltimateShots - 1 - shot)];
                if (over) {
                    part(Parts::Gone0, frameSince(use->end));
                } else if (spent <= acting) {
                    part(Parts::Spent0);
                    part(Parts::Fired0, (std::min)(frameSince(spent), LastOfFired));
                } else if (fired.front() > acting) {
                    part(Parts::Come0, (std::min)(frameSince(shown), LastOfMove));
                } else {
                    part(Parts::Shot0);
                }
            }
            return gauge;
        }

        // UIHudAtlas, for as long as his ultimate waits for its shots (TgDevice_AtlasBarrage.UpdateHud).
        std::optional<GaugeView> ShotsGauge(const Snapshot& s, const Player& player, const DeviceView& device, float acting) {
            namespace Parts = MovieArt::AtlasUltParts;
            HudArt::RequestMovieArt(MovieArt::Art::AtlasUlt);
            const auto doings = DoingsOf(s, player.id);
            const auto use = FightPose::LatestUse(doings, Ultimate, acting);
            const float shown = use && acting < use->end ? FightPose::FirstFireOf(doings.abilities[Ultimate], *use, acting) : FLT_MAX;
            if (shown > acting) return std::nullopt;
            GaugeView gauge{MovieArt::Art::AtlasUlt};
            const auto fired = UltimateShotsFired(doings, shown, acting);
            // The last one goes first.
            for (int shot = 0; shot < UltimateShots; ++shot)
                gauge.Show({Parts::Shot0 + shot, fired[static_cast<std::size_t>(UltimateShots - 1 - shot)] <= acting ? 1 : 0});
            // The ring's mask stands at frame 2 empty and 360 full.
            constexpr float X = 961, Y = 534, Reach = 75, Empty = 1, Full = 359;
            const float left = device.sightOut > 0 ? (std::max)(1 - (acting - shown) / device.sightOut, 0.0f) : 0;
            gauge.Show({Parts::Time, 0, 1, GaugeView::Wedge{X, Y, Reach, 0, std::lerp(Empty, Full, left)}});
            return gauge;
        }

        // UIHudTiberius, only in his ultimate: his throws, those left each in a ring that the time left keeps.
        std::optional<GaugeView> ThrowsGauge(const PlayerStreams& streams, const MeterRecord& meter, float at) {
            namespace Parts = MovieArt::ThrowsParts;
            constexpr int Most = 5, PartsPerThrow = Parts::Light1 - Parts::Light0, LightFrames = 24, FramesKept = 6;
            constexpr float Reach = 46, Degrees = 359;
            constexpr std::array<std::pair<float, float>, Most> Middles{{{694.5f, 436.4f}, {648.5f, 476.4f}, {629.5f, 540}, {647.5f, 603.4f}, {695.5f, 646.4f}}};
            HudArt::RequestMovieArt(MovieArt::Art::Throws);
            if (meter.meter <= 0) return std::nullopt;
            GaugeView gauge{MovieArt::Art::Throws};
            const int most = (std::min)(static_cast<int>(meter.most), Most), thrown = most - static_cast<int>(meter.meter);
            const int light = static_cast<int>(at * MovieFrames) % LightFrames / FramesKept * FramesKept;
            const float left = RunningAt(streams.meters.View(), at, &MeterRecord::meter2);
            for (int each = 0; each < most; ++each) {
                const int parts = PartsPerThrow * each;
                if (each < thrown) {
                    gauge.Show({Parts::Thrown0 + parts});
                    continue;
                }
                const auto& [x, y] = Middles[static_cast<std::size_t>(each)];
                const GaugeView::Wedge ring{x, y, Reach, 0, Degrees * left};
                if (each == 0) gauge.Show({Parts::SecondLight, light});
                gauge.Show({Parts::Light0 + parts, light});
                gauge.Show({Parts::Ring0 + parts, light, 1, ring});
                gauge.Show({Parts::Edge0 + parts, 0, 1, ring});
                gauge.Show({Parts::Blade0 + parts});
            }
            return gauge;
        }

        // UIHudMoji's and UIHudYagorath's rounds of the spray, hidden while it is full.
        std::optional<GaugeView> SprayGauge(const Snapshot& s, const Player& player, const PlayerStreams& streams, MovieArt::Art art, float at, float acting) {
            namespace Parts = MovieArt::SprayBarParts;
            constexpr float PulseSeconds = 2, PulseLow = 0.52f, FadeSeconds = 0.15f;
            constexpr int BubbleFrames = 25, FireFrames = 8;
            // Bar1's mask, a quarter on, stands at frame 183 empty and 357 full.
            const auto wedge = [](float share) {
                constexpr float X = 962, Y = 487, Reach = 160, Empty = 272, Full = 446;
                return GaugeView::Wedge{X, Y, Reach, 180, Empty + (Full - Empty) * share};
            };
            HudArt::RequestMovieArt(art);
            const auto states = streams.state.View();
            const auto* state = LastAt(states, at);
            const int weapon = WeaponAt(streams.shots.View(), acting), magazine = MagazineAt(states, weapon, at);
            if (!state || magazine <= 0) return std::nullopt;
            const auto doings = DoingsOf(s, player.id);
            const auto share = [magazine](int rounds) { return static_cast<float>(rounds) / static_cast<float>(magazine); };
            const float left = share(FightPose::AmmoAt(doings, acting, magazine, ChampionAssets::ReadDeviceView(weapon)->modeAmmo).value_or(state->ammo));

            GaugeView gauge{art};
            float shown = 1;
            if (left > Whole) {
                float fullSince = at;
                for (const PlayerStateRecord& record : states.first(static_cast<std::size_t>(state - states.data()) + 1) | std::views::reverse) {
                    if (share(record.ammo) <= Whole || at - fullSince >= FadeSeconds) break;
                    fullSince = record.at;
                }
                shown = 1 - Playback::EaseOut(std::clamp((at - fullSince) / FadeSeconds, 0.0f, 1.0f));
            }
            const bool yagorath = art == MovieArt::Art::AcidJuice;
            if (shown > 0) {
                // Moji's movie masks what pulses at a tenth, Yagorath's not at all.
                constexpr float Least = 0.1f;
                const float phase = std::fmod(acting, PulseSeconds) / PulseSeconds;
                const GaugeView::Wedge filled = wedge(left);
                gauge.Show({Parts::Backdrop, 0, shown});
                gauge.Show({Parts::Threshold, 0, shown * (1 - (1 - PulseLow) * (1 - std::abs(2 * phase - 1))), yagorath ? std::nullopt : std::optional(wedge(Least))});
                gauge.Show({Parts::Bar, 0, shown, filled});
                gauge.Show({Parts::Bubbles, static_cast<int>(acting * MovieFrames) % BubbleFrames, shown, filled});
            }
            // TgDevice_YagorathUlt sets TgPawn_Yagorath.m_bShowUltUI for as long as it fires.
            if (const auto use = yagorath ? FightPose::LatestUse(doings, Ultimate, acting) : std::nullopt; use && acting < use->end) gauge.Show({Parts::UltFire, static_cast<int>(acting * MovieFrames) % FireFrames});
            return gauge.count ? std::optional(gauge) : std::nullopt;
        }
    } // namespace

    std::optional<GaugeView> GaugeAt(const Snapshot& s, const Player& player, double clock, bool mayLoad) {
        constexpr std::size_t LoadoutUltimate = 1, LoadoutAltFire = 4;
        const PlayerStreams* streams = s.StreamsOf(player.id);
        if (!streams) return std::nullopt;
        const auto at = static_cast<float>(clock), acting = static_cast<float>(clock + ActionsLead(s, player.id));
        const auto meters = Window(streams->meters.View(), 0, at);
        switch (meters.empty() ? MeterKind::None : static_cast<MeterKind>(meters.back().kind)) {
            case MeterKind::Vora:
                return StacksGauge(meters, at);
            case MeterKind::Imani:
                return ManaGauge(*streams, meters, at);
            case MeterKind::Tiberius:
                return ThrowsGauge(*streams, meters.back(), at);
            default:
                break;
        }
        if (const auto mana = streams->mana.View(); !mana.empty()) {
            if (player.champion == "Saati") return PipsGauge(s, player, mana, at, acting);
            if (player.champion == "Moji") return SprayGauge(s, player, *streams, MovieArt::Art::FamiliarSpray, at, acting);
            if (player.champion == "Yagorath") return SprayGauge(s, player, *streams, MovieArt::Art::AcidJuice, at, acting);
        }
        if (player.champion == "Torvald") return WornShieldGauge(s, player, *streams, at);
        const auto devices = HudArt::DevicesOf(player.profile);
        const DeviceView altFire = DeviceAt(*streams, AltFireEquip, LoadoutAltFire, devices.altFire, at, mayLoad);
        if (altFire.manaShield != ManaShield::None) return ShieldGauge(s, player, *streams, altFire, at, mayLoad);
        if (altFire.moonlight && altFire.clip > 0) return MoonlightGauge(s, player, altFire, acting);
        const DeviceView ultimate = DeviceAt(*streams, UltimateEquip, LoadoutUltimate, devices.ultimate, acting, mayLoad);
        if (ultimate.holdSeconds > 0) return HoldGauge(s, player, *streams, ultimate, at, acting);
        if (ultimate.overlay == MovieArt::Art::AtlasUlt) return ShotsGauge(s, player, ultimate, acting);
        return std::nullopt;
    }

} // namespace MatchLedger::Ui::Detail
