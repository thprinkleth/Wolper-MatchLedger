#include "Ui/MatchLedgerUiFightScene.h"

namespace MatchLedger::Ui::Detail {

    namespace {
        // How many times as wide as its table says the deployable's area is with the talent and cards its owner took.
        float Widened(const ChampionAssets::PieceLook& look, const PlayerStreams& owner) {
            if (look.widenedBy.empty()) return 1;
            const auto loadouts = HeldLoadouts(owner.loadout.View());
            if (loadouts.empty()) return 1;
            const LoadoutRecord& taken = loadouts.back();
            const auto share = [&look](int device, int level) {
                const auto found = look.widenedBy.find(device);
                return found == look.widenedBy.end() ? 0.0f : found->second * static_cast<float>(level);
            };
            float wide = 1 + share(taken.talent, 1);
            for (std::size_t slot = 0; slot < std::size(taken.cards); ++slot)
                wide += share(taken.cards[slot], taken.cardLevels[slot]);
            return wide;
        }
    } // namespace

    std::vector<Effects::Placed> OverItsArea(std::span<const Effects::Placed> systems, const ChampionAssets::PieceLook& look, const PlayerStreams& owner) {
        std::vector<Effects::Placed> over(systems.begin(), systems.end());
        const float wide = Widened(look, owner);
        if (wide == 1) return over;
        const auto area = ChampionAssets::AreaParameters(look.radius * wide);
        for (auto& placed : over) {
            if (Effects::IsDecal(placed.system)) {
                placed.scale *= wide;
            } else {
                placed.system = Effects::WithParameters(placed.system, area);
            }
        }
        return over;
    }

} // namespace MatchLedger::Ui::Detail
