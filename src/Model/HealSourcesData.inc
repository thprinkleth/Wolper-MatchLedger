// WOLPER_HEAL_SOURCE(device, trigger, slot, window, size)
// A heal from a player holding device counts to equip slot `slot` when the trigger came at most `window` seconds
// before it: a use of equip slot `trigger`, an own kill or assist (-1), or always (0). `size` is the heal's usual
// requested amount before healing bonuses and Anti-Heal, 0 when it varies; it decides between sources that overlap.
// Slot 13 (EQP_REGEN) stands for a passive, slot 8 (EQP_BURN_CARD) for items. Windows and sizes were measured on
// 101 saved matches (docs/NativeTelemetry.md, "Healing by source").

// WOLPER_HEAL_MARK(device, group): an effect group a player carries while device heals them. An unsure heal on a
// player without any of the device's marks is not that device's.
// WOLPER_HEAL_TARGETED(device): the device heals only the player its trigger's StartFire was cast on. An unsure heal
// on a player none of the casts within the window went to is not that device's.
// WOLPER_HEAL_SCALE(talent, device, factor): holding talent multiplies the size of device's heals by factor.
// A file including this defines the macros it reads; the others stay empty, and all are undefined at the end.

#ifndef WOLPER_HEAL_SOURCE
#define WOLPER_HEAL_SOURCE(device, trigger, slot, window, size)
#endif
#ifndef WOLPER_HEAL_SCALE
#define WOLPER_HEAL_SCALE(talent, device, factor)
#endif
#ifndef WOLPER_HEAL_MARK
#define WOLPER_HEAL_MARK(device, group)
#endif
#ifndef WOLPER_HEAL_TARGETED
#define WOLPER_HEAL_TARGETED(device)
#endif

// Mal'Damba: Mending Spirits, with the instant heal of the talent Spirit's Chosen; Gourd, twice as large with the
// talent Ripened Gourd. Mending Spirits puts one of two pairs of marks on its target, by the device mode it fires;
// they were on 94% of the allies its own heal size names.
WOLPER_HEAL_SOURCE(14822, 16, 16, 3.2, 85.0)
WOLPER_HEAL_MARK(14822, 66152)
WOLPER_HEAL_MARK(14822, 66155)
WOLPER_HEAL_MARK(14822, 62785)
WOLPER_HEAL_MARK(14822, 55837)
WOLPER_HEAL_TARGETED(14822)
WOLPER_HEAL_SOURCE(16495, 16, 16, 0.5, 435.0)
WOLPER_HEAL_TARGETED(16495)
WOLPER_HEAL_SOURCE(14842, 3, 3, 6.2, 65.0)
WOLPER_HEAL_SCALE(33051, 14842, 2.0)
// Grover: Blossom's burst, its heal over time and its aura; Whirlwind.
WOLPER_HEAL_SOURCE(14190, 3, 3, 0.4, 700.0)
WOLPER_HEAL_SOURCE(14190, 3, 3, 2.8, 35.0)
WOLPER_HEAL_SOURCE(14190, 0, 13, 0.0, 20.0)
WOLPER_HEAL_SOURCE(13068, 2, 2, 4.3, 250.0)
// Jenos: Astral Mark's burst and heal over time.
WOLPER_HEAL_SOURCE(17178, 16, 16, 0.5, 400.0)
WOLPER_HEAL_SOURCE(17178, 16, 16, 14.0, 44.0)
WOLPER_HEAL_TARGETED(17178)
// Furia: Kindle Soul's burst and heal over time.
WOLPER_HEAL_SOURCE(23306, 16, 16, 0.6, 1000.0)
WOLPER_HEAL_SOURCE(23306, 16, 16, 2.2, 50.0)
WOLPER_HEAL_SOURCE(23306, 16, 16, 5.0, 175.0)
WOLPER_HEAL_TARGETED(23306)
// Io: Moonlight, whose mark was on 73% of the allies healed within its window and 2% outside it; Luna, who heals
// whenever she is out (300 a second, in quarters).
WOLPER_HEAL_SOURCE(24293, 16, 16, 0.6, 135.0)
WOLPER_HEAL_MARK(24293, 63490)
WOLPER_HEAL_TARGETED(24293)
WOLPER_HEAL_SOURCE(24297, 0, 3, 0.0, 75.0)
// Ying: Illusions; Illusory Rift, in ticks of 16 (26 heals seen).
WOLPER_HEAL_SOURCE(10335, 3, 3, 8.5, 112.0)
WOLPER_HEAL_SOURCE(10335, 3, 3, 8.5, 700.0)
WOLPER_HEAL_SOURCE(14048, 2, 2, 8.5, 16.0)
// Seris: Restore Soul on its target and around it.
WOLPER_HEAL_SOURCE(16589, 16, 16, 2.0, 165.0)
WOLPER_HEAL_SOURCE(16589, 16, 16, 2.0, 100.0)
// Grohk: Lightning Staff; Healing Totem; Tempest.
WOLPER_HEAL_SOURCE(10751, 1, 1, 0.5, 108.0)
WOLPER_HEAL_SOURCE(12123, 3, 3, 7.5, 32.5)
WOLPER_HEAL_SOURCE(13009, 2, 2, 5.5, 350.0)
// Pip: Healing Potion.
WOLPER_HEAL_SOURCE(13028, 3, 3, 2.0, 1000.0)
WOLPER_HEAL_SOURCE(13028, 3, 3, 2.0, 2200.0)
// Corvus: Abyssal Reconstruction; Entropic Breach.
WOLPER_HEAL_SOURCE(25213, 16, 16, 3.0, 0.0)
WOLPER_HEAL_SOURCE(25321, 2, 2, 8.0, 0.0)
// Rei: Chain Heal; Vivify; Spirit Link, which heals while it lasts.
WOLPER_HEAL_SOURCE(27304, 16, 16, 2.5, 550.0)
WOLPER_HEAL_SOURCE(27306, 2, 2, 3.0, 0.0)
WOLPER_HEAL_SOURCE(27228, 0, 3, 0.0, 50.0)
WOLPER_HEAL_TARGETED(27228)
// Lillith: Swarm, held up to 2.5 s and lasting 6 s after; Blood Hex, whose heal ramps from 100 to 500 and whose mark
// was on 58% of the allies healed within its window.
WOLPER_HEAL_SOURCE(30609, 3, 3, 8.5, 60.0)
WOLPER_HEAL_SOURCE(30609, 3, 3, 8.5, 90.0)
WOLPER_HEAL_SOURCE(30609, 3, 3, 8.5, 150.0)
WOLPER_HEAL_SOURCE(30611, 16, 16, 10.5, 0.0)
WOLPER_HEAL_MARK(30611, 65192)
WOLPER_HEAL_TARGETED(30611)
// Moji: Sparkle; Spit.
WOLPER_HEAL_SOURCE(33283, 1, 1, 0.4, 50.0)
WOLPER_HEAL_SOURCE(33288, 16, 16, 1.0, 300.0)
// Skye's talent Smoke and Dagger: Smoke Screen heals allies inside it.
WOLPER_HEAL_SOURCE(20148, 3, 3, 6.0, 0.0)
// Bloodbath: heals after a kill or assist.
WOLPER_HEAL_SOURCE(33070, -1, 8, 4.5, 23.0)

#undef WOLPER_HEAL_SOURCE
#undef WOLPER_HEAL_SCALE
#undef WOLPER_HEAL_MARK
#undef WOLPER_HEAL_TARGETED
