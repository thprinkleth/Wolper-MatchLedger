#pragma once

#include <span>
#include <string_view>

namespace LocalAnticheat::DeviceCatalogue {
    // One row of the generated device table. Every view points at a string
    // literal in DeviceCatalogueData.inc, so entries outlive any caller and can
    // be stored without copying.
    struct Entry {
        int id = 0;
        std::string_view name;
        std::string_view category;
        std::string_view champion;
        std::string_view description;
    };

    // Binary search over the generated table. Returns nullptr for ids the
    // catalogue does not know (new content, or a stale generated table).
    const Entry* Find(int deviceId);

    std::string_view NameFor(int deviceId);
    std::span<const Entry> Entries();
} // namespace LocalAnticheat::DeviceCatalogue
