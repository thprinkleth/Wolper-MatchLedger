#include "Model/MatchLedgerHealSources.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>
#include "Model/MatchLedgerDeviceLinks.h"

namespace MatchLedger {
    namespace {
        constexpr int Always = 0;
        constexpr int OwnKillOrAssist = -1;

        struct Source {
            int device;
            int trigger;
            int slot;
            double window;
            double size;
        };

        struct Scale {
            int talent;
            int device;
            double factor;
        };

        struct Mark {
            int device;
            int group;
        };

        // Each pass defines the one macro it reads; HealSourcesData.inc leaves the others empty and undefines all.
        constexpr Source kSources[] = {
#define WOLPER_HEAL_SOURCE(device, trigger, slot, window, size) {device, trigger, slot, window, size},
#include "Model/HealSourcesData.inc"
        };

        constexpr Scale kScales[] = {
#define WOLPER_HEAL_SCALE(talent, device, factor) {talent, device, factor},
#include "Model/HealSourcesData.inc"
        };

        constexpr Mark kMarks[] = {
#define WOLPER_HEAL_MARK(device, group) {device, group},
#include "Model/HealSourcesData.inc"
        };

        constexpr int kTargeted[] = {
#define WOLPER_HEAL_TARGETED(device) device,
#include "Model/HealSourcesData.inc"
        };

        struct Candidate {
            const Source* source = nullptr;
            double since = 0;
            // How far the heal's size is from the source's (log); none for a source without a size.
            std::optional<double> miss;
        };

        // A heal this far from a source's usual size (healing bonuses, Anti-Heal) cannot be that source's.
        constexpr double SmallestShare = 0.35;
        constexpr double LargestShare = 2.2;
        // Another open source whose size is at most this much further (log) could as well have made the heal. In the
        // saved matches it kept the right source among the alternatives for every Mal'Damba heal whose size names it.
        constexpr double AlikeMiss = 0.12;
        // A heal this far (log) from even the nearest size was changed by Anti-Heal or a healing bonus, which can make
        // one source's heal look like another's, so every open source could have made it.
        constexpr double OffSize = 0.2;

        constexpr int TriggerIndex(int slot) {
            for (std::size_t index = 0; index < HealSources::TriggerSlots.size(); ++index)
                if (static_cast<int>(HealSources::TriggerSlots[index]) == slot) return static_cast<int>(index);
            return -1;
        }

        constexpr bool TriggersKnown() {
            for (const auto& source : kSources)
                if (source.trigger != Always && source.trigger != OwnKillOrAssist && TriggerIndex(source.trigger) < 0) return false;
            return true;
        }

        constexpr bool SlotsFitAlternatives() {
            for (const auto& source : kSources)
                if (source.slot <= 0 || source.slot >= 64) return false;
            return true;
        }

        static_assert(TriggersKnown(), "every HealSourcesData.inc trigger must be one of HealSources::TriggerSlots");
        static_assert(SlotsFitAlternatives(), "HealSources::Resolution::alternatives holds a bit per slot below 64");

        // The nearest size decides; without sizes, the latest trigger. A source without a size could have made any heal.
        HealSources::Resolution Decide(std::span<const Candidate> fits) {
            if (fits.empty()) return {};
            if (fits.size() == 1) return {fits.front().source->slot};

            const Candidate* best = nullptr;
            for (const auto& candidate : fits)
                if (candidate.miss && (!best || *candidate.miss < *best->miss)) best = &candidate;
            const bool bySize = best != nullptr;
            if (!bySize) {
                for (const auto& candidate : fits)
                    if (!best || candidate.since < best->since) best = &candidate;
            }

            HealSources::Resolution resolution{best->source->slot};
            for (const auto& candidate : fits) {
                if (candidate.source->slot == best->source->slot) continue;
                if (!bySize || !candidate.miss || *best->miss > OffSize || *candidate.miss - *best->miss <= AlikeMiss) resolution.alternatives |= std::uint64_t{1} << candidate.source->slot;
            }
            return resolution;
        }

        double ScaledSize(const Source& source, std::span<const int> equipped) {
            double size = source.size;
            for (const auto& scale : kScales)
                if (scale.device == source.device && std::find(equipped.begin(), equipped.end(), scale.talent) != equipped.end()) size *= scale.factor;
            return size;
        }

        bool Targeted(int device) {
            return std::find(std::begin(kTargeted), std::end(kTargeted), device) != std::end(kTargeted);
        }

        bool LacksMark(int device, std::span<const int> effects) {
            bool hasMarks = false;
            for (const auto& mark : kMarks) {
                if (mark.device != device) continue;
                if (std::find(effects.begin(), effects.end(), mark.group) != effects.end()) return false;
                hasMarks = true;
            }
            return hasMarks;
        }

        std::optional<double> LatestBy(std::span<const double> times, double at) {
            std::optional<double> latest;
            for (const double time : times)
                if (time <= at && (!latest || time > *latest)) latest = time;
            return latest;
        }
    } // namespace

    void HealSources::Clear() {
        players_.clear();
    }

    void HealSources::Use(int player, unsigned slot, double at) {
        if (const int index = TriggerIndex(static_cast<int>(slot)); index >= 0) Get(player).uses[static_cast<std::size_t>(index)].Add(at);
    }

    void HealSources::Cast(int player, unsigned slot, double at, int target) {
        if (const int index = TriggerIndex(static_cast<int>(slot)); index >= 0) Get(player).casts[static_cast<std::size_t>(index)].Add({at, target});
    }

    bool HealSources::CastOnOthersOnly(const Player& player, int castSlot, double window, const Heal& heal) const {
        const int index = TriggerIndex(castSlot);
        if (index < 0) return false;

        bool cast = false;
        for (const auto& each : player.casts[static_cast<std::size_t>(index)].Kept()) {
            if (each.at > heal.at + LateUse || heal.at - each.at > window) continue;
            if (!each.target || each.target == heal.recipient) return false;
            cast = true;
        }
        return cast;
    }

    bool HealSources::HasTwin(const Player& player, const Heal& heal) const {
        constexpr double SameMoment = 0.05;
        constexpr double SameAmount = 0.5;
        if (!(heal.requested > 0)) return false;
        for (const auto& other : player.heals.Kept())
            if (other.recipient != heal.recipient && std::abs(other.at - heal.at) <= SameMoment && std::abs(other.requested - heal.requested) <= SameAmount) return true;
        return false;
    }

    void HealSources::KillOrAssist(int player, double at) {
        Get(player).kills.Add(at);
    }

    void HealSources::Healed(int healer, int recipient, double at, double requested) {
        Get(healer).heals.Add({at, recipient, requested});
    }

    HealSources::Resolution HealSources::Resolve(const Heal& heal, std::span<const int> equipped) const {
        if (heal.summonBot) {
            if (const int slot = DeviceLinks::SummonAbilitySlot(heal.summonBot); slot > 0) return {slot};
        }

        const Player* const player = Find(heal.healer);
        std::array<Candidate, std::size(kSources)> candidates{};
        std::size_t count = 0;
        for (const auto& source : kSources) {
            if (std::find(equipped.begin(), equipped.end(), source.device) == equipped.end()) continue;

            double since = std::numeric_limits<double>::infinity();
            if (source.trigger != Always) {
                if (!player) continue;
                const auto& recent = source.trigger == OwnKillOrAssist ? player->kills : player->uses[static_cast<std::size_t>(TriggerIndex(source.trigger))];
                const auto latest = LatestBy(recent.Kept(), heal.at + LateUse);
                if (!latest || heal.at - *latest > source.window) continue;
                since = heal.at - *latest;
            }

            const double size = ScaledSize(source, equipped);
            const bool sized = size > 0 && heal.requested > 0;
            const double share = sized ? heal.requested / size : 1.0;
            if (share < SmallestShare || share > LargestShare) continue;
            candidates[count++] = {&source, since, sized ? std::optional(std::abs(std::log(share))) : std::nullopt};
        }

        const auto fits = std::span(candidates).first(count);
        const Resolution resolution = Decide(fits);
        if (!player) return resolution;

        // A heal drops the sources it cannot be, unless that would drop them all: one that heals a single player cannot
        // have made a heal another player got alike at the same moment. An unsure heal also drops those whose mark the
        // recipient lacks, and single-player ones cast only on someone else.
        const bool unsure = resolution.alternatives != 0;
        const bool twin = HasTwin(*player, heal);
        if (!unsure && !twin) return resolution;
        const auto ruledOut = [&](const Source& source) {
            if (Targeted(source.device) && twin) return true;
            if (!unsure) return false;
            if (heal.recipientEffects && LacksMark(source.device, *heal.recipientEffects)) return true;
            if (!Targeted(source.device)) return false;
            const bool always = source.trigger == Always;
            return CastOnOthersOnly(*player, always ? source.slot : source.trigger, always ? std::numeric_limits<double>::infinity() : source.window, heal);
        };
        std::size_t kept = 0;
        for (const auto& candidate : fits)
            if (!ruledOut(*candidate.source)) candidates[kept++] = candidate;
        if (kept == 0 || kept == fits.size()) return resolution;
        return Decide(std::span(candidates).first(kept));
    }

    HealSources::Player& HealSources::Get(int id) {
        const auto found = std::find_if(players_.begin(), players_.end(), [id](const Player& p) { return p.id == id; });
        if (found != players_.end()) return *found;
        players_.push_back({id});
        return players_.back();
    }

    const HealSources::Player* HealSources::Find(int id) const {
        const auto found = std::find_if(players_.begin(), players_.end(), [id](const Player& p) { return p.id == id; });
        return found == players_.end() ? nullptr : &*found;
    }
} // namespace MatchLedger
