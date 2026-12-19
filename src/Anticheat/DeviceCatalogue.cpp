#include "Anticheat/DeviceCatalogue.h"

#include <algorithm>
#include <cstddef>
#include <iterator>

namespace LocalAnticheat::DeviceCatalogue {
    namespace {
        constexpr Entry kDevices[] = {
#define WOLPER_DEVICE(id, name, category, champion, description) {id, name, category, champion, description},
#include "Anticheat/DeviceCatalogueData.inc"

#undef WOLPER_DEVICE
        };

        constexpr bool IsSortedById() {
            for (std::size_t index = 1; index < std::size(kDevices); ++index) {
                if (kDevices[index - 1].id >= kDevices[index].id) return false;
            }
            return true;
        }

        static_assert(std::size(kDevices) > 0, "DeviceCatalogueData.inc is empty");
        static_assert(IsSortedById(), "DeviceCatalogueData.inc must hold ascending, unique device ids");
    } // namespace

    const Entry* Find(const int deviceId) {
        if (deviceId <= 0) return nullptr;

        const auto found = std::lower_bound(std::begin(kDevices), std::end(kDevices), deviceId, [](const Entry& entry, const int id) { return entry.id < id; });
        return found != std::end(kDevices) && found->id == deviceId ? found : nullptr;
    }

    std::string_view NameFor(const int deviceId) {
        const Entry* const entry = Find(deviceId);
        return entry ? entry->name : std::string_view{};
    }

    std::span<const Entry> Entries() {
        return kDevices;
    }
} // namespace LocalAnticheat::DeviceCatalogue
