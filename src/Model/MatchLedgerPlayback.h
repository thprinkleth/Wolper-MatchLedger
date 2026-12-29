#pragma once

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <optional>
#include <span>
#include <vector>
#include "Model/MatchLedgerStreams.h"

// What a recording says at a moment, as the game's overlay would show it. Every result depends on the
// recording and the clock alone: nothing is kept from one picture to the next, so pausing, scrubbing and
// jumping need nothing replayed, and each read looks back a bounded stretch at most.
namespace MatchLedger::Playback {
    inline const VitalsRecord* HealthAt(std::span<const VitalsRecord> vitals, float clock) {
        return LastAt(vitals, clock);
    }

    inline bool DeadAt(std::span<const PlayerStateRecord> states, float clock) {
        const auto* state = LastAt(states, clock);
        return state && (state->flags & StateDead);
    }

    // Going unseen as the game's cloaks do, whatever walls are or aren't in the way.
    inline bool StealthedAt(std::span<const PlayerStateRecord> states, float clock) {
        const auto* state = LastAt(states, clock);
        return state && state->stealth && !(state->flags & StateRevealed);
    }

    // The game takes (trail * 4.5 + 0.1) * dt off every frame. This is that rule as frames get short, so
    // the trail is the same at any frame rate.
    inline float TrailAfter(float trail, float seconds) {
        constexpr float Rate = 4.5f, Steady = 0.1f, Offset = Steady / Rate;
        return (std::max)(0.0f, (trail + Offset) * std::exp(-Rate * seconds) - Offset);
    }

    // At that rate nothing is left of a hit after this long: under 0.02% of it, and the steady part has taken the rest.
    constexpr float TrailLookBack = 2;
    // The white stretch of a bar, in points of health and shield: what has just been lost and is still falling away.
    inline float TrailAt(std::span<const VitalsRecord> vitals, float clock) {
        const auto recent = Window(vitals, clock - TrailLookBack, clock);
        if (recent.empty()) return 0;
        const auto total = [](const VitalsRecord& record) { return static_cast<float>(record.health) + static_cast<float>(record.shield); };
        float last = recent.data() == vitals.data() ? total(recent.front()) : total(*(recent.data() - 1));
        float trail = 0, at = recent.front().at;
        for (const auto& record : recent) {
            trail = TrailAfter(trail, record.at - at);
            trail = (std::max)(0.0f, trail + last - total(record));
            last = total(record);
            at = record.at;
        }
        return TrailAfter(trail, clock - at);
    }

    // How a bar divides up, each stretch as a share of its width, in the game's order from the left: health, blood,
    // shield, trail, then whatever is empty. Armour is a row of its own, and a part of health the game leaves out of the bar.
    struct BarShape {
        static constexpr int PerTick = 250, MostTicks = 20;
        int ticks = 0; // 0 when there is no bar to draw.
        float health = 0, blood = 0, shield = 0, trail = 0;
        float armor = 0, armorRoom = 0;
        bool low = false; // The player's own panel turns red.

        // Where each of the five stretches ends.
        std::array<float, 5> Ends() const {
            return {health, health + blood, health + blood + shield, health + blood + shield + trail, 1};
        }
    };

    // Armour that is blood belongs into the bar, which then never turns red.
    inline BarShape BarOf(const VitalsRecord& record, float trail, bool armorIsBlood) {
        constexpr float LowHealth = 0.33f;
        const int shown = (std::max)(1, record.health - record.armor);
        const int blood = armorIsBlood ? record.armor : 0;
        const int maxArmor = armorIsBlood ? 0 : record.maxArmor;
        // The game's own sum, which grows with a shield, so one larger than health just takes more of the bar.
        // A maximum that lags a buff can't push the fill past the end.
        const int whole = (std::max)(record.shield + record.maxHealth - maxArmor, shown + blood + record.shield);
        BarShape shape;
        shape.low = !armorIsBlood && static_cast<float>(record.health) < LowHealth * static_cast<float>(record.maxHealth);
        if (record.health <= 0) return shape;
        const auto share = [whole](float value) { return std::clamp(value / static_cast<float>(whole), 0.0f, 1.0f); };
        shape.ticks = std::clamp((whole + BarShape::PerTick - 1) / BarShape::PerTick, 1, BarShape::MostTicks);
        shape.health = share(static_cast<float>(shown));
        shape.blood = share(static_cast<float>(blood));
        shape.shield = share(static_cast<float>(record.shield));
        shape.trail = std::clamp(share(trail), 0.0f, (std::max)(0.0f, 1 - shape.health - shape.blood - shape.shield));
        shape.armor = share(static_cast<float>(record.armor - blood));
        shape.armorRoom = share(static_cast<float>(maxArmor));
        return shape;
    }

    // The bar on the player's own panel, which runs to every new value where those over heads jump, and the number beside
    // it: health and shield together, out of as much as there is room for.
    struct PanelBar {
        BarShape shape;
        int points = 0, most = 0;
        int armorTicks = 0;
        float armor = 0; // The share of the most armour.
    };

    // Twice a frame the game takes (what is left * 5 + 0.1) * dt off the way to a new value (UIComponent_HealthBar_Player).
    inline PanelBar PanelBarAt(std::span<const VitalsRecord> vitals, float clock, bool armorIsBlood) {
        constexpr float Rate = 10, Offset = 0.02f, SettledAfter = 1, LowHealth = 0.33f;
        PanelBar bar;
        const auto* target = LastAt(vitals, clock);
        if (!target) return bar;
        const auto sharesOf = [armorIsBlood](const VitalsRecord& record) {
            const BarShape shape = BarOf(record, 0, armorIsBlood);
            const float armor = static_cast<float>(record.armor) / static_cast<float>((std::max<int>)(1, record.maxArmor));
            return std::array{shape.health, shape.blood, shape.shield, static_cast<float>(record.health + record.shield) / static_cast<float>((std::max)(1, record.maxHealth + record.shield)), armor};
        };

        const auto recent = Window(vitals, clock - SettledAfter, clock);
        const auto* last = LastAt(vitals, clock - SettledAfter);
        if (!last) last = vitals.data();
        auto shown = sharesOf(*last);
        auto goal = shown;
        float at = clock - SettledAfter;
        const auto runTo = [&](float moment) {
            const float left = std::exp(-Rate * (moment - at));
            for (std::size_t part = 0; part < shown.size(); ++part) {
                const float off = shown[part] - goal[part];
                shown[part] = goal[part] + std::copysign((std::max)(0.0f, (std::abs(off) + Offset) * left - Offset), off);
            }
            at = moment;
        };

        for (const auto& record : recent) {
            runTo(record.at);
            goal = sharesOf(record);
        }
        runTo(clock);

        bar.shape = BarOf(*target, 0, armorIsBlood);
        bar.shape.health = shown[0];
        bar.shape.blood = shown[1];
        bar.shape.shield = shown[2];
        bar.shape.low = !armorIsBlood && shown[0] + bar.shape.armor < LowHealth * (1 - shown[2]);
        bar.most = target->maxHealth + target->shield;
        bar.points = static_cast<int>(std::round(shown[3] * static_cast<float>(bar.most)));
        if (!armorIsBlood) bar.armorTicks = (std::min)((target->maxArmor + BarShape::PerTick - 1) / BarShape::PerTick, BarShape::MostTicks);
        bar.armor = shown[4];
        return bar;
    }

    // The overlay's size and opacity by horizontal distance from the eye, in engine units.
    inline float DistanceScale(float distance) {
        constexpr float Far = 3200, Smallest = 0.4f;
        return std::clamp((1 - distance / Far) * (1 - Smallest) + Smallest, Smallest, 1.0f);
    }

    // Pixels to a unit of the overlay's stage. Only a small view gets more of them than the game has, to stay readable.
    inline float OverlayScale(float distance, float hudScale) {
        constexpr float Readable = 0.5f;
        const float share = DistanceScale(distance);
        return (std::max)(hudScale * share, (std::min)(share, Readable));
    }

    inline float DistanceOpacity(float distance) {
        constexpr float Far = 4744, FarOpacity = 0.75f, PerUnit = 0.000211f;
        return distance > Far ? FarOpacity : FarOpacity + (1 - FarOpacity) * (1 - distance * PerUnit);
    }

    // The game draws its numbers with rand(). Here each number's draws come from its event's place in the
    // recording, so a moment shows the same numbers in the same places however it was reached.
    class Random {
    public:
        explicit Random(std::uint64_t seed) : state_(seed) {}
        std::uint64_t Next() {
            std::uint64_t z = (state_ += 0x9e3779b97f4a7c15ull);
            z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
            z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
            return z ^ (z >> 31);
        }

        float Unit() {
            return static_cast<float>(Next() >> 40) / static_cast<float>(1ull << 24);
        }

        int Below(int count) {
            return static_cast<int>(Next() % static_cast<std::uint64_t>(count));
        }

    private:
        std::uint64_t state_;
    };

    struct Offset {
        float x = 0, y = 0, z = 0;
    };

    // Uniform over the sphere, as VRand.
    inline Offset AnyDirection(Random& random) {
        const float z = random.Unit() * 2 - 1, turn = random.Unit() * 6.2831853f, flat = std::sqrt((std::max)(0.0f, 1 - z * z));
        return {flat * std::cos(turn), flat * std::sin(turn), z};
    }

    // Uniform within this many radians of straight up, as VRandCone.
    inline Offset UpwardDirection(Random& random, float halfAngle) {
        const float z = 1 - random.Unit() * (1 - std::cos(halfAngle)), turn = random.Unit() * 6.2831853f, flat = std::sqrt((std::max)(0.0f, 1 - z * z));
        return {flat * std::cos(turn), flat * std::sin(turn), z};
    }

    // One number over the world at an age: how far it has moved from where it appeared, in engine units, its
    // offset on screen and its size, in pixels of a view 1080 high and before distance, and its opacity.
    struct NumberMotion {
        Offset moved;
        float screenX = 0, screenY = 0, scale = 0, alpha = 0;
    };

    // The game's combat text is drawn at 0.9 of its movie's size.
    constexpr float CombatTextScale = 0.9f;
    constexpr float DamageLife = 1.35f, HealingLife = 1.0f, CritLife = 1.35f;
    // Above the overlay's anchor, where each kind appears.
    constexpr float DamageRise = 65, HealingRise = 60, CritRise = 125;

    // The movie's size by frame: 1 is as drawn, 100 twice that, 300 two and a half times.
    inline float FrameScale(int frame) {
        frame = std::clamp(frame, 1, 300);
        return frame <= 100 ? 1 + static_cast<float>(frame - 1) / 99 : 2 + static_cast<float>(frame - 100) / 200 * 0.5f;
    }

    // Damage and the crit text move along their aim at first and at the end, and hold still in between.
    inline float MovingSeconds(float age, float life) {
        return (std::min)(age, 0.1f * life) + (std::max)(0.0f, age - 0.4f * life);
    }

    inline Offset Along(Offset direction, float distance) {
        return {direction.x * distance, direction.y * distance, direction.z * distance};
    }

    // Stock damage: pops up, holds, then shrinks, fading sooner the smaller it is. Base is the attacker's
    // weapon damage, which grows a larger hit; 0 when it isn't known, and then every hit is one size.
    inline NumberMotion DamageNumberAt(std::uint64_t seed, float age, float amount, float base = 0) {
        constexpr float Speed = 110, Spread = 25, ConeRadians = 0.6108652f;
        Random random(seed);
        const float reach = random.Unit() * Spread;
        const Offset spread = Along(UpwardDirection(random, ConeRadians), reach);
        const Offset velocity = Along(AnyDirection(random), Speed);
        NumberMotion motion;
        const int across = random.Below(40);
        motion.screenX = static_cast<float>(across > 20 ? across - 40 : across);
        motion.screenY = -static_cast<float>(random.Below(20));
        const float moving = MovingSeconds(age, DamageLife);
        motion.moved = {spread.x - velocity.x * moving, spread.y - velocity.y * moving, DamageRise + spread.z - velocity.z * moving};
        const float t = age / DamageLife;
        const float curve = t < 0.1f ? 0.5f + 4 * t : t < 0.4f ? 0.9f : (std::max)(0.05f, 0.9f - 4 * (t - 0.4f));
        const float grown = base > 0 ? FrameScale(static_cast<int>((amount - base) / base * 100)) : 1;
        motion.scale = curve * CombatTextScale * grown;
        const float big = std::clamp((amount - 40) / 460, 0.0f, 1.0f), delay = 0.2f + 0.5f * big, fade = 0.3f + 0.2f * big;
        motion.alpha = age < delay ? 1 : std::clamp(1 - (age - delay) / fade, 0.0f, 1.0f);
        return motion;
    }

    // A heal swells for a moment, then arcs up and falls back. The game's movie swells it to five times its size and grows a
    // large one to two and a half, which in a still picture covers the fight, so here it stays within LargestHeal.
    inline NumberMotion HealingNumberAt(std::uint64_t seed, float age, float amount) {
        constexpr float Swell = 0.4f, LargestHeal = 1.4f;
        Random random(seed);
        const int pick = random.Below(12);
        const float roll = static_cast<float>(pick > 6 ? pick - 12 : pick), t = age / HealingLife, step = 15 * t;
        NumberMotion motion;
        motion.moved = {0, 0, HealingRise};
        motion.screenX = step * roll;
        motion.screenY = 0.75f * step * step - 10 * step;
        const float curve = t < 1.0f / 12 ? 1 + (1 - 12 * t) * Swell : (2 - t) * 0.5f;
        const int frame = (static_cast<int>(amount) - 1000) / 1000 * 100;
        motion.scale = (std::min)(curve * FrameScale(frame), LargestHeal) * CombatTextScale;
        motion.alpha = age < 0.5f ? 1 : std::clamp(1 - (age - 0.5f) / 0.5f, 0.0f, 1.0f);
        return motion;
    }

    // "CRIT!" over the last player hit: a quick pop that is gone in a quarter of a second.
    inline NumberMotion CritTextAt(std::uint64_t seed, float age) {
        constexpr float Speed = 110, Spread = 15;
        Random random(seed);
        const Offset spread = Along(AnyDirection(random), Spread);
        const Offset velocity = Along(AnyDirection(random), Speed);
        const float moving = MovingSeconds(age, CritLife), t = age / CritLife;
        NumberMotion motion;
        motion.moved = {spread.x - velocity.x * moving, spread.y - velocity.y * moving, CritRise + spread.z - velocity.z * moving};
        motion.scale = (std::max)(0.0f, t < 0.1f ? 0.5f + 8.5f * t : 1.35f - 8.5f * (t - 0.1f)) * CombatTextScale;
        motion.alpha = age < 0.2f ? 1 : std::clamp(1 - (age - 0.2f) / 0.3f, 0.0f, 1.0f);
        return motion;
    }

    // The game keeps at most this many damage numbers on a target from one device, the newest.
    constexpr int MostNumbersPerDevice = 7;

    // An ability's state at a moment: time left on its cooldown, and whether it is in use.
    struct AbilityState {
        float cooldownLeft = 0, cooldownLength = 0;
        int device = 0;
        bool active = false;
    };

    // When the ultimate became ready, or not ready, as it is now. The match's start with no state recorded.
    inline float UltSince(std::span<const PlayerStateRecord> states, float clock) {
        const auto* state = LastAt(states, clock);
        if (!state) return 0;
        const auto* first = state;
        while (first != states.data() && UltReady(*(first - 1)) == UltReady(*state))
            --first;
        return first->at;
    }

    // Seconds until a dead player is back, negative when none is running.
    inline float RespawnInAt(std::span<const PlayerStateRecord> states, float clock) {
        const auto* state = LastAt(states, clock);
        return state && (state->flags & StateDead) && state->respawnAt > clock ? state->respawnAt - clock : -1;
    }

    // The first record of the life or death a player is in.
    inline float DeadOrAliveSince(std::span<const PlayerStateRecord> states, float clock) {
        const auto* state = LastAt(states, clock);
        if (!state) return 0;
        const auto dead = state->flags & StateDead;
        while (state != states.data() && (state[-1].flags & StateDead) == dead)
            --state;
        return state->at;
    }

    // How the HUD's own animations slow to a stop (UIScene.Animate's eQuad).
    inline float EaseOut(float share) {
        return share * (2 - share);
    }

    // The share of a team card's health bar that is filled. It runs to each new value over a hundredth of a second for
    // every pixel of the card's 78 (UIHudTeam).
    inline float CardHealthAt(std::span<const VitalsRecord> vitals, float clock) {
        constexpr float SecondsAcross = 0.78f, SettledAfter = 1.5f;
        const auto share = [](const VitalsRecord& record) { return record.maxHealth > 0 ? std::clamp(static_cast<float>(record.health) / static_cast<float>(record.maxHealth), 0.0f, 1.0f) : 0.0f; };
        const auto recent = Window(vitals, clock - SettledAfter, clock);
        const auto* before = LastAt(vitals, clock - SettledAfter);
        if (!before && recent.empty()) return 0;
        float from = share(before ? *before : recent.front()), to = from, since = clock - SettledAfter;
        const auto shownAt = [&](float at) {
            const float takes = std::abs(to - from) * SecondsAcross;
            return at - since < takes ? from + (to - from) * EaseOut((at - since) / takes) : to;
        };

        for (const auto& record : recent) {
            if (share(record) == to) continue;
            from = shownAt(record.at);
            to = share(record);
            since = record.at;
        }
        return shownAt(clock);
    }

    // A kill streak as the HUD marks it (UIHudTeam, UIWorldOverlay): from five kills in one life.
    constexpr int StreakShownFrom = 5;

    struct StreakShown {
        int kills = 0;        // 0 for none to mark.
        float countScale = 1; // A team card's count lands large each time it changes.
        float pulse = 0;      // Opacity of the flame beside a health bar.
    };

    inline StreakShown StreakAt(std::span<const PlayerStateRecord> states, float clock) {
        constexpr float Landing = 1.5f, LandingFor = 0.33f;
        constexpr float PulseFrames = 47, Brightest = 23, Dim = 0.4f, Bright = 0.8f, FramesPerSecond = 30;
        const auto* state = LastAt(states, clock);
        if (!state || state->streak < StreakShownFrom) return {};
        const int kills = state->streak;
        while (state != states.data() && state[-1].streak == kills && clock - state->at < LandingFor)
            --state;
        const float landed = (std::min)((clock - state->at) / LandingFor, 1.0f);
        const float frame = std::fmod(clock * FramesPerSecond, PulseFrames);
        const float lit = frame < Brightest ? frame / Brightest : (PulseFrames - frame) / (PulseFrames - Brightest);
        return {kills, Landing + (1 - Landing) * EaseOut(landed), Dim + (Bright - Dim) * lit};
    }

    // The count over the watched player's health bar (UIHudPlayer), from the first kill. It goes with what it last said.
    struct PanelStreak {
        int kills = 0;
        float alpha = 0;
    };

    inline PanelStreak PanelStreakAt(std::span<const PlayerStateRecord> states, float clock) {
        constexpr float FadeIn = 1, FadeOut = 0.5f;
        const auto* state = LastAt(states, clock);
        if (!state) return {};
        const int kills = state->streak;
        const float fade = kills > 0 ? FadeIn : FadeOut;
        while (state != states.data() && (state[-1].streak > 0) == (kills > 0) && clock - state->at < fade)
            --state;
        const float faded = (std::min)((clock - state->at) / fade, 1.0f);
        if (kills > 0) return {kills, faded};
        return state == states.data() ? PanelStreak{} : PanelStreak{state[-1].streak, 1 - faded};
    }

    // A value sent to one random target after another, each over a random time. The game starts the next as the last ends;
    // here every target has its own place in time, so a moment needs nothing before it.
    inline float FlickerAt(std::uint64_t seed, float clock, float least, float most, float shortest, float longest) {
        const float apart = (shortest + longest) * 0.5f, slack = (longest - shortest) * 0.5f;
        struct Target {
            float at = 0, value = 0;
        };

        const auto target = [&](std::int64_t index) {
            Random random(seed ^ static_cast<std::uint64_t>(index));
            const float at = static_cast<float>(index) * apart + random.Unit() * slack;
            return Target{at, least + (most - least) * random.Unit()};
        };

        auto index = static_cast<std::int64_t>(std::floor(clock / apart));
        if (clock < target(index).at) --index;
        const Target from = target(index), to = target(index + 1);
        return from.value + (to.value - from.value) * EaseOut((clock - from.at) / (to.at - from.at));
    }

    // One of the two glows flickering over a team card's flame, its size in shares of the flame's.
    struct StreakGlow {
        float width = 1, height = 1, alpha = 1;
    };

    // They grow with the streak until it reaches twenty.
    inline std::array<StreakGlow, 2> StreakGlowsAt(std::uint64_t seed, int kills, float clock) {
        constexpr float LargestAt = 20, MostGrown = 0.175f;
        const float grown = std::clamp(static_cast<float>(kills - StreakShownFrom) / (LargestAt - StreakShownFrom), 0.0f, 1.0f) * MostGrown;
        const auto flicker = [&](std::uint64_t which, float least, float most, float longest) { return FlickerAt((seed * 6 + which) << 32, clock, least, most, 0.05f, longest); };
        const auto glow = [&](std::uint64_t first, float size, float across, float up) { return StreakGlow{flicker(first, size - across, size + across, 0.2f), flicker(first + 1, size - up, size + up, 0.2f), flicker(first + 2, 0.1f, 1, 0.3f)}; };
        return {glow(0, 1 + grown * 0.5f, 0.05f, 0.1f), glow(3, 1 + grown, 0.1f, 0.2f)};
    }

    // A running timer counts down to its end, a stopped one holds what it showed.
    inline float MainTimerLeft(const ObjectiveRecord& record, float clock) {
        return record.clockEndsAt > 0 ? (std::max)(0.0f, record.clockEndsAt - clock) : record.clockLeft;
    }

    inline float SecondTimerLeft(const ObjectiveRecord& record, float clock) {
        return record.secondEndsAt > 0 ? (std::max)(0.0f, record.secondEndsAt - clock) : record.secondLeft;
    }

    // The round's timer at a moment, 0 for none. Modes without one keep the main clock at the match's 4-hour default;
    // Siege's push and team deathmatch count down on the second clock instead.
    inline float TimerAt(const ObjectiveRecord& record, float clock) {
        constexpr float LongestRoundTimer = 600;
        const auto shown = [](float left, float length) { return left > LongestRoundTimer || length > LongestRoundTimer + 1 ? 0.0f : left; };
        if (const float main = shown(MainTimerLeft(record, clock), record.clockLength); main > 0) return main;
        return shown(SecondTimerLeft(record, clock), record.secondLength);
    }

    // Payload progress and checkpoints are shares of the track in script. No match has shown them, so a value
    // past the whole is read as a percentage.
    inline float TrackShare(float value) {
        return std::clamp(value > 1.5f ? value / 100 : value, 0.0f, 1.0f);
    }

    inline bool GatesOpen(const ObjectiveRecord& record) {
        return record.flags & (ObjectiveGatesOpen | ObjectiveAttackerGatesOpen | ObjectiveDefenderGatesOpen);
    }

    constexpr std::uint8_t NoTeam = 0xff;

    // A kind of spawn gate opening or shutting, by TgSpawnGate.ESpawnGateType: 0 both teams', and in Payload 1 the
    // attackers' and 2 the defenders'.
    struct GateChange {
        float at = 0;
        std::uint8_t kind = 0;
        bool open = false;
        int team = 0; // Whose gates they are, 0 for each team's own.
    };

    // Every change of a recording in order, from gates that start shut. Ones already open in its first record were before it.
    inline std::vector<GateChange> GateChanges(std::span<const ObjectiveRecord> stream) {
        constexpr std::array<std::uint32_t, 3> OpenBy{ObjectiveGatesOpen, ObjectiveAttackerGatesOpen, ObjectiveDefenderGatesOpen};
        std::array<bool, OpenBy.size()> open{};
        std::vector<GateChange> changes;
        for (const auto& record : stream) {
            for (std::uint8_t kind = 0; kind < OpenBy.size(); ++kind) {
                const bool now = record.flags & (ObjectiveGatesOpen | OpenBy[kind]);
                if (now == open[kind]) continue;
                open[kind] = now;
                const int attackers = kind == 0 || record.attackers == NoTeam ? 0 : record.attackers;
                changes.push_back({&record == stream.data() ? -FLT_MAX : record.at, kind, now, kind == 2 && attackers ? 3 - attackers : attackers});
            }
        }
        return changes;
    }

    // Script names a capture point's state 0 inactive, 1 active and 2 about to be.
    constexpr std::uint8_t PointActive = 1, PointUnlocking = 2;
    // What the objective is about at a moment, as the game's top bar would say it.
    enum class Phase {
        None,
        Capture,
        Unlocking,
        Payload,
        RoundOver,
        MatchOver
    };

    inline Phase PhaseOf(const ObjectiveRecord& record) {
        if (record.flags & ObjectiveMatchOver) return Phase::MatchOver;
        if (record.flags & ObjectiveRoundEnding) return Phase::RoundOver;
        if (record.attackers != NoTeam) return Phase::Payload;
        const std::span<const CapturePointRecord> points(record.points, (std::min)(static_cast<std::size_t>(record.pointCount), std::size(record.points)));
        if (std::any_of(points.begin(), points.end(), [](const CapturePointRecord& point) { return point.status == PointActive; })) return Phase::Capture;
        if (std::any_of(points.begin(), points.end(), [](const CapturePointRecord& point) { return point.status == PointUnlocking; })) return Phase::Unlocking;
        return Phase::None;
    }

    // A capture's progress is each team's secondary score out of 100, as the point's own script draws it. Negative for a team not in the record.
    inline float CaptureShareOf(const ObjectiveRecord& record, int team) {
        for (const auto& each : record.teams)
            if (each.team == team) return std::clamp(each.secondaryScore / 100, 0.0f, 1.0f);
        return -1;
    }

    inline bool Overtime(const ObjectiveRecord& record) {
        return record.flags & (ObjectiveOvertime | ObjectivePointOvertime | ObjectiveSuddenDeath);
    }

    // By TgObject.TG_GAME_TYPE.
    inline bool PayloadMode(const ObjectiveRecord& record) {
        constexpr int Payload = 26, PayloadPractice = 27;
        return record.gameType == Payload || record.gameType == PayloadPractice;
    }

    inline bool DeathmatchMode(const ObjectiveRecord& record) {
        constexpr int TeamDeathmatch = 38;
        return record.gameType == TeamDeathmatch;
    }

    // From this phase on (EGameTimerState) the main timer runs down over the match; before it, until the match starts.
    constexpr std::uint8_t MatchRuns = 3;

    // The game sets its timers to nothing as a match ends and takes its HUD away. A replay's stays, with the times they had.
    inline ObjectiveRecord WithTimersHeld(std::span<const ObjectiveRecord> stream, const ObjectiveRecord& now) {
        const auto over = [](const ObjectiveRecord& record) { return record.phase > MatchRuns && record.clockEndsAt <= 0 && record.clockLeft <= 0; };
        const ObjectiveRecord* ended = &now;
        while (ended != stream.data() && over(*ended) && over(ended[-1]))
            --ended;
        ObjectiveRecord held = now;
        if (!over(now) || ended == stream.data()) return held;
        const ObjectiveRecord& last = ended[-1];
        held.clockLeft = MainTimerLeft(last, ended->at);
        if (now.secondEndsAt <= 0 && now.secondLeft <= 0) held.secondLeft = SecondTimerLeft(last, ended->at);
        return held;
    }

    // The seconds counted over the middle while a round is set up (UIHudScore's Activation), 0 for none. The count ends as
    // the round's gates open.
    inline int SetupSecondsAt(std::span<const ObjectiveRecord> stream, float clock) {
        const ObjectiveRecord* now = LastAt(stream, clock);
        if (!now || now->phase < MatchRuns || GatesOpen(*now) || (now->flags & (ObjectiveRoundEnding | ObjectiveMatchOver))) return 0;
        const auto opens = std::find_if(stream.begin() + (now - stream.data()), stream.end(), GatesOpen);
        return opens == stream.end() ? 0 : static_cast<int>(opens->at + 1 - clock);
    }

    // How far a clip of the top bar has come in or gone, 0 to 1, by whether the objective's records have it shown. It turns
    // some time after they change.
    template<class Shown>
    float ObjectiveClipAt(std::span<const ObjectiveRecord> stream, float clock, Shown&& shown, float after = 0) {
        constexpr float TurnSeconds = 0.25f;
        const ObjectiveRecord* since = LastAt(stream, clock);
        if (!since) return 0;
        const bool now = shown(*since);
        while (since != stream.data() && clock - since->at < after + TurnSeconds && shown(since[-1]) == now)
            --since;
        const float turned = since == stream.data() ? 1 : EaseOut(std::clamp((clock - since->at - after) / TurnSeconds, 0.0f, 1.0f));
        return now ? turned : 1 - turned;
    }

    // Where the payload is while a push runs: its share of the attackers' route. The game sends progress about once a
    // second while the cart rolls on smoothly, so it goes in a straight line from one value to the next, taking at most a
    // second before the next arrived. A push starts with the last one's value until the game resets it, and the cart is
    // at the start meanwhile. The cart really rolls back 5 s after its pushers leave (TgPawn_SiegeEngine_Payload's
    // s_fTimeUntilMoveBackwards), but a lone value below the one before that the next climbs back over, or a step back
    // too small to see, is noise and holds the cart where it was.
    struct PayloadPlace {
        float share = 0;
        std::uint8_t attackers = NoTeam;
    };

    inline std::optional<PayloadPlace> PayloadAt(std::span<const ObjectiveRecord> stream, float clock) {
        constexpr float StepSeconds = 1, LongestLookAhead = 2, UnseenStepBack = 0.003f;
        const ObjectiveRecord* now = LastAt(stream, clock);
        if (!now || now->attackers == NoTeam || (now->flags & (ObjectiveRoundEnding | ObjectiveMatchOver))) return std::nullopt;
        const ObjectiveRecord* start = now;
        while (start != stream.data() && (start - 1)->attackers == now->attackers)
            --start;
        const ObjectiveRecord* moved = start;
        while (moved <= now && moved->payload == start->payload)
            ++moved;
        const ObjectiveRecord* streamEnd = stream.data() + stream.size();
        const auto rawShare = [&](const ObjectiveRecord* record) { return record < moved ? 0.0f : TrackShare(record->payload); };
        const auto valueBefore = [&](const ObjectiveRecord* record) -> const ObjectiveRecord* {
            for (const ObjectiveRecord* earlier = record; earlier != start;)
                if ((--earlier)->payload != record->payload) return earlier;
            return nullptr;
        };

        const auto valueAfter = [&](const ObjectiveRecord* record) -> const ObjectiveRecord* {
            for (const ObjectiveRecord* later = record + 1; later != streamEnd && later->attackers == record->attackers; ++later)
                if (later->payload != record->payload) return later;
            return nullptr;
        };

        const auto shareOf = [&](const ObjectiveRecord* record) {
            const float value = rawShare(record);
            const ObjectiveRecord* before = valueBefore(record);
            if (!before) return value;
            const float last = rawShare(before);
            if (value >= last) return value;
            const ObjectiveRecord* after = valueAfter(record);
            return last - value < UnseenStepBack || (after && rawShare(after) >= last) ? last : value;
        };

        PayloadPlace place{shareOf(now), now->attackers};
        const ObjectiveRecord* next = nullptr;
        for (const ObjectiveRecord* later = now + 1; later != stream.data() + stream.size() && later->at - clock <= LongestLookAhead; ++later)
            if (later->payload != now->payload) {
                if (later->attackers == now->attackers && now >= moved) next = later;
                break;
            }
        if (!next) return place;
        const ObjectiveRecord* arrived = now;
        while (arrived != start && (arrived - 1)->payload == now->payload && (arrived - 1)->at > next->at - StepSeconds)
            --arrived;
        const float from = (std::max)(arrived->at, next->at - StepSeconds);
        if (clock > from) place.share += (shareOf(next) - place.share) * std::clamp((clock - from) / (next->at - from), 0.0f, 1.0f);
        return place;
    }

    // 1 while the payload rolls forward, -1 while it rolls back, 0 while it stands.
    inline int PayloadRollsAt(std::span<const ObjectiveRecord> stream, float clock) {
        constexpr float Around = 0.25f;
        const auto before = PayloadAt(stream, clock - Around), after = PayloadAt(stream, clock + Around);
        if (!before || !after || before->attackers != after->attackers || before->share == after->share) return 0;
        return after->share > before->share ? 1 : -1;
    }

    // The share of an overtime that is left. While the attackers hold on, the game puts its end off several times a second,
    // and it stays whole.
    inline float OvertimeLeftAt(std::span<const ObjectiveRecord> stream, float clock) {
        constexpr float PutOffWithin = 0.5f;
        const ObjectiveRecord* now = LastAt(stream, clock);
        const float lasts = now ? (std::max)(now->pointOvertime, now->payloadOvertime) : 0;
        if (lasts <= 0) return 0;
        for (const auto* later = now + 1; later != stream.data() + stream.size() && later->at - now->at <= PutOffWithin; ++later)
            if (later->overtimeEndsAt > now->overtimeEndsAt) return 1;
        return std::clamp((now->overtimeEndsAt - clock) / lasts, 0.0f, 1.0f);
    }

    // A change in the objective worth a mark on a timeline. Starts of rounds and pushes are where skipping lands.
    enum class MomentKind {
        RoundStart,
        PushStart,
        Scored,
        Checkpoint,
        Overtime,
        RoundEnd
    };

    struct Moment {
        float at = 0;
        MomentKind kind = MomentKind::RoundStart;
        int team = -1;
    };

    // Every change between records in a stretch, each against the record before it, so a stretch starting mid-match reads as
    // it would from the start. Team scores are the points still needed, so a drop is a point scored.
    template<class Add>
    void ObjectiveMoments(std::span<const ObjectiveRecord> stream, float from, float to, Add&& add) {
        constexpr float LatestRead = 0.5f;
        const auto stretch = Window(stream, from, to + LatestRead);
        if (stretch.empty()) return;
        const ObjectiveRecord* before = stretch.data() == stream.data() ? nullptr : stretch.data() - 1;
        for (const auto& record : stretch) {
            const auto happened = [&](MomentKind kind, float at, int team = -1) {
                if (at >= from && at <= to) add(Moment{at, kind, team});
            };
            const auto rose = [&](std::uint32_t flags) { return (record.flags & flags) && !(before && (before->flags & flags)); };
            if (GatesOpen(record) && !(before && GatesOpen(*before))) happened(MomentKind::RoundStart, record.at);
            if (record.attackers != NoTeam && (!before || before->attackers != record.attackers)) {
                // The objective is read four times a second, but the push's own clock says when it began.
                const float began = record.secondEndsAt - record.secondLength;
                happened(MomentKind::PushStart, before && record.secondEndsAt > 0 && record.at - began < LatestRead ? std::clamp(began, before->at, record.at) : record.at, record.attackers);
            }
            for (const auto& team : record.teams)
                if (before)
                    for (const auto& earlier : before->teams)
                        if (earlier.team == team.team && team.team >= 0 && team.score < earlier.score) happened(MomentKind::Scored, record.at, team.team);
            if (rose(ObjectiveCheckpoint1) || rose(ObjectiveCheckpoint2)) happened(MomentKind::Checkpoint, record.at, record.attackers == NoTeam ? -1 : record.attackers);
            if (Overtime(record) && !(before && Overtime(*before))) happened(MomentKind::Overtime, record.at);
            if (rose(ObjectiveRoundEnding)) happened(MomentKind::RoundEnd, record.at);
            before = &record;
        }
    }

    // A value the HUD movie tweens: each step sets off in a straight line from wherever the one before had got to, as a new
    // tween on a property replaces the old. Steps are in time order.
    struct Tween {
        float at = 0, target = 0, seconds = 0;
    };

    inline float TweenedAt(float start, std::span<const Tween> steps, float clock) {
        float from = start, to = start, began = 0, seconds = 0;
        const auto at = [&](float moment) { return seconds <= 0 || moment >= began + seconds ? to : from + (to - from) * (moment - began) / seconds; };
        for (const Tween& step : steps) {
            if (step.at > clock) break;
            from = at(step.at);
            to = step.target;
            began = step.at;
            seconds = step.seconds;
        }
        return at(clock);
    }

    inline void SortTweens(std::vector<Tween>& steps) {
        std::stable_sort(steps.begin(), steps.end(), [](const Tween& a, const Tween& b) { return a.at < b.at; });
    }

    // The red marks round the crosshair that point to where damage came from (UIHudCenter): three by how hard the hit was,
    // then two of an explosion's.
    struct HitBearingKind {
        int mark = 0;
        float life = 0; // Seconds.
    };

    inline HitBearingKind HitBearingOf(float damage, bool explosion) {
        constexpr std::array<float, 5> Lives{1.25f, 2, 2.75f, 2, 2.75f};
        const int mark = explosion ? (damage < 500 ? 3 : 4) : damage < 350 ? 0 : damage < 700 ? 1 : 2;
        return {mark, Lives[static_cast<std::size_t>(mark)]};
    }

    struct HitBearingMotion {
        float down = 0, scale = 1, alpha = 0;
    };

    inline HitBearingMotion HitBearingAt(float age, float life) {
        constexpr float In = 0.067f, Settle = 0.1f;
        const float held = life * 0.267f;
        const std::array down{Tween{0, -40, In}, Tween{In, 20, Settle}, Tween{In + Settle, 0, Settle}};
        const std::array scale{Tween{0, 1.2f, In}, Tween{In, 0.8f, Settle}, Tween{In + Settle, 1, Settle}};
        const std::array alpha{Tween{0, 1, In}, Tween{held, 0, life - held}};
        return {TweenedAt(-80, down, age), TweenedAt(1.25f, scale, age), TweenedAt(0, alpha, age)};
    }

    // A kill or an assist as the HUD tells it, by player ID, 0 for no player. Combo is the killer's multi-kill count
    // with this one, 0 where the recording doesn't hold it.
    struct KillNote {
        float at = 0;
        int killer = 0, victim = 0, combo = 0;
        bool assist = false;
    };

    // The kill feed (UIHudKillFeed): each kill stays 8 seconds and fades for a quarter. A new one rises 60 into the lowest
    // place as the others move up a row, all in 0.15 seconds, and with four already up the oldest goes at once. Rows are
    // the guide's height apart.
    constexpr int FeedRows = 4;
    constexpr float FeedShown = 8, FeedFade = 0.25f, FeedMove = 0.15f, FeedRise = 60, FeedSpacing = 40.95f;
    struct FeedRow {
        std::size_t kill = 0;
        // Stage pixels below the newest row's place: 0 there, negative above it.
        float y = 0, alpha = 0;
    };

    // Kills are the feed's entries, oldest first. Only arrivals since the feed was last empty matter, so the walk starts there.
    inline std::vector<FeedRow> FeedAt(std::span<const KillNote> kills, float clock) {
        constexpr float Life = FeedShown + FeedFade;
        const auto end = static_cast<std::size_t>(std::upper_bound(kills.begin(), kills.end(), clock, [](float at, const KillNote& kill) { return at < kill.at; }) - kills.begin());
        if (!end || clock >= kills[end - 1].at + Life) return {};
        std::size_t first = end - 1;
        while (first > 0 && kills[first].at - kills[first - 1].at < Life)
            --first;
        struct Row {
            std::size_t kill;
            std::vector<Tween> y;
        };

        std::vector<Row> rows;
        for (std::size_t index = first; index < end; ++index) {
            const float at = kills[index].at;
            std::erase_if(rows, [&](const Row& row) { return at >= kills[row.kill].at + Life; });
            const auto count = rows.size();
            for (std::size_t place = 0; place < count; ++place)
                rows[place].y.push_back({at, -static_cast<float>(count - place) * FeedSpacing, FeedMove});
            if (count >= static_cast<std::size_t>(FeedRows)) rows.erase(rows.begin());
            rows.push_back({index, {{at, 0, FeedMove}}});
        }

        std::vector<FeedRow> shown;
        for (const Row& row : rows) {
            const float at = kills[row.kill].at;
            if (clock >= at + Life) continue;
            const Tween fades[] = {{at, 1, FeedMove}, {at + FeedShown, 0, FeedFade}};
            shown.push_back({row.kill, TweenedAt(FeedRise, row.y, clock), TweenedAt(0, fades, clock)});
        }
        return shown;
    }

    // What the game pays a player for and tells them with a line.
    enum class Reward : std::uint8_t {
        Kill,
        Assist,
        Durable,
        Healer,
        StrongDefense,
        DamageDealer,
        PointCaptured,
        PointControl,
        PointContesting,
        PushPayload,
        PayloadContesting
    };

    struct RewardNote {
        float at = 0;
        Reward what = Reward::Kill;
        int victim = 0; // By player ID, for kills and assists.
        int amount = 0; // Of credits, 0 where the recording doesn't hold it.
    };

    // The lines of the watched player's rewards under the crosshair (UIHudCredits' RewardInfo): one lands at 1.8 times its
    // size and settles in 0.15 seconds, holds, and fades over the last quarter of 3.75 seconds. Each newer one pushes it
    // down a step: the second place is at 0.9 size, the fourth and on fade at once. Y is the stage's 650 to 800.
    struct RewardShown {
        std::size_t note = 0;
        float y = 0, scale = 1, alpha = 0;
    };

    constexpr float RewardLife = 3.75f, RewardFadeAfter = 3.5f, RewardFade = 0.25f, RewardMove = 0.15f, RewardLanding = 1.8f;
    constexpr float RewardY = 650;
    inline std::vector<RewardShown> RewardsAt(std::span<const RewardNote> mine, float clock) {
        // Each is weighed against every later one, and the fifth back has already faded.
        constexpr std::size_t MostRewards = 8;
        auto newest = Window(mine, clock - RewardLife, clock);
        newest = newest.last((std::min)(newest.size(), MostRewards));
        std::vector<RewardShown> shown;
        for (const RewardNote& note : newest) {
            if (clock - note.at >= RewardLife) continue;
            const auto index = static_cast<std::size_t>(&note - mine.data());
            std::vector<Tween> y, scale{{note.at, 1, RewardMove}}, alpha{{note.at + RewardFadeAfter, 0, RewardFade}};
            for (const RewardNote& later : newest.subspan(static_cast<std::size_t>(&note - newest.data()) + 1)) {
                const auto place = static_cast<std::size_t>(&later - &note) + 1;
                if (place == 2) {
                    y.push_back({later.at, 700, RewardMove});
                    scale.push_back({later.at, 0.9f, RewardMove});
                } else if (place == 3) {
                    y.push_back({later.at, 750, RewardMove});
                } else {
                    y.push_back({later.at, 800, RewardMove});
                    alpha.push_back({later.at, 0, RewardMove});
                }
            }
            SortTweens(alpha);
            shown.push_back({index, TweenedAt(RewardY, y, clock), TweenedAt(RewardLanding, scale, clock), TweenedAt(1, alpha, clock)});
        }
        return shown;
    }

    // The big words over the middle (UIHudNotify): an accolade or an alert of the objective in the one clip.
    struct Announced {
        bool alert = false;
        std::size_t index = 0;
        float scale = 1, alpha = 0;
    };

    struct AnnounceMotion {
        float lasts = 0, turn = 0; // Seconds shown, and those it takes to come and to go.
        float size = 1, grown = 1; // Shown, and where it comes from and goes to.
    };

    constexpr AnnounceMotion AccoladeMotion{2, 0.1f, 1, 1.5f};
    // The game sets the width of the clip, whose drawing is 2023.5 wide, from 3840 to 1920.
    constexpr AnnounceMotion AlertMotion{3, 0.15f, 1920 / 2023.5f, 3840 / 2023.5f};

    // Accolades take turns, an alert takes the clip at once, and the first of their clocks to run out hides it, whatever it
    // shows by then. Arrivals are in time order; nothing before the first of them matters.
    inline std::optional<Announced> AnnouncedAt(std::span<const float> alerts, std::span<const float> accolades, float clock) {
        constexpr float Never = FLT_MAX;
        const auto alertsSoFar = static_cast<std::size_t>(std::upper_bound(alerts.begin(), alerts.end(), clock) - alerts.begin());
        std::size_t turns = 0;
        float turn = 0;
        for (const float arrival : accolades) {
            const float begins = turns ? (std::max)(arrival, turn + AccoladeMotion.lasts) : arrival;
            if (begins > clock) break;
            turn = begins;
            ++turns;
        }

        if (!alertsSoFar && !turns) return std::nullopt;
        const bool alert = alertsSoFar && (!turns || alerts[alertsSoFar - 1] >= turn);
        const float start = alert ? alerts[alertsSoFar - 1] : turn;
        const auto endOf = [&](bool any, float ends) { return any && ends > start ? ends : Never; };
        const float alertEnds = endOf(alertsSoFar > 0, alertsSoFar ? alerts[alertsSoFar - 1] + AlertMotion.lasts : 0);
        const float accoladeEnds = endOf(turns > 0, turn + AccoladeMotion.lasts);
        const AnnounceMotion& coming = alert ? AlertMotion : AccoladeMotion;
        const AnnounceMotion& going = alertEnds < accoladeEnds ? AlertMotion : AccoladeMotion;
        const float left = (clock - (std::min)(alertEnds, accoladeEnds)) / going.turn;
        if (left >= 1) return std::nullopt;
        const float shown = left > 0 ? 1 - left : (std::min)((clock - start) / coming.turn, 1.0f);
        return Announced{alert, alert ? alertsSoFar - 1 : turns - 1, std::lerp((left > 0 ? going : coming).grown, coming.size, shown), shown};
    }

    // The heal feed left of the crosshair (UIComponent_HealFeed): a portrait of each of up to five healers, with a "+"
    // rising from it for every heal. A healer takes the first free place from the right, and one arriving while all five
    // are taken shows nothing. A portrait comes in over 0.25 seconds from 1.5 times its size, glows while its heals come
    // less than 0.25 seconds apart, and goes 0.25 seconds after its last "+", shrinking to 0.75 as it fades.
    constexpr int HealPlaces = 5;
    constexpr float HealFade = 0.25f, HealPop = 0.15f;
    // The feed adds up each healer's heals and shows them every 0.01 seconds.
    constexpr float HealBatch = 0.01f;

    struct Heal {
        float at = 0;
        float raw = 0;
        float change = 0;
        std::uint8_t healer = 0;
        std::uint64_t seed = 0;
    };

    // By the heal before overhealing: under 100, under 500, or more.
    struct HealMarkSize {
        float rise = 0;
        float scale = 0;
        float seconds = 0;
        float alpha = 0;
    };

    inline HealMarkSize HealMarkSizeOf(float raw) {
        if (raw < 100) return {100, 1.2f, 0.75f, 0.8f};
        if (raw < 500) return {200, 2, 1, 1};
        return {300, 3, 1.5f, 1};
    }

    // A whole feed is gone this long after its last heal.
    constexpr float HealFeedQuiet = HealPop + 1.5f + HealFade;

    // One "+" from its portrait's middle in stage pixels: it pops out to a spot up to 20 to either side and about 30 up,
    // then rises at its size's pace, fading over the last 30% of that rise's length.
    struct HealMark {
        int place = 0;
        float x = 0;
        float y = 0;
        float scale = 0;
        float alpha = 0;
        float raw = 0;
        float change = 0;
    };

    inline HealMark HealMarkAt(const Heal& heal, int place, float age) {
        const HealMarkSize size = HealMarkSizeOf(heal.raw);
        Random random(heal.seed);
        const float across = random.Unit() * 2 - 1, up = random.Unit() * 2 - 1;
        const float landX = across * 20, landY = -30 - up * 5;
        const Tween x[] = {{0, landX, HealPop}, {HealPop, landX + across * 5, size.seconds}};
        const Tween y[] = {{0, landY, HealPop}, {HealPop, landY - size.rise, size.seconds}};
        const Tween scale[] = {{0, size.scale, HealPop}};
        const Tween alpha[] = {{0, size.alpha, HealPop}, {0.7f * size.seconds, 0, 0.3f * size.seconds}};
        return {place, TweenedAt(0, x, age), TweenedAt(0, y, age), TweenedAt(0, scale, age), TweenedAt(0, alpha, age), heal.raw, heal.change};
    }

    struct HealPortrait {
        int place = 0;
        std::uint8_t healer = 0;
        float scale = 1;
        float alpha = 0;
        float glow = 0;
    };

    struct HealFeedShown {
        std::vector<HealPortrait> portraits;
        // Over every portrait.
        std::vector<HealMark> marks;
    };

    // Heals onto one player in time order, starting at least HealFeedQuiet after any heal before them.
    inline HealFeedShown HealFeedAt(std::span<const Heal> heals, float clock) {
        struct Place {
            std::uint8_t healer = NoStreamPlayer; // Holding the place; the portrait may still be fading after it lets go.
            std::uint8_t shown = NoStreamPlayer;
            float marksEnd = 0;
            float glowUntil = -1;
            std::vector<Tween> scale, alpha, glow;
            std::vector<Heal> marks;
        };

        std::array<Place, HealPlaces> places{};
        // Lets go of places and puts out glows whose time came by this moment.
        const auto settle = [&](float moment) {
            for (Place& place : places) {
                if (place.glowUntil >= 0 && place.glowUntil <= moment) {
                    place.glow.push_back({place.glowUntil, 0, HealFade});
                    place.glowUntil = -1;
                }
                const float leaves = place.marksEnd + HealFade;
                if (place.healer != NoStreamPlayer && leaves <= moment) {
                    place.alpha.push_back({leaves, 0, HealFade});
                    place.scale.push_back({leaves, 0.75f, HealFade});
                    place.healer = NoStreamPlayer;
                }
            }
        };

        std::vector<Heal> batched;
        for (const Heal& heal : heals) {
            if (heal.at > clock) break;
            const auto same = std::find_if(batched.rbegin(), batched.rend(), [&](const Heal& each) { return each.healer == heal.healer; });
            if (same != batched.rend() && heal.at - same->at < HealBatch) {
                same->raw += heal.raw;
                same->change += heal.change;
                continue;
            }
            batched.push_back(heal);
        }

        for (const Heal& heal : batched) {
            settle(heal.at);
            auto place = std::find_if(places.begin(), places.end(), [&](const Place& each) { return each.healer == heal.healer; });
            if (place == places.end()) place = std::find_if(places.begin(), places.end(), [](const Place& each) { return each.healer == NoStreamPlayer; });
            if (place == places.end()) continue;
            if (place->healer == NoStreamPlayer) {
                place->healer = place->shown = heal.healer;
                place->scale.insert(place->scale.end(), {{heal.at, 1.5f, 0}, {heal.at, 1, HealFade}});
                place->alpha.insert(place->alpha.end(), {{heal.at, 0, 0}, {heal.at, 1, HealFade}});
                place->glowUntil = -1;
            }
            if (place->glowUntil < 0) place->glow.push_back({heal.at, 1, HealFade});
            place->glowUntil = heal.at + HealFade;
            std::erase_if(place->marks, [&](const Heal& mark) { return mark.at + HealPop + HealMarkSizeOf(mark.raw).seconds <= heal.at; });
            place->marks.push_back(heal);
            place->marksEnd = (std::max)(place->marksEnd, heal.at + HealPop + HealMarkSizeOf(heal.raw).seconds);
        }
        settle(clock);

        HealFeedShown shown;
        for (int index = 0; index < HealPlaces; ++index) {
            const Place& place = places[static_cast<std::size_t>(index)];
            if (place.shown == NoStreamPlayer) continue;
            const float alpha = TweenedAt(0, place.alpha, clock);
            if (alpha <= 0) continue;
            shown.portraits.push_back({index, place.shown, TweenedAt(1, place.scale, clock), alpha, TweenedAt(0, place.glow, clock)});
            for (const Heal& mark : place.marks) {
                const float age = clock - mark.at;
                if (age < HealPop + HealMarkSizeOf(mark.raw).seconds) shown.marks.push_back(HealMarkAt(mark, index, age));
            }
        }
        return shown;
    }

    // An ability's targeter over whoever it is aimed at (UIComponent_Targeter). The game picks the target on its player's
    // own machine and never sends it, so here the target is whoever the ability next lands on: a marker comes in
    // `lead` seconds before a run of landings on one player, at most `gap` apart, and stays for `hold` after the run's
    // first landing, or its last when `wholeRun`. It fades in and out over the targeter's 0.2 seconds, and is only ever on
    // one player at a time.
    struct Landing {
        float at = 0;
        std::uint8_t target = 0;
    };

    struct TargetRule {
        float lead = 0;
        float gap = 0;
        float hold = 0;
        bool wholeRun = false;
    };

    struct TargetShown {
        std::uint8_t target = 0;
        float alpha = 0;
    };

    constexpr float TargeterFade = 0.2f;

    // Landings in time order, from at least `gap` before any run that may still show.
    inline std::optional<TargetShown> TargetAt(std::span<const Landing> landings, const TargetRule& rule, float clock) {
        float shownUntil = -FLT_MAX;
        std::optional<TargetShown> shown;
        for (std::size_t first = 0; first < landings.size();) {
            std::size_t last = first;
            while (last + 1 < landings.size() && landings[last + 1].target == landings[first].target && landings[last + 1].at - landings[last].at <= rule.gap)
                ++last;
            const float from = (std::max)(landings[first].at - rule.lead, shownUntil), until = (rule.wholeRun ? landings[last].at : landings[first].at) + rule.hold;
            if (from > clock) break;
            if (until > from) {
                const float alpha = (std::min)(std::clamp((clock - from) / TargeterFade, 0.0f, 1.0f), std::clamp(1 - (clock - until) / TargeterFade, 0.0f, 1.0f));
                if (alpha > 0 && (!shown || alpha >= shown->alpha)) shown = TargetShown{landings[first].target, alpha};
                shownUntil = until;
            }
            first = last + 1;
        }
        return shown;
    }

    inline AbilityState AbilityAt(std::span<const AbilityRecord> stream, float clock) {
        AbilityState state;
        const auto* record = LastAt(stream, clock);
        if (!record) return state;
        state.device = record->device;
        state.active = (record->flags & AbilityActive) && ((record->flags & AbilityOpenEnded) || clock < record->activeEnds);
        if (clock < record->cooldownEnds && record->cooldownEnds > record->cooldownStart) {
            state.cooldownLeft = record->cooldownEnds - clock;
            state.cooldownLength = record->cooldownEnds - record->cooldownStart;
        }
        return state;
    }

    // As their own screen has it: they use it at acting, `lead` seconds ahead of the server's word, by which alone it cools
    // down.
    inline AbilityState AbilityShownAt(std::span<const AbilityRecord> stream, float acting, float lead) {
        AbilityState state = AbilityAt(stream, acting);
        const AbilityState told = AbilityAt(stream, acting - lead);
        state.cooldownLeft = told.cooldownLeft;
        state.cooldownLength = told.cooldownLength;
        return state;
    }
} // namespace MatchLedger::Playback
