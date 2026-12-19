#pragma once

#include <cstdint>

namespace LocalAnticheat::EquipPoints {
    enum class Group : std::uint8_t {
        Weapon,
        Ability,
        Talent,
        Card,
        Support,
        Other,
    };

    struct Definition {
        int slot = -1;
        const char* label = "Unknown";
        Group group = Group::Other;
    };

    // Ordered the way a loadout reads in game. Slot numbers are the replicated
    // ETG_EQUIP_POINT values; the raw enum is deliberately not referenced here
    // so the model stays free of the game SDK.
    inline constexpr Definition kEquipPoints[] = {
        {1, "LMB", Group::Weapon},         {16, "RMB", Group::Weapon},        {3, "Q", Group::Ability},          {4, "F", Group::Ability},         {2, "Ultimate", Group::Ability}, {26, "Talent", Group::Talent},    {5, "Card 1", Group::Card},       {19, "Card 2", Group::Card},       {20, "Card 3", Group::Card},       {21, "Card 4", Group::Card},       {22, "Card 5", Group::Card},
        {12, "Support 1", Group::Support}, {14, "Support 2", Group::Support}, {18, "Support 3", Group::Support}, {15, "Ult charge", Group::Other}, {24, "Combo", Group::Other},     {8, "Burn card 1", Group::Other}, {9, "Burn card 2", Group::Other}, {10, "Burn card 3", Group::Other}, {11, "Burn card 4", Group::Other}, {28, "Burn card 5", Group::Other}, {29, "Burn card 6", Group::Other},
    };

    constexpr const Definition* Find(const int slot) {
        for (const Definition& definition : kEquipPoints) {
            if (definition.slot == slot) return &definition;
        }
        return nullptr;
    }

    constexpr const char* Label(const int slot) {
        const Definition* const definition = Find(slot);
        return definition ? definition->label : "Unknown";
    }

    constexpr bool IsLoadoutGroup(const Group group) {
        return group != Group::Other;
    }

    constexpr bool IsCardFamilySlot(const int slot) {
        const Definition* const definition = Find(slot);
        if (definition && definition->group == Group::Card) return true;
        return (slot >= 8 && slot <= 11) || slot == 28 || slot == 29;
    }

    constexpr bool IsBoundDeviceSlot(const int slot) {
        const Definition* const definition = Find(slot);
        return definition && (definition->group == Group::Talent || definition->group == Group::Support);
    }

    constexpr bool IsAbilitySlot(const int slot) {
        const Definition* const definition = Find(slot);
        return (definition && definition->group == Group::Ability) || slot == 15 || slot == 16;
    }
} // namespace LocalAnticheat::EquipPoints
