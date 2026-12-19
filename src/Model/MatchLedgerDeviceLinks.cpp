#include "Model/MatchLedgerDeviceLinks.h"

#include <algorithm>
#include <iterator>

namespace MatchLedger::DeviceLinks {
    namespace {
        // Mode -1 stands for every mode of the device.
        struct DeviceLink {
            int device, mode, slot;
        };

        struct SummonLink {
            int bot, slot;
        };

        struct ChampionLink {
            std::string_view champion;
            int equip, slot;
        };

        constexpr DeviceLink kDevices[] = {
#define WOLPER_DEVICE_LINK(device, mode, slot) {device, mode, slot},
#define WOLPER_SUMMON_LINK(bot, slot)
#define WOLPER_CHAMPION_LINK(champion, equip, slot)
#include "Model/DeviceLinksData.inc"
#undef WOLPER_DEVICE_LINK
#undef WOLPER_SUMMON_LINK
#undef WOLPER_CHAMPION_LINK
        };

        constexpr SummonLink kSummons[] = {
#define WOLPER_DEVICE_LINK(device, mode, slot)
#define WOLPER_SUMMON_LINK(bot, slot) {bot, slot},
#define WOLPER_CHAMPION_LINK(champion, equip, slot)
#include "Model/DeviceLinksData.inc"
#undef WOLPER_DEVICE_LINK
#undef WOLPER_SUMMON_LINK
#undef WOLPER_CHAMPION_LINK
        };

        constexpr ChampionLink kChampions[] = {
#define WOLPER_DEVICE_LINK(device, mode, slot)
#define WOLPER_SUMMON_LINK(bot, slot)
#define WOLPER_CHAMPION_LINK(champion, equip, slot) {champion, equip, slot},
#include "Model/DeviceLinksData.inc"
#undef WOLPER_DEVICE_LINK
#undef WOLPER_SUMMON_LINK
#undef WOLPER_CHAMPION_LINK
        };

        constexpr bool SortedByDevice() {
            for (std::size_t index = 1; index < std::size(kDevices); ++index)
                if (kDevices[index - 1].device > kDevices[index].device) return false;
            return true;
        }

        static_assert(SortedByDevice(), "DeviceLinksData.inc must list devices in ascending order");
    } // namespace

    int AbilitySlot(int device, int mode, int slot) {
        const auto first = std::lower_bound(std::begin(kDevices), std::end(kDevices), device, [](const DeviceLink& link, int id) { return link.device < id; });
        for (auto link = first; link != std::end(kDevices) && link->device == device; ++link)
            if (link->mode < 0 || link->mode == mode) return link->slot;
        return slot;
    }

    int SummonAbilitySlot(int bot) {
        const auto found = std::find_if(std::begin(kSummons), std::end(kSummons), [bot](const SummonLink& link) { return link.bot == bot; });
        return found == std::end(kSummons) ? 0 : found->slot;
    }

    int ChampionAbilitySlot(std::string_view champion, int slot) {
        const auto found = std::find_if(std::begin(kChampions), std::end(kChampions), [&](const ChampionLink& link) { return link.equip == slot && link.champion == champion; });
        return found == std::end(kChampions) ? slot : found->slot;
    }
} // namespace MatchLedger::DeviceLinks
