#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace MatchLedger {
    // A heal arrives without the device that made it, so it is put to the healer's listed heal source
    // (HealSourcesData.inc) whose trigger came recently enough before it. Where several fit, the heal's size decides,
    // and a heal another open source's size fits about as well, that no size fits well, or that a source without a
    // size could have made, is unsure. A heal a summon made is its summoning ability's for sure.
    // Uses and kills must be fed in time order, and a heal resolved only once everything up to LateUse after it is in.
    class HealSources {
    public:
        struct Heal {
            int healer = 0;
            int recipient = 0;
            double at = 0;
            double requested = 0;
            // DATA_SET_BOTS ID when the healer's summon made the heal, else 0.
            int summonBot = 0;
            // The effect groups the recipient carries; none when not known. An unsure heal is not a source's whose
            // marks (WOLPER_HEAL_MARK) the recipient lacks, nor a targeted source's (WOLPER_HEAL_TARGETED) last cast
            // on someone else.
            std::optional<std::span<const int>> recipientEffects;
        };

        struct Resolution {
            // The equip slot the heal counts to, or 0 when none of the healer's listed sources fits.
            int slot = 0;
            // Bit per equip slot that could as well have made it; 0 when the heal is sure.
            std::uint64_t alternatives = 0;
        };

        // Equip slots that stand for a passive (EQP_REGEN) and for items (EQP_BURN_CARD).
        static constexpr int PassiveSlot = 13;
        static constexpr int ItemSlot = 8;
        // A use can be flashed this long after the heal it made.
        static constexpr double LateUse = 0.1;
        // Equip slots whose use can open a source's window.
        static constexpr std::array<unsigned, 5> TriggerSlots = {1, 2, 3, 4, 16};

        void Clear();
        void Use(int player, unsigned slot, double at);
        // A StartFire and the ally it was cast on (0 when none or not known).
        void Cast(int player, unsigned slot, double at, int target);
        void KillOrAssist(int player, double at);
        // Every heal the player made, on themselves too, before any heal around it is resolved.
        void Healed(int healer, int recipient, double at, double requested);
        Resolution Resolve(const Heal& heal, std::span<const int> equipped) const;

    private:
        // The newest N of what was added, in no order.
        template<class T, std::size_t N>
        class Ring {
        public:
            void Add(const T& item) {
                items_[next_] = item;
                next_ = (next_ + 1) % N;
                count_ = (std::min)(count_ + 1, N);
            }

            std::span<const T> Kept() const {
                return {items_.data(), count_};
            }

        private:
            std::array<T, N> items_{};
            std::size_t count_ = 0;
            std::size_t next_ = 0;
        };

        struct CastOn {
            double at = 0;
            int target = 0;
        };

        struct HealMade {
            double at = 0;
            int recipient = 0;
            double requested = 0;
        };

        struct Player {
            int id = 0;
            std::array<Ring<double, 8>, TriggerSlots.size()> uses{};
            std::array<Ring<CastOn, 4>, TriggerSlots.size()> casts{};
            Ring<double, 8> kills;
            // Enough for an area heal on five players every 0.1 s across the time a heal waits to be resolved.
            Ring<HealMade, 32> heals;
        };

        // Whether the healer cast on castSlot within window before the heal, every time on another known player.
        bool CastOnOthersOnly(const Player& player, int castSlot, double window, const Heal& heal) const;
        // Whether the healer healed someone else by the same amount at the same moment, which an area heal does.
        bool HasTwin(const Player& player, const Heal& heal) const;

        Player& Get(int id);
        const Player* Find(int id) const;

        std::vector<Player> players_;
    };
} // namespace MatchLedger
