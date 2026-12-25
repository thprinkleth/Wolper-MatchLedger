#include "Ui/MatchLedgerUiFightScene.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <optional>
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
                Lowered,
                Raised
            };

            float at = 0;
            Kind kind = Kind::Read;
            float share = 0; // Of the most mana: what was read, or what a hit took.
            const DeployableRecord* shield = nullptr;
            std::uint8_t mode = 0;
        };

        // The mana of a shield's owner and what their gauge shows of it, from one change to the next.
        class ShieldMana {
        public:
            ShieldMana(const DeviceView& device, float perSecond, float from) : device_(device), perSecond_(perSecond), at_(from) {}

            void Go(float to) {
                // UIComponent_ShieldBar's m_fDamageInterpSpeed and m_fMinDamageInterpSpeed.
                constexpr float WhiteFalls = 4.5f, WhiteFallsLeast = 0.1f;
                while (at_ < to) {
                    const auto [rate, until] = Refill();
                    const float end = (std::min)(to, until), before = share;
                    share = (std::min)(share + rate * (end - at_), 1.0f);
                    constexpr float Beyond = WhiteFallsLeast / WhiteFalls;
                    white = (std::max)(share, share + (white - share + Beyond) * std::exp(-WhiteFalls * (end - at_)) - Beyond);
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
                        if (up_) loweredAt_ = change.at;
                        up_ = false;
                        break;
                    case ManaChange::Kind::Read:
                        // One raised before the first change is up until it is lowered.
                        if (!up_ && loweredAt_ > 0) break;
                        up_ = true;
                        share = change.share;
                        break;
                    case ManaChange::Kind::Struck:
                        if (!up_) break;
                        share = (std::max)(share - change.share, 0.0f);
                        if (share > 0) break;
                        broken = true;
                        brokenAt = change.at;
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

        constexpr std::uint8_t AltFireEquip = 16;

        // Which device a player's alternate fire is at a moment.
        int AltFireAt(const Player& player, const PlayerStreams& streams, float at) {
            constexpr std::size_t LoadoutAltFire = 4;
            if (const auto* recorded = LastAt(streams.abilities[static_cast<std::size_t>(AbilityIndex(AltFireEquip))].View(), at)) return recorded->device;
            const auto* loadout = LastAt(streams.loadout.View(), at);
            return loadout && loadout->devices[LoadoutAltFire] > 0 ? loadout->devices[LoadoutAltFire] : HudArt::DevicesOf(player.profile).altFire;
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
                const DeviceView view = ChampionAssets::ReadDeviceView(device);
                refill += view.manaRefill * static_cast<float>(levels) / 100;
                most += view.mostMana * static_cast<float>(levels) / 100;
            };
            for (std::size_t card = 0; card < std::size(loadout->cards); ++card)
                add(loadout->cards[card], loadout->cardLevels[card]);
            add(loadout->talent, 1);
            return plain * refill / most;
        }

        // What happened to a player's shield and its mana from a moment on until another, the oldest first.
        void FindManaChanges(const Snapshot& s, const Player& player, int slot, int shield, float from, float to, std::vector<ManaChange>& changes) {
            constexpr double Near = 250; // Half of a shield's diagonal, and what it moves until it is listed again.
            using Kind = ManaChange::Kind;
            const Streams& streams = *s.streams;
            changes.clear();
            const auto entries = streams.Deployables().View();
            for (const ListIndexRecord& list : Window(streams.DeployableIndex().View(), from, to)) {
                const auto listed = EntriesOf(list, entries);
                const auto found = std::ranges::find_if(listed, [&](const DeployableRecord& entry) { return entry.type == shield && entry.owner == slot && entry.maxHealth > 0; });
                if (found != listed.end()) changes.push_back({list.at, Kind::Read, static_cast<float>(found->health) / static_cast<float>(found->maxHealth), &*found});
            }

            // The recording doesn't say which shield a hit struck.
            const std::size_t readings = changes.size();
            for (const CombatRecord& hit : Window(streams.Combat().View(), from, to)) {
                if (hit.target != NoStreamPlayer || !(hit.flags & CombatShieldHit) || !HitCode(hit) || KnownPlayer(s, PlayerOfSlot(s, hit.source)).team == player.team) continue;
                const auto next = static_cast<std::size_t>(std::ranges::lower_bound(changes.begin(), changes.begin() + static_cast<std::ptrdiff_t>(readings), hit.at, {}, &ManaChange::at) - changes.begin());
                for (std::size_t reading = next ? next - 1 : 0; reading < (std::min)(next + 1, readings); ++reading) {
                    const DeployableRecord& at = *changes[reading].shield;
                    if (std::hypot(hit.x - at.x, hit.y - at.y, hit.z - at.z) > Near) continue;
                    changes.push_back({hit.at, Kind::Struck, hit.amount / static_cast<float>(at.maxHealth)});
                    break;
                }
            }

            for (const FlashRecord& event : Window(streams.OwnFlash(static_cast<std::uint8_t>(slot)), from, to)) {
                if (event.slot != AltFireEquip) continue;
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
            const auto life = std::ranges::find_if(player.lives, [at](const Life& each) { return each.start <= at && at <= each.end; });
            if (life == player.lives.end()) return std::nullopt;
            const float from = (std::max)(static_cast<float>(life->start), at - LookBack), perSecond = ManaPerSecond(player, streams, at, mayLoad);
            static std::vector<ManaChange> changes;
            FindManaChanges(s, player, SlotOfPlayer(s, player.id), device.deployable, from, at + NextReading, changes);
            FitHits(changes, perSecond * (device.modeMana.empty() ? 1 : device.modeMana.front().lockedShare));
            ShieldMana mana(device, perSecond, from);
            for (const ManaChange& change : changes) {
                if (change.at > at) break;
                mana.Take(change);
            }
            mana.Go(at);

            // The masks stand at frame 211 empty and 329 full, a degree a frame clockwise from 12 o'clock.
            const auto wedge = [](float share) {
                constexpr float X = 946.4f, Y = 540.2f, Reach = 75, Empty = 210, Full = 328;
                return GaugeView::Wedge{X, Y, Reach, 180, Empty + std::round((Full - Empty) * share)};
            };
            GaugeView gauge{MovieArt::Art::ShieldBar};
            const bool khan = device.manaShield == ManaShield::Khan;
            const int look = khan && mana.broken ? 1 : 0;
            if (khan) {
                constexpr float FadeSeconds = 0.1f;
                const float turned = Playback::EaseOut(std::clamp((at - mana.restChanged) / FadeSeconds, 0.0f, 1.0f));
                gauge.alpha = mana.atRest ? 1 - turned : turned;
                if (gauge.alpha <= 0) return std::nullopt;
            }
            gauge.Show({Parts::Frame, look});
            if (mana.broken) gauge.Show({Parts::BrokenSign});
            gauge.Show({Parts::Damage, 0, 1, wedge(mana.white)});
            float glow = 1;
            if (look) {
                // The broken bar's own clip: 20 frames at 30 a second from 0.8 down to 0.5 and back, 0.8 of it in the picture.
                constexpr float Seconds = 20.0f / 30, Low = 0.5f / 0.8f, Slope = 2.5f;
                const float phase = std::fmod(at - mana.brokenAt, Seconds) / Seconds;
                glow = (std::max)(Low, 1 - (1 - Low) * Slope * (std::min)(phase, 1 - phase));
            }
            gauge.Show({Parts::Shield, look, glow, wedge(mana.share)});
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
    } // namespace

    std::optional<GaugeView> GaugeAt(const Snapshot& s, const Player& player, double clock, bool mayLoad) {
        const PlayerStreams* streams = s.StreamsOf(player.id);
        if (!streams) return std::nullopt;
        const auto at = static_cast<float>(clock);
        const int altFire = AltFireAt(player, *streams, at);
        if (altFire <= 0) return std::nullopt;
        if (mayLoad) ChampionAssets::RequestDeviceViews({&altFire, 1});
        const DeviceView device = ChampionAssets::ReadDeviceView(altFire);
        if (device.manaShield != ManaShield::None) return ShieldGauge(s, player, *streams, device, at, mayLoad);
        if (device.moonlight && device.clip > 0) return MoonlightGauge(s, player, device, static_cast<float>(clock + ActionsLead(s, player.id)));
        return std::nullopt;
    }

} // namespace MatchLedger::Ui::Detail
