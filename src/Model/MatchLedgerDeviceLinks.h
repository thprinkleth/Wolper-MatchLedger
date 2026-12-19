#pragma once

#include <string_view>

namespace MatchLedger::DeviceLinks {
    // Which ability a hit's damage counts for, as the equip slot of the champion's weapon (1), ultimate (2), Q (3), F (4)
    // or alternate fire (16). Many abilities deal their damage through another device: a support device (Lian's Grace
    // dodges on F and shoots with a device on equip 18), a stance's weapon (Imani's Pyre Ball), a fire mode the game
    // counts as another device (its damage override, fire mode property 2144) or a summon. Mode is the ring's, from 0.
    // The hit's own slot where nothing links it.
    int AbilitySlot(int device, int mode, int slot);
    // The ability that summons a bot (DATA_SET_BOTS): Barik's turrets, Io's Luna, Ying's illusions. 0 when unknown.
    int SummonAbilitySlot(int bot);
    // Older saves kept damage by equip slot alone: where a champion's support slot counts. The slot itself when unknown.
    int ChampionAbilitySlot(std::string_view champion, int slot);
} // namespace MatchLedger::DeviceLinks
