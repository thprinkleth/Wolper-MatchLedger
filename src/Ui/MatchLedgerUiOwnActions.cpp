#include "Ui/MatchLedgerUiOwnActions.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <memory>
#include <mutex>
#include <utility>

namespace MatchLedger::Ui::Detail {

    namespace {
        enum class Part : std::uint8_t {
            None,
            Begin,
            End,
            Reload
        };

        Part PartOf(EventCode code) {
            switch (code) {
                case EventCode::BuildUp:
                case EventCode::Start:
                case EventCode::Fire:
                case EventCode::FireNoSim:
                case EventCode::FireMulti:
                    return Part::Begin;
                case EventCode::Stop:
                case EventCode::Interrupt:
                case EventCode::InterruptAlternate:
                    return Part::End;
                case EventCode::Reload:
                    return Part::Reload;
                default:
                    return Part::None;
            }
        }

        Part PartOf(OwnActionKind kind) {
            switch (kind) {
                case OwnActionKind::Press:
                case OwnActionKind::Start:
                    return Part::Begin;
                case OwnActionKind::Stop:
                    return Part::End;
                case OwnActionKind::Reload:
                    return Part::Reload;
            }
            return Part::None;
        }

        // One of a device's doings: by which device and part of a use, then by time.
        struct Doing {
            int of = 0;
            float at = 0;
            float later = 0; // How much later than the server's word of it, for the answered ones.
        };

        constexpr int Parts = 4;

        int Key(std::uint8_t slot, Part part) {
            return slot * Parts + static_cast<int>(part);
        }

        Part PartOf(const Doing& doing) {
            return static_cast<Part>(doing.of % Parts);
        }

        void Sort(std::vector<Doing>& doings) {
            std::ranges::sort(doings, {}, [](const Doing& each) { return std::pair(each.of, each.at); });
        }

        const Doing* Nearest(std::span<const Doing> doings, int of, float at) {
            const auto after = std::ranges::lower_bound(doings, std::pair(of, at), {}, [](const Doing& each) { return std::pair(each.of, each.at); });
            const Doing* next = after != doings.end() && after->of == of ? &*after : nullptr;
            const Doing* before = after != doings.begin() && std::prev(after)->of == of ? &*std::prev(after) : nullptr;
            return next && before ? (at - before->at < next->at - at ? before : next) : next ? next : before;
        }

        // The own events' times moved to the presses they answer.
        class Mover {
        public:
            Mover(std::span<const FlashRecord> flash, std::uint8_t player, std::span<const OwnActionRecord> actions, float lead) {
                std::vector<Doing> events;
                std::vector<Doing> presses;
                for (const FlashRecord& event : flash)
                    if (const Part part = PartOf(static_cast<EventCode>(event.code)); event.player == player && part != Part::None) events.push_back({Key(event.slot, part), event.at});
                for (const OwnActionRecord& action : actions)
                    if (const Part part = PartOf(action.kind); part != Part::None) presses.push_back({Key(action.slot, part), action.at + lead});
                Sort(events);
                Sort(presses);

                // What the server cuts short goes on in their game until the word of it is there, a lead after the server's end.
                constexpr float WordTaken = 0.05f;
                const float latestEnd = (std::max)(lead + WordTaken, LongestAnswer);
                for (const Doing& press : presses) {
                    const Doing* event = Nearest(events, press.of, press.at);
                    if (!event || Nearest(presses, press.of, event->at) != &press) continue;
                    const float later = press.at - event->at;
                    if (later >= -LongestAnswer && later <= (PartOf(press) == Part::End ? latestEnd : LongestAnswer)) answered_.push_back({press.of, event->at, later});
                }
            }

            // What comes with an answered event, as a shot does with its device's start, moves with it.
            float Later(std::uint8_t slot, Part part, float at) const {
                constexpr float SameTick = 0.01f;
                const Doing* with = part == Part::None ? nullptr : Nearest(answered_, Key(slot, part), at);
                return with && std::abs(with->at - at) <= SameTick ? with->later : 0;
            }

        private:
            std::vector<Doing> answered_;
        };

        OwnDoings Moved(const PlayerStreams& streams, std::span<const FlashRecord> flash, std::uint8_t slot, std::span<const OwnActionRecord> actions, float lead) {
            const Mover mover(flash, slot, actions, lead);
            OwnDoings own;
            // A device's doings keep their order.
            std::array<float, 256> last;
            last.fill(-FLT_MAX);
            for (FlashRecord event : flash) {
                if (event.player != slot) continue;
                const auto code = static_cast<EventCode>(event.code);
                if (const Part part = PartOf(code); part != Part::None) {
                    event.at = (std::max)(event.at + mover.Later(event.slot, part, event.at), last[event.slot]);
                    last[event.slot] = event.at;
                }
                // Only the server makes these, so their game has them no sooner than the recording.
                if (code == EventCode::PawnGeneric1 || code == EventCode::PawnGeneric2) event.at += lead;
                own.flash.push_back(event);
            }
            // The server says nothing of a second press while it reloads, but the player's own game starts the reload over.
            for (const OwnActionRecord& action : actions) {
                constexpr float SameReload = 0.3f;
                if (action.kind != OwnActionKind::Reload) continue;
                const float at = action.at + lead;
                const auto reload = [&](const FlashRecord& each) { return each.player == slot && each.slot == action.slot && each.code == static_cast<std::uint8_t>(EventCode::Reload); };
                if (std::ranges::none_of(Window(flash, at - SameReload, at + SameReload), reload)) own.flash.push_back({at, 0, action.seconds, slot, action.slot, static_cast<std::uint8_t>(EventCode::Reload), action.mode});
            }
            std::ranges::stable_sort(own.flash, {}, &FlashRecord::at);

            for (std::size_t ability = 0; ability < own.abilities.size(); ++ability) {
                const std::uint8_t equip = static_cast<std::uint8_t>(ChampionMoves::AbilityEquipSlotOf[ability]);
                float before = -FLT_MAX;
                for (AbilityRecord record : streams.abilities[static_cast<std::size_t>(AbilityIndex(equip))].View()) {
                    const float later = mover.Later(equip, PartOf(static_cast<EventCode>(record.code)), record.at);
                    if (record.activeEnds >= record.at) record.activeEnds += later;
                    record.at = before = (std::max)(record.at + later, before);
                    own.abilities[ability].push_back(record);
                }
            }

            float before = -FLT_MAX;
            for (ShotRecord shot : streams.shots.View()) {
                shot.at = before = (std::max)(shot.at + mover.Later(shot.slot, Part::Begin, shot.at), before);
                own.shots.push_back(shot);
            }
            return own;
        }
    } // namespace

    const OwnDoings* OwnDoingsOf(const Snapshot& s, int id) {
        const Player* player = PlayerById(s, id);
        if (!player || !player->local || s.replay || s.active || s.following || !s.streams) return nullptr;
        const auto actions = s.streams->OwnActions().View();
        const PlayerStreams* streams = s.StreamsOf(id);
        const int slot = SlotOfPlayer(s, id);
        if (!streams || slot < 0) return nullptr;

        struct Kept {
            std::weak_ptr<const Streams> streams;
            OwnDoings doings;
        };
        static std::mutex mutex;
        static Kept kept;
        std::scoped_lock lock(mutex);
        if (kept.streams.lock() != s.streams) kept = {s.streams, Moved(*streams, s.streams->OwnFlash(static_cast<std::size_t>(slot)), static_cast<std::uint8_t>(slot), actions, static_cast<float>(ActionsLead(s, id)))};
        return &kept.doings;
    }

} // namespace MatchLedger::Ui::Detail
