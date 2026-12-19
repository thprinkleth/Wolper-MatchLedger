#pragma once

#include <cstdint>
#include <optional>
#include <string>

// Player titles (DATA_SET_ITEMS entries of type Title) with localized English name and quality.
namespace MatchLedger::Titles {

    enum class Quality : std::uint8_t {
        Unknown,
        Uncommon,
        Rare,
        Epic,
        Legendary
    };

    struct Title {
        std::string name;
        Quality quality = Quality::Unknown;
    };

    // Any thread. Starts reading the title once.
    void Request(int item);

    // Nullopt until read, or when the item is not a title or cannot be read.
    std::optional<Title> Get(int item);

} // namespace MatchLedger::Titles
