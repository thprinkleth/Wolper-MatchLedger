#include "FightView/MatchLedgerFightPoseInternal.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <optional>
#include <ranges>
#include <span>
#include <vector>

#include "src/Game/ChampionNames.h"

namespace MatchLedger::FightPose {
    namespace Detail {
        namespace {
            // Shots closer together than this are one burst. With a tree that couldn't be read, a burst also loops its clip
            // from the first shot, where a read tree says for itself when a clip starts over.
            constexpr float ShotsApart = 0.3f;
            // The alternate fire's place among the abilities.
            constexpr int AltFire = 0;
            // How clips blend when the tree couldn't be read. Most trees blend a shot in at once and out over 0.2 s.
            constexpr ChampionMoves::SlotPlay UnreadFirePlay{0, 0.2f}, UnreadReloadPlay{0.06f, 0.12f}, UnreadAbilityPlay{0.08f, 0.15f};

            bool OfWeapon(const FlashRecord& record, const Doings& doings) {
                return record.player == doings.slot && record.slot == WeaponSlot;
            }

            // The recorder closes what a death left running a moment after the respawn, also a use that began by then.
            bool ClosedByRespawn(const AbilityRecord& record, float started) {
                constexpr float ClosedLate = 0.05f;
                return record.code == 0 && record.at - started <= ClosedLate;
            }

            // A stop with the next start this soon after it is a trigger pulled again at once, which the firing goes on through.
            constexpr float PulledAgain = 0.1f;

            // When the weapon stopped firing after a start, FLT_MAX when no event says so soon after: it then goes on.
            float WeaponStopAfter(const Doings& doings, float start) {
                constexpr float Soon = 1.5f;
                if (!HasEvents(doings)) return FLT_MAX;
                float stopped = FLT_MAX;
                for (const auto& record : Window(doings.flash, start, start + Soon)) {
                    if (!OfWeapon(record, doings) || record.at <= start) continue;
                    if (Is(record, EventCode::Start)) {
                        if (stopped < FLT_MAX && record.at - stopped >= PulledAgain) return stopped;
                        stopped = FLT_MAX;
                    } else if (stopped == FLT_MAX && IsStop(record)) {
                        stopped = record.at;
                    }
                }
                return stopped;
            }

            // Whether the weapon is between a start and its stop.
            bool ShootsAt(const Doings& doings, float moment) {
                constexpr float LookBack = 1.5f;
                const auto before = Window(doings.flash, moment - LookBack, moment);
                const auto start = std::find_if(before.rbegin(), before.rend(), [&](const FlashRecord& record) { return OfWeapon(record, doings) && Is(record, EventCode::Start); });
                return start != before.rend() && WeaponStopAfter(doings, start->at) > moment;
            }

            // The weapon's first Start after a moment, `until` where none comes before it.
            float WeaponStartAfter(const Doings& doings, float after, float until) {
                if (!HasEvents(doings)) return until;
                for (const auto& record : Window(doings.flash, after, until))
                    if (record.at > after && OfWeapon(record, doings) && Is(record, EventCode::Start)) return record.at;
                return until;
            }

            // When the pawn of a point's life spawned: its points join up back to there, where a death left a gap.
            float SpawnedAt(std::span<const TrackRecord> points, int index) {
                int first = index;
                while (first > 0 && points[first].at - points[first - 1].at <= LongestTrackGap)
                    --first;
                return points[first].at;
            }

            // Ring codes: a device form's PlayToggleTransitionAnimations to on and to off, and its Generic1.
            constexpr std::uint8_t ToggleOn = 0x56, ToggleOff = 0x57, Generic1 = 0x50;
            // The longest use of a device looked for: Imanis hold a full shot for up to half a minute, with no event between.
            constexpr float LongestHold = 30;

            // As the game switches every toggle of the tree, whichever device asks: the newest ToggleOn starts the clip in and
            // a ToggleOff the clip back (Kinessa's scope). The forms of weapons charged by holding (TgDeviceForm_LongbowInhand,
            // _AtlasInhand, _ImaniInhandFire) switch them straight off as the charge is let go (Generic1) or interrupted.
            // The way in ends at the toggling device's Fire (FirePreHitDelay), the way out at its Generic1 (FiringEndTransition).
            ToggleState ToggledByEvents(const Doings& doings, float clock) {
                constexpr float LookBack = 30, LongestWayOut = 1;
                ToggleState state;
                const auto mine = [&doings](const FlashRecord& record) { return record.player == doings.slot; };
                const auto toggling = [&doings](const FlashRecord& record) { return record.slot < 64 && ((doings.togglingEquips >> record.slot) & 1); };
                const auto before = Window(doings.flash, clock - LookBack, clock);
                const auto on = std::find_if(before.rbegin(), before.rend(), [&](const FlashRecord& record) { return mine(record) && (record.code == ToggleOn || (Is(record, EventCode::Start) && toggling(record))); });
                if (on == before.rend()) return state;
                state.from = on->at;
                state.until = FLT_MAX;
                // A device that switches them itself, from its StartFire and StopFire, flashes no ring for it.
                if (on->code != ToggleOn) {
                    state.wayIn = state.wayOut = doings.toggleSeconds;
                    for (const FlashRecord& record : Window(doings.flash, std::nextafter(on->at, FLT_MAX), clock)) {
                        if (!mine(record) || record.slot != on->slot) continue;
                        if (Is(record, EventCode::Stop) || Is(record, EventCode::Interrupt) || Is(record, EventCode::InterruptAlternate)) {
                            state.until = record.at;
                            break;
                        }
                    }
                    return state;
                }
                for (const FlashRecord& record : Window(doings.flash, std::nextafter(on->at, FLT_MAX), clock + LookBack)) {
                    if (!mine(record)) continue;
                    if (record.code == ToggleOn || record.code == ToggleOff || (record.slot == on->slot && record.code == Generic1)) break;
                    if (record.slot == on->slot && Is(record, EventCode::Fire)) {
                        state.wayIn = record.at - on->at;
                        break;
                    }
                }
                const auto since = Window(doings.flash, on->at, clock);
                for (const FlashRecord& record : since) {
                    if (!mine(record) || &record == &*on) continue;
                    const bool back = record.code == ToggleOff;
                    const bool letGo = record.slot == on->slot && (Is(record, EventCode::Interrupt) || Is(record, EventCode::InterruptAlternate) || Is(record, EventCode::Stop) || record.code == Generic1);
                    if (!back && !letGo) continue;
                    // Kinessa's scope is interrupted with its ToggleOff at the same moment.
                    const auto atOnce = Window(doings.flash, record.at, record.at);
                    state.until = record.at;
                    state.snapped = !back && std::none_of(atOnce.begin(), atOnce.end(), [&](const FlashRecord& other) { return mine(other) && other.code == ToggleOff; });
                    break;
                }
                if (state.snapped || state.until == FLT_MAX) return state;
                for (const FlashRecord& record : Window(doings.flash, state.until, state.until + LongestWayOut))
                    if (mine(record) && record.slot == on->slot && record.code == Generic1) {
                        state.wayOut = record.at - state.until;
                        break;
                    }
                return state;
            }

            // Recordings without ring events: the alternate fire's newest use switches them, from its Fire when the game's
            // device form switches them there (TgDeviceForm_ToggleWithLockout), or from its start for a use with no Fire, until
            // the use is over.
            ToggleState ToggledByAltFire(const ChampionMoves::Toggled& toggled, const Doings& doings, const TrackRecord& point, float clock) {
                ToggleState state;
                if (!toggled.withAltFire) return state;
                const auto stream = doings.abilities[AltFire];
                if (stream.empty()) {
                    if (point.flags & TrackActiveAlt) state.from = -FLT_MAX, state.until = FLT_MAX;
                    return state;
                }
                const auto isFire = [](const AbilityRecord& record) { return record.code == static_cast<std::uint8_t>(EventCode::Fire); };
                // A device that flashes a Fire in its uses switches at it, and a use cut short before it never switched, which
                // leaves the use before it still switching back.
                constexpr std::size_t EnoughToTell = 32;
                const auto early = stream.first((std::min)(stream.size(), EnoughToTell));
                const bool firesInUses = std::any_of(early.begin(), early.end(), isFire);
                auto use = LatestUse(doings, AltFire, clock);
                for (int tries = 0; tries < 2 && use && use->end > use->start; ++tries) {
                    const auto inUse = Window(stream, use->start, use->end);
                    const auto fired = std::find_if(inUse.begin(), inUse.end(), isFire);
                    if (fired != inUse.end() || !firesInUses) {
                        state.from = fired != inUse.end() ? fired->at : use->start;
                        state.until = use->end;
                        break;
                    }
                    use = LatestUse(doings, AltFire, std::nextafter(use->start, -FLT_MAX));
                }
                return state;
            }
        } // namespace

        ToggleState ToggledAt(const Clips& clips, const ChampionMoves::Toggled& toggled, const Doings& doings, const TrackRecord& point, float clock) {
            ToggleState state = HasEvents(doings) ? ToggledByEvents(doings, clock) : ToggledByAltFire(toggled, doings, point, clock);
            state.on = state.OnAt(clock);
            if (state.from == FLT_MAX || state.from == -FLT_MAX || clock < state.from) return state;
            const float in = toggled.intro >= 0 ? SecondsOf(clips, toggled.intro) : 0, out = toggled.outro >= 0 && !state.snapped ? SecondsOf(clips, toggled.outro) : 0;
            const float inRate = state.wayIn > 0 && in > 0 ? in / state.wayIn : 1;
            if (state.on) {
                state.since = (clock - state.from) * inRate;
                return state;
            }

            // Switched back halfway in, the node turns round (StartTransition takes a share): the clip out starts as far
            // from its end as the clip in had got from its start, and plays what is left of it over the way out.
            float start = 0;
            if (const float gotIn = (state.until - state.from) * inRate; in > 0 && gotIn < in) {
                state.reached = false;
                start = (1 - gotIn / in) * out;
            }
            if (toggled.outByShot && ShootsAt(doings, state.until)) state.wayOut = 0;
            const float outRate = state.wayOut > 0 && out > start ? (out - start) / state.wayOut : 1;
            state.since = start + (clock - state.until) * outRate;
            return state;
        }

        // Whether the stance the toggles switch to stands: once the clip into it is over, and through the clip back out.
        bool InToggledStance(const Clips& clips, const ChampionMoves::Toggled& toggled, const ToggleState& toggle) {
            if (toggled.stance.idle < 0) return false;
            if (toggle.on) return toggle.since >= (toggled.intro >= 0 && toggle.since != FLT_MAX ? SecondsOf(clips, toggled.intro) : 0);
            return toggle.reached && !toggle.snapped && toggled.outro >= 0 && toggle.since < SecondsOf(clips, toggled.outro);
        }
        namespace {
            std::optional<Burst> LatestBurst(std::span<const TrackRecord> points, int index, float clock, std::uint32_t flag, float seconds) {
                int at = index;
                while (at >= 0 && !(points[at].flags & flag) && clock - points[at].at < seconds)
                    --at;
                if (at < 0 || !(points[at].flags & flag) || clock - points[at].at >= seconds) return std::nullopt;
                Burst burst{points[at].at, points[at].at};
                float beforeLast = -FLT_MAX;
                for (int earlier = at - 1; earlier >= 0 && burst.first - points[earlier].at < seconds; --earlier) {
                    if (!(points[earlier].flags & flag)) continue;
                    if (beforeLast == -FLT_MAX) beforeLast = points[earlier].at;
                    burst.first = points[earlier].at;
                }
                burst.start = burst.last - beforeLast >= ShotsApart ? burst.last : burst.first;
                return burst;
            }

            bool EndsCharge(const FlashRecord& record) {
                return record.code == Generic1 || record.code == ToggleOff || Is(record, EventCode::Interrupt) || Is(record, EventCode::InterruptAlternate) || Is(record, EventCode::Stop);
            }

            // The weapon's latest shot whose clip hasn't ended yet. Its play ends at `ends`, after which it holds where
            // it is while it blends out.
            std::optional<float> ChargeAt(const Doings& doings, std::uint8_t equip, float fullCharge, float shot) {
                constexpr float SameMoment = 0.05f;
                if (!HasEvents(doings) || fullCharge <= 0) return std::nullopt;
                const auto ofDevice = [&](const FlashRecord& record) { return record.player == doings.slot && record.slot == equip; };
                const auto before = Window(doings.flash, shot - LongestHold, shot + SameMoment);
                const auto on = std::find_if(before.rbegin(), before.rend(), [&](const FlashRecord& record) { return ofDevice(record) && record.code == ToggleOn; });
                if (on == before.rend()) return std::nullopt;
                for (const FlashRecord& record : Window(doings.flash, on->at, shot + SameMoment)) {
                    if (!ofDevice(record) || &record == &*on) continue;
                    if (EndsCharge(record)) return std::clamp((record.at - on->at) / fullCharge, 0.0f, 1.0f);
                }
                return std::nullopt;
            }

            // The clip a charged shot plays: the last whose share the charge has reached, as the trees name their children
            // (Sha Lin's "0%" quarter draw to "100%" full one). -1 for none.
            int ChargedClip(std::span<const std::pair<float, int>> byCharge, float fullCharge, const Doings& doings, std::uint8_t equip, float shot) {
                if (byCharge.empty()) return -1;
                const auto charge = ChargeAt(doings, equip, fullCharge, shot);
                if (!charge) return -1;
                int chosen = byCharge.front().second;
                for (const auto& [share, clip] : byCharge)
                    if (share <= *charge) chosen = clip;
                return chosen;
            }

            // The rate a shot's clip plays at where the tree fits it to the refire time its Start carried, 1 for a time not known.
            float ShotRate(const ChampionMoves::DurationFit& fit, const ChampionMoves::SlotPlay& play, float clipSeconds, float refire) {
                constexpr float LongestRefire = 3;
                if (refire <= 0 || refire >= LongestRefire || clipSeconds <= 0) return 1;
                return play.fitsDuration ? clipSeconds / refire * play.rateScale : fit.RateFor(clipSeconds, refire);
            }

            // The weapon's Start that a shot came from, null where the recording has none.
            const FlashRecord* StartOfShot(const Doings& doings, float shot) {
                constexpr float LongestWindUp = 1.5f;
                if (!HasEvents(doings)) return nullptr;
                const auto before = Window(doings.flash, shot - LongestWindUp, shot);
                const auto start = std::find_if(before.rbegin(), before.rend(), [&](const FlashRecord& record) { return OfWeapon(record, doings) && Is(record, EventCode::Start); });
                return start == before.rend() ? nullptr : &*start;
            }

            // How far a shot's clip has gone over into its held one, for a weapon firing since `from` and stopped at `stopped`, that
            // stood at `share` then. Each tick aims for the part of the seconds fired so far, a blend's time away, so it trails
            // that by an exponential; a stop leaves it the way to where it was aiming (UTgAnimBlendByRecoilTime::TickAnim).
            float HeldShareAt(const ChampionMoves::Shots::Held& held, float share, float from, float stopped, float clock) {
                const auto kept = [&held](float seconds) { return held.blend > 0 ? std::exp(-seconds / held.blend) : 0.0f; };
                const float fired = (std::max)((std::min)(clock, stopped) - from, 0.0f), climbed = (std::min)(fired, held.seconds);
                share = share * kept(climbed) + (climbed - held.blend * (1 - kept(climbed))) / held.seconds;
                if (fired > climbed) share = 1 - (1 - share) * kept(fired - climbed);
                return clock > stopped ? std::lerp(share, climbed / held.seconds, Blended(held.blend, clock - stopped)) : share;
            }

            // The weapon's shots as the tree's device-slot node plays them. With a tree that was read, each of the weapon's
            // Start events plays the slot's clip (or each shot, for a slot that waits for the shot), from its beginning if the
            // slot replays and otherwise only once the clip before it is over; the clip takes the refire time the event
            // carries where the tree fits it, and the slot stays until the clip ends or the weapon stops, as its node says.
            // Shots made with the toggles on play their clip. Older files have the shots stream or the points flagged with
            // a shot, a point up to a tenth of a second late, and an unread tree loops the clip through a burst as before.
            // Walking back from the newest to where a play must have started again, so a moment's clip is the same however
            // it was reached. Plays, where given, gets every play walked through, oldest first.
            // A fire mode with a clip of its own plays that clip, and a Start in another mode than the one before plays it from
            // its beginning even where the slot doesn't replay: the mode node switches child, whose sequence plays as it becomes
            // relevant (Vora's stages in first person).
        } // namespace

        Action LatestFire(const Clips& clips, const Stance& stance, const ChampionMoves::TreePlays& tree, const ToggleState& toggle, const Doings& doings, std::span<const TrackRecord> points, int index, float clock, const SlotNode* node, std::vector<FirePlay>* plays) {
            constexpr std::size_t MostShots = 64;
            constexpr float LookBack = 3, LongestGapInBurst = 1;
            Action fire;
            const int toggledClip = tree.toggled.fire;
            const ChampionMoves::Shots* byTree = stance.shotsByTree ? &tree.shots : nullptr;
            if (stance.fires <= 0 && !byTree && toggledClip < 0) return fire;
            float length = toggledClip >= 0 ? SecondsOf(clips, toggledClip) : 0;
            for (int each = 0; each < stance.fires; ++each)
                length = (std::max)(length, SecondsOf(clips, stance.fire[each]));
            for (const auto& [share, clip] : tree.fireByCharge)
                length = (std::max)(length, SecondsOf(clips, clip));
            if (byTree)
                for (const auto* each : {byTree, &tree.toggled.shots})
                    for (const auto& shot : each->clips)
                        length = (std::max)(length, SecondsOf(clips, shot.clip));
            if (length <= 0) return fire;
            const ChampionMoves::SlotPlay& play = tree.read ? tree.fire : UnreadFirePlay;
            const float gapEndsBurst = tree.read ? (std::max)(length, LongestGapInBurst) : length;
            struct Shot {
                float at = 0, refire = 0;
                std::uint8_t mode = 0;
                int ammo = -1; // Rounds left as it started, -1 where the recording doesn't say.
            };
            const auto startedBy = [](const FlashRecord& record) { return Shot{record.at, record.value, record.mode, static_cast<int>(record.packed >> 24)}; };
            std::array<Shot, MostShots> shots{};
            std::size_t count = 0;
            const auto take = [&](const Shot& shot) {
                if (count && shots[count - 1].at - shot.at >= gapEndsBurst) return false;
                shots[count++] = shot;
                return count < MostShots;
            };

            const bool byStarts = tree.read && !play.startsOnFire && HasEvents(doings);
            if (byStarts) {
                const auto upTo = Window(doings.flash, -FLT_MAX, clock);
                for (auto record = upTo.rbegin(); record != upTo.rend(); ++record) {
                    if (count ? shots[count - 1].at - record->at >= gapEndsBurst : clock - record->at >= gapEndsBurst + LookBack) break;
                    if (!OfWeapon(*record, doings) || !Is(*record, EventCode::Start) || !tree.PlaysShot(record->value)) continue;
                    if (!take(startedBy(*record))) break;
                }
            } else if (std::any_of(doings.shots.begin(), doings.shots.end(), [](const ShotRecord& shot) { return shot.slot <= 1; })) {
                const auto upTo = Window(doings.shots, -FLT_MAX, clock);
                for (auto shot = upTo.rbegin(); shot != upTo.rend(); ++shot) {
                    if (shot->slot > 1) continue;
                    if (!count && clock - shot->at >= length + LookBack) break;
                    const FlashRecord* start = tree.read ? StartOfShot(doings, shot->at) : nullptr;
                    Shot fired = start ? startedBy(*start) : Shot{};
                    fired.at = shot->at;
                    fired.mode = shot->mode;
                    if (!take(fired)) break;
                }
            } else {
                for (int at = index; at >= 0; --at) {
                    if (!(points[at].flags & TrackFired)) continue;
                    if (!count && clock - points[at].at >= length + LookBack) break;
                    if (!take({points[at].at})) break;
                }
            }
            if (!count) return fire;
            // Oldest first from here.
            std::reverse(shots.begin(), shots.begin() + static_cast<std::ptrdiff_t>(count));
            struct Play {
                int clip = -1;
                float rate = 1, seconds = 0;
                bool loops = false;
                bool toggled = false; // Shot with the toggles on.
                bool channel = false; // Toggled::fireLoops's.
            };

            // A play from before the toggles' newest switch on was made under the switch before it, as Kinessa's scope goes off
            // after each shot and back on: judged by the newest, the shot just made lost its scoped clip and kick.
            const auto toggleOf = [&](float start) {
                if (toggle.from == FLT_MAX || start >= toggle.from) return toggle;
                return ToggledAt(clips, tree.toggled, doings, points[static_cast<std::size_t>(index)], start);
            };
            const auto toggledAt = [&](float start) { return toggledClip >= 0 && toggleOf(start).OnAt(start); };
            // What the tree gives the shot at a turn, null where it says nothing of one, as in a mode held as a channel.
            const auto treeShot = [&](const Shot& shot, int turn, bool toggled) {
                if (!byTree) return static_cast<const ChampionMoves::Shots::Shot*>(nullptr);
                return (toggled ? tree.toggled.shots : tree.shots).At(turn, shot.mode, shot.ammo);
            };
            const auto playOf = [&](int clip, const ChampionMoves::Shots::Shot* byShot, float refire, bool toggled) {
                Play each{clip};
                if (clip < 0) return each;
                const float own = SecondsOf(clips, clip);
                const ChampionMoves::DurationFit& fit = toggled ? tree.toggled.fireFit : tree.fireFit;
                if (tree.read) each.rate = byShot && !fit.fits && !play.fitsDuration ? byShot->rate : ShotRate(fit, play, own, refire);
                each.seconds = own / each.rate;
                each.toggled = toggled;
                // A mode with a shot of its own is no channel: Viktor's Burst kicks once a shot in the sights too.
                each.channel = toggled && tree.toggled.fireLoops && !byShot;
                each.loops = !tree.read || each.channel || (tree.fireLoops && !toggled);
                return each;
            };
            const auto unchargedPlay = [&](const Shot& shot, int turn, bool toggled) {
                if (const auto* found = treeShot(shot, turn, toggled)) return playOf(found->clip, found, shot.refire, toggled);
                if (toggled) return playOf(toggledClip, nullptr, shot.refire, toggled);
                // Of several clips known by name alone, one that only has to stay the same while it plays.
                const int named = stance.fires > 0 ? stance.fire[static_cast<std::size_t>(static_cast<int>(shot.at * 100) % stance.fires)] : -1;
                return playOf(named, nullptr, shot.refire, toggled);
            };
            const auto playFrom = [&](const Shot& shot, int turn) {
                const bool toggled = toggledAt(shot.at);
                const int charged = toggled ? -1 : ChargedClip(tree.fireByCharge, tree.chargeSeconds, doings, WeaponSlot, shot.at);
                return charged >= 0 ? playOf(charged, nullptr, shot.refire, toggled) : unchargedPlay(shot, turn, toggled);
            };

            // A slot that stays until the weapon stops, and not only until its clip ends, holds the clip's last pose through
            // the refires of a held weapon (Fernando's flames: a Start every 0.1 s and no Stop until let go).
            const bool heldUntilStopped = play.untilStopped && !play.untilClipEnds;
            // Whether a read tree's slot plays again at a Start, the play before it having begun at playStart. A channel's loop
            // runs on through the refires until the weapon stops or the toggle it plays under goes off.
            const auto playsAgain = [&](float at, float playStart, float previousStart, const Play& playing) {
                if (playing.channel) return WeaponStopAfter(doings, previousStart) <= at || !toggledAt(at);
                return play.replays || (playing.loops || heldUntilStopped ? WeaponStopAfter(doings, previousStart) <= at : at >= playStart + playing.seconds);
            };
            const auto keep = [&](float from, float to, const Play& each) {
                if (plays && each.clip >= 0 && each.seconds > 0) plays->push_back({each.clip, from, to, each.rate, each.seconds, each.loops});
            };

            const auto isReload = [&doings](const FlashRecord& record) { return record.player == doings.slot && Is(record, EventCode::Reload); };
            // The turn of the play that follows one, `out` where the slot had blended out before it. A shot without a turn, as
            // the last round Willo throws beside her chain, moves none on.
            const auto turnAfter = [&](const Shot& before, int turn, const Shot& next, bool out) {
                if (!byTree) return 0;
                if ((byTree->resetAfter > 0 && next.at - before.at >= byTree->resetAfter) || (byTree->resetsOnceOut && out)) return 0;
                if (byTree->resetsOnReload && std::ranges::any_of(Window(doings.flash, before.at, next.at), isReload)) return 0;
                const auto* found = treeShot(before, turn, false);
                if (!found || found->when.every <= 1) return turn;
                // A chain steps once a tick, and one that lost the node in the tick it stepped in hasn't ticked since: Maeve's
                // throw after a pounce that came together with one.
                const float afterTick = before.at + SameMoment;
                const bool ticked = !byTree->chained || !node || node->GoesUntil(static_cast<int>(ChampionMoves::TreeSlot::Fire), before.at, FLT_MAX, afterTick) > afterTick;
                return ticked ? turn + 1 : turn;
            };
            // Where the turns stand at the oldest of these shots, by the weapon's plays since the pawn spawned.
            const auto turnSinceSpawn = [&] {
                std::optional<Shot> before;
                float previousStart = 0;
                int turn = 0;
                for (const FlashRecord& record : Window(doings.flash, SpawnedAt(points, index), shots[0].at)) {
                    if (record.at >= shots[0].at || !OfWeapon(record, doings) || !Is(record, EventCode::Start) || !tree.PlaysShot(record.value)) continue;
                    const Shot next = startedBy(record);
                    if (!before || playsAgain(next.at, before->at, previousStart, unchargedPlay(*before, turn, false))) {
                        if (before) turn = turnAfter(*before, turn, next, false);
                        before = next;
                    }
                    previousStart = next.at;
                }
                return before ? turnAfter(*before, turn, shots[0], false) : 0;
            };
            const bool countsTurns = byStarts && byTree && !byTree->resetsOnceOut && byTree->TakesTurns();
            int turn = countsTurns ? turnSinceSpawn() : 0;

            // When a play leaves the slot by itself, the shot at `last` being the newest it goes on through.
            const auto leavesAt = [&](float start, const Play& each, float last) {
                const float over = start + each.seconds;
                if (each.loops) return WeaponStopAfter(doings, last);
                if (heldUntilStopped) return (std::max)(over, WeaponStopAfter(doings, last));
                return play.untilStopped ? (std::min)(over, WeaponStopAfter(doings, last)) : over;
            };

            Shot started = shots[0];
            float first = started.at, last = started.at, took = started.at;
            // The toggle switching on while the weapon still fires brings the toggled channel in, where a play from before it
            // would hide it until the next refire: Viktor's sights pressed during a burst. The fire slot's toggle has no clip
            // for the way in, so it blends over as long as that takes (TgAnimNodeToggleWithTransition.StartTransition).
            const auto playUntil = [&](float until) {
                const Play playing = playFrom(started, turn);
                if (!tree.read || !tree.toggled.fireLoops || playing.channel || playing.clip < 0 || toggle.from <= started.at || toggle.from > until || toggle.from >= WeaponStopAfter(doings, last)) return playing;
                Shot raised = started;
                raised.at = toggle.from;
                const Play channel = playFrom(raised, turn);
                if (!channel.channel) return playing;
                keep(started.at, toggle.from + toggle.wayIn, playing);
                fire.before = {playing.clip, started.at, playing.rate, playing.loops, toggle.wayIn};
                started = raised;
                return channel;
            };
            const auto heldOf = [&] {
                const auto* shot = treeShot(started, turn, toggledAt(started.at));
                return shot && shot->held ? &*shot->held : nullptr;
            };
            float heldFrom = started.at, heldShare = 0;
            for (std::size_t each = 1; each < count; ++each) {
                const Shot& next = shots[each];
                const float gap = next.at - last;
                if (gap >= ShotsApart) first = next.at;
                const Play playing = playUntil(next.at);
                bool again = tree.read ? playsAgain(next.at, started.at, last, playing) : gap >= ShotsApart;
                if (const auto* own = next.mode != started.mode ? treeShot(next, turn, false) : nullptr; own && own->when.mode >= 0) again = true;
                const float left = leavesAt(started.at, playing, last);
                const bool taken = node && node->TakenFrom(static_cast<int>(ChampionMoves::TreeSlot::Fire), last, left, std::nextafter(next.at, -FLT_MAX)).child;
                if (taken) first = next.at, again = true;
                if (taken || next.at >= left) took = next.at;
                if (const auto* held = heldOf()) {
                    if (const float stopped = WeaponStopAfter(doings, last); stopped <= next.at) {
                        heldShare = next.at >= left + play.blendOut ? 0 : HeldShareAt(*held, heldShare, heldFrom, stopped, next.at);
                        heldFrom = next.at;
                    }
                }
                if (again) {
                    keep(started.at, playing.loops ? next.at : (std::min)(next.at, started.at + playing.seconds), playing);
                    turn = turnAfter(started, turn, next, next.at >= left + play.blendOut);
                    started = next;
                    fire.before = {};
                }
                last = next.at;
            }
            const Play playing = playUntil(clock);
            const float start = started.at, stopped = WeaponStopAfter(doings, last);
            if (playing.clip < 0 || playing.seconds <= 0) return fire;
            fire.clip = playing.clip;
            fire.rate = playing.rate;
            fire.loops = playing.loops;
            fire.toggled = playing.toggled;
            fire.took = took;
            fire.blendIn = play.blendIn;
            fire.blendOut = play.blendOut;
            fire.burst = Burst{first, last, start, stopped, started.refire};
            if (const auto* held = heldOf()) {
                fire.held = held->clip;
                fire.heldShare = HeldShareAt(*held, heldShare, heldFrom, stopped, clock);
                if (held->eased) fire.heldShare = fire.heldShare < 0.5f ? 2 * fire.heldShare * fire.heldShare : 1 - 2 * (1 - fire.heldShare) * (1 - fire.heldShare);
            }
            // When the cycle that holds the last shot of a clip looping from the start comes to its end.
            const float cycleEnd = start + playing.seconds * (std::floor((std::max)(last - start, 0.0f) / playing.seconds) + 1);
            const bool untilStopped = tree.read && (play.untilStopped || playing.channel) && fire.burst->stopped < FLT_MAX;
            if (playing.loops) {
                fire.ends = untilStopped ? fire.burst->stopped : cycleEnd;
                if (playing.channel) fire.ends = (std::min)(fire.ends, (std::max)(start, toggleOf(start).until));
            } else {
                fire.ends = start + playing.seconds;
                // No stop soon after the newest start is a weapon still held, which fires again one refire on: Raum's gun
                // runs for many seconds, and its slot stays for all of them. A Start that comes first is the next pull,
                // whose shot is still to come: Atlas charges for 1.4 s before it.
                constexpr float StillFiring = 0.2f;
                constexpr float LongestRefire = 1;
                if (tree.read && heldUntilStopped) {
                    const float firesAgainBy = last + std::clamp(shots[count - 1].refire, 0.0f, LongestRefire) + StillFiring;
                    fire.ends = (std::max)(fire.ends, untilStopped ? fire.burst->stopped : WeaponStartAfter(doings, last, firesAgainBy));
                } else if (untilStopped) {
                    fire.ends = (std::min)(fire.ends, stopped);
                }
            }
            keep(start, fire.ends, playing);
            // The node still asks after a play that is over: another slot's start it stood in the way of never came to show.
            if (!node && clock >= fire.ends + fire.blendOut) fire = {};
            return fire;
        }

        ChainClip ClipOf(const Clips& clips, const Action& action, float clock) {
            ChainClip shown;
            if (!action.burst) return shown;
            // A loop holds the end of its last cycle as it blends out.
            const float until = action.loops ? (std::min)(clock, action.ends - 0.001f) : clock;
            const float seconds = SecondsOf(clips, action.clip), into = (std::max)(until - action.burst->start, 0.0f) * action.rate;
            shown.clip = action.clip;
            shown.time = action.loops ? Looped(seconds, into) : (std::min)(into, LastFrame(seconds));
            shown.began = action.burst->start;
            shown.started = action.burst->last;
            shown.took = action.took;
            shown.left = action.ends;
            shown.blendIn = action.blendIn;
            shown.blendOut = action.blendOut;
            shown.weight = shown.WeightAt(clock);
            if (const auto& before = action.before; before.clip >= 0 && clock < shown.began + before.blend) {
                const float length = SecondsOf(clips, before.clip), at = (clock - before.start) * before.rate;
                shown.over[0] = {shown.clip, shown.time, Blended(before.blend, clock - shown.began)};
                shown.clip = before.clip;
                shown.time = before.loops ? Looped(length, at) : (std::min)(at, LastFrame(length));
            } else if (action.held >= 0) {
                const float length = SecondsOf(clips, action.held);
                shown.over[0] = {action.held, action.loops ? Looped(length, into) : (std::min)(into, LastFrame(length)), action.heldShare};
            }
            return shown;
        }

        // A reload as the recording has it: when it began, the time the game gave it (0 where it isn't recorded), the
        // rounds left as it began (-1 unknown) and which part of a reload that goes shell by shell it is.
        std::optional<ReloadEvent> LatestReload(const Doings& doings, std::span<const TrackRecord> points, int index, float clock) {
            constexpr float LongestShown = 6, LongestReload = 20;
            if (HasEvents(doings)) {
                const auto recent = Window(doings.flash, clock - LongestShown, clock);
                for (auto record = recent.rbegin(); record != recent.rend(); ++record) {
                    if (record->player != doings.slot || !Is(*record, EventCode::Reload)) continue;
                    return ReloadEvent{record->at, record->value > 0 && record->value < LongestReload ? record->value : 0, static_cast<int>(record->packed >> 24), record->mode};
                }
                return std::nullopt;
            }
            for (int at = index; at >= 0 && clock - points[at].at < LongestShown; --at)
                if (points[at].flags & TrackReloaded) return ReloadEvent{points[at].at};
            return std::nullopt;
        }

        // What the nodes above a reload's clips ask about, at the clock.
        namespace {
            ChampionMoves::ReloadClip ReloadClipFor(const ChampionMoves::Reload& reload, int named, const ReloadEvent& event, const ReloadState& state) {
                const auto holds = [&](const ChampionMoves::ReloadWhen& when) {
                    if (when.part >= 0 && when.part != event.part) return false;
                    if (when.toggled >= 0 && (when.toggled != 0) != state.toggled) return false;
                    if (when.moving >= 0 && (when.moving != 0) != state.moving) return false;
                    if (when.mode >= 0 && when.mode != state.mode) return false;
                    if (when.used >= 0 && ((state.inUse >> when.usedAbility) & 1) != static_cast<unsigned>(when.used)) return false;
                    return when.leastAmmo < 0 || (event.ammo >= when.leastAmmo && event.ammo <= when.mostAmmo);
                };

                const ChampionMoves::ReloadClip* best = nullptr;
                float nearest = FLT_MAX;
                for (const auto& each : reload.clips) {
                    if (!holds(each.when)) continue;
                    if (each.when.direction < 0) return best ? *best : each;
                    const float away = std::abs(std::remainder(state.direction - each.when.direction * (360.0f / ChampionMoves::RunDirections), 360.0f));
                    if (away < nearest) best = &each, nearest = away;
                }
                if (best) return *best;
                return reload.clips.empty() ? ChampionMoves::ReloadClip{named} : reload.clips.front();
            }

            // A reload's clip at the clock, how far into it and how much of it shows.
        } // namespace

        std::optional<std::pair<int, float>> ReloadClipAndRate(const Clips& clips, const ChampionMoves::TreePlays& tree, int named, const ReloadEvent& event, const ReloadState& state) {
            const ChampionMoves::ReloadClip chosen = ReloadClipFor(tree.reloads, named, event, state);
            if (chosen.clip < 0 || SecondsOf(clips, chosen.clip) <= 0) return std::nullopt;
            const ChampionMoves::SlotPlay& play = tree.read ? tree.reload : UnreadReloadPlay;
            const float seconds = SecondsOf(clips, chosen.clip);
            float rate = chosen.when.rate;
            if (tree.reloads.fit.fits || play.fitsDuration) {
                // Without the reload's length, as in older files, the clip keeps its own.
                const float length = event.length > 0 ? event.length + state.longer : 0;
                rate = tree.reloads.fit.RateFor(seconds, length);
                if (play.fitsDuration && length > 0) rate = seconds / length * play.rateScale;
            }
            return std::pair{chosen.clip, rate > 0 ? rate : 1.0f};
        }

        ChainClip ReloadShownAt(const Clips& clips, const ChampionMoves::TreePlays& tree, int named, const ReloadEvent& event, const ReloadState& state, float clock) {
            ChainClip shown;
            const auto chosen = ReloadClipAndRate(clips, tree, named, event, state);
            if (!chosen) return shown;
            const auto [clip, rate] = *chosen;
            const ChampionMoves::SlotPlay& play = tree.read ? tree.reload : UnreadReloadPlay;
            const float seconds = SecondsOf(clips, clip);
            shown.clip = clip;
            shown.time = (std::min)((clock - event.at) * rate, LastFrame(seconds));
            shown.began = shown.started = shown.took = event.at;
            shown.left = event.at + seconds / rate;
            shown.blendIn = play.blendIn;
            shown.blendOut = play.blendOut;
            shown.weight = shown.WeightAt(clock);
            return shown;
        }

        DrawBranch DrawFor(const ChampionMoves::TreePlays& tree, const Doings& doings) {
            // The camera is back in the eyes this soon after the end of a use that had it outside, which may wait for the
            // server's word.
            const float comesBack = 0.3f + doings.lead;
            for (const ChampionMoves::OwnDraw& own : tree.ownDraws) {
                if (doings.drawn == FLT_MAX) break;
                const auto use = LatestUse(doings, static_cast<std::size_t>(own.ability), doings.drawn);
                if (!use || doings.drawn > use->end + comesBack) continue;
                const auto tells = [&](const FlashRecord& record) {
                    constexpr std::uint8_t Generic4 = 0x53;
                    if (record.player != doings.slot || record.slot != ChampionMoves::AbilityEquipSlotOf[static_cast<std::size_t>(own.ability)]) return false;
                    return own.after == ChampionMoves::DrawnAfter::Hit ? Is(record, EventCode::Hit) : record.code == Generic4 && (record.packed >> 24) >> 1 == 1;
                };
                if (own.after == ChampionMoves::DrawnAfter::Use || std::ranges::any_of(Window(doings.flash, use->start, doings.drawn), tells)) return {own.play, own.clips};
            }
            return {tree.draw, tree.draws};
        }

        ChainClip DrawShown(const Clips& clips, const ChampionMoves::TreePlays& tree, const ToggleState& toggle, const Motion& motion, const Doings& doings, float clock) {
            ChainClip shown;
            if (doings.drawn > clock) return shown;
            const auto [play, draws] = DrawFor(tree, doings);
            if (draws.clips.empty()) return shown;
            const ReloadEvent event{doings.drawn, 0, AmmoAt(doings, doings.drawn, 0).value_or(-1)};
            const auto [clip, when] = ReloadClipFor(draws, -1, event, ReloadStateAt(draws, toggle, motion, doings, event, clock));
            const float seconds = SecondsOf(clips, clip);
            if (seconds <= 0) return shown;
            shown.clip = clip;
            shown.time = (std::min)((clock - event.at) * when.rate, LastFrame(seconds));
            shown.began = shown.started = shown.took = event.at;
            shown.left = event.at + seconds / when.rate;
            shown.blendIn = RaisedAtOnce(doings) ? 0 : play.blendIn;
            shown.blendOut = play.blendOut;
            shown.weight = shown.WeightAt(clock);
            if (doings.newlyMade && tree.drawnFrom.first >= 0) shown.over[0] = {tree.drawnFrom.first, clock - event.at, 1 - Blended(tree.drawnFrom.second, clock - event.at)};
            return shown;
        }

        const ShotRecord* LatestAbilityShot(const Doings& doings, int ability, const Use& use, float clock, std::uint8_t gunEquip) {
            const auto recent = Window(doings.shots, use.start, clock);
            for (auto shot = recent.rbegin(); shot != recent.rend(); ++shot) {
                const bool asWeapon = shot->slot <= WeaponSlot || (gunEquip && shot->slot == gunEquip);
                if ((asWeapon && shot->at <= use.end) || shot->slot == ChampionMoves::AbilityEquipSlotOf[static_cast<std::size_t>(ability)]) return &*shot;
            }
            return nullptr;
        }

        // Forward declaration for FireByMode.
        namespace {
            ChainClip ChainAt(const Clips& clips, const ChampionMoves::AbilityClips& chain, const ChampionMoves::SlotPlay& play, const Use& use, float stopped, float clock, const Paces& paces = {});
            // The mode the weapon fires in at the clock: its newest Start's, which comes before the shot by up to its wind-up
            // (Vora's last stage, 0.4 s), or in recordings without events the newest primary shot's. 0 with none near.
        } // namespace

        std::size_t ModeAt(const Doings& doings, float clock) {
            constexpr float LookBack = 3;
            if (HasEvents(doings)) {
                const auto events = Window(doings.flash, clock - LookBack, clock);
                const auto start = std::find_if(events.rbegin(), events.rend(), [&](const FlashRecord& record) { return OfWeapon(record, doings) && Is(record, EventCode::Start); });
                return start == events.rend() ? 0 : start->mode;
            }
            const auto recent = Window(doings.shots, clock - LookBack, clock);
            for (auto shot = recent.rbegin(); shot != recent.rend(); ++shot)
                if (shot->slot <= 1) return shot->mode;
            return 0;
        }

        namespace {
            // A device's events of a kind one after another up to a moment.
            template<typename Counts>
            ShotRun InRow(const Doings& doings, std::uint8_t equip, float clock, float reset, Counts counts) {
                constexpr float LookBack = 30;
                ShotRun run;
                float next = clock;
                const auto before = Window(doings.flash, clock - LookBack, clock);
                for (auto record = before.rbegin(); record != before.rend(); ++record) {
                    if (record->player != doings.slot || record->slot != equip || !counts(*record)) continue;
                    if (run.count && reset > 0 && next - record->at >= reset) break;
                    if (!run.count) run.last = record->at;
                    if (run.count == 1) run.previous = record->at;
                    ++run.count;
                    next = record->at;
                }
                return run;
            }

            // The same for a device's Starts, each of which plays a tree's slot that blends in as the device starts to fire.
            ShotRun StartsInRow(const Doings& doings, std::uint8_t equip, float clock, float reset) {
                return InRow(doings, equip, clock, reset, [](const FlashRecord& record) { return Is(record, EventCode::Start); });
            }

            // The recording's meters are read this often, and left out where nothing changed.
            constexpr float MeterEvery = 0.25f;

            // How far a gun has spun up (ATgPawn_Raum::GetSpinUpPct), all the way where the recording doesn't say.
            float SpinAt(const Doings& doings, float clock, bool fires) {
                constexpr float BonusWhileFiring = 0.1f;
                const auto next = std::ranges::upper_bound(doings.meters, clock, {}, &MeterRecord::at);
                if (next == doings.meters.begin()) return 1;
                float spun = std::prev(next)->meter2;
                if (next != doings.meters.end()) {
                    const float from = (std::max)(std::prev(next)->at, next->at - MeterEvery);
                    if (clock > from) spun = std::lerp(spun, next->meter2, (clock - from) / (next->at - from));
                }
                return spun * (1 - BonusWhileFiring) + (fires ? BonusWhileFiring : 0);
            }

            // When a gun firing since `from` had spun up past a share.
            float SpunPast(const Doings& doings, float share, float from) {
                float at = from, spun = SpinAt(doings, from, true);
                if (share <= 0 || spun > share) return from;
                for (auto next = std::ranges::upper_bound(doings.meters, from, {}, &MeterRecord::at); next != doings.meters.end(); ++next) {
                    const float then = SpinAt(doings, next->at, true);
                    if (then > share) return std::lerp((std::max)(at, next->at - MeterEvery), next->at, (share - spun) / (then - spun));
                    at = next->at;
                    spun = then;
                }
                return at;
            }

            // Shows the parts to both sides of a gun's spin in place of a play's clip. It fires from the play's beginning until
            // `stopped`.
            void ShowSpun(ChainClip& shown, const Clips& clips, std::span<const ChampionMoves::SpinPartOf<int>> parts, const Doings& doings, float stopped, float clock) {
                using Part = ChampionMoves::SpinPartOf<int>;
                const float spin = SpinAt(doings, clock, clock < stopped), fired = (std::min)(clock, stopped) - shown.took;
                const auto upper = std::ranges::upper_bound(parts, spin, {}, &Part::at);
                if (upper == parts.begin()) return;
                const Part& lower = *std::prev(upper);
                const auto intoOf = [&](const Part& part) { return clock - SpunPast(doings, part.from, shown.took); };
                const auto clipOf = [&](const Part& part, float share) -> ChainClip::Over {
                    const float seconds = SecondsOf(clips, part.clip), into = intoOf(part);
                    if (part.after >= 0 && into >= seconds) return {part.after, (std::min)(into - seconds, LastFrame(SecondsOf(clips, part.after))), share};
                    return {part.clip, part.loops ? Looped(seconds, into) : (std::min)(into, LastFrame(seconds)), share};
                };
                const auto heldOf = [&](const Part& part, float share) -> ChainClip::Over {
                    if (part.held < 0 || part.heldAfter <= 0) return {};
                    return {part.held, Looped(SecondsOf(clips, part.held), intoOf(part)), share * std::clamp(fired / part.heldAfter, 0.0f, 1.0f)};
                };
                const ChainClip::Over first = clipOf(lower, 1);
                shown.clip = first.clip;
                shown.time = first.time;
                shown.over[0] = heldOf(lower, 1);
                if (upper == parts.end()) return;
                const float share = (spin - lower.at) / (upper->at - lower.at);
                shown.over[2] = heldOf(*upper, share);
                shown.over[1] = clipOf(*upper, 1 - (1 - share) / (1 - shown.over[2].share));
            }

            // Since when the weapon had fired by a moment, FLT_MAX for one that hadn't, through pauses of less than some of its
            // refire times.
            float FiringSince(const Doings& doings, float moment, float longestPause = 0) {
                constexpr float LookBack = 20;
                float since = FLT_MAX, stopped = FLT_MAX;
                for (const FlashRecord& record : std::views::reverse(Window(doings.flash, moment - LookBack, moment))) {
                    if (!OfWeapon(record, doings)) continue;
                    if (Is(record, EventCode::Start)) {
                        if (stopped < FLT_MAX && since - stopped >= (std::max)(PulledAgain, longestPause * record.value)) break;
                        since = record.at;
                        stopped = FLT_MAX;
                    } else if (since < FLT_MAX && IsStop(record)) {
                        stopped = record.at;
                    }
                }
                return since;
            }
        } // namespace

        bool WindsDown(const Doings& doings, const FlashRecord& record, float afterFire) {
            constexpr float LongestPause = 1.5f; // As UTgDeviceForm_RaumInhand::Tick has it.
            return OfWeapon(record, doings) && IsStop(record) && record.at - FiringSince(doings, record.at, LongestPause) >= afterFire;
        }

        ShotRun SupportPlaysInRow(const ChampionMoves::TreePlays& tree, const Doings& doings, float clock, float reset) {
            constexpr auto Equip = ChampionMoves::SupportEquipSlot;
            return SupportOnShots(tree) ? InRow(doings, Equip, clock, reset, IsFire) : StartsInRow(doings, Equip, clock, reset);
        }

        // What a weapon fired by holding plays in the mode shot in, when the tree picks by mode: its chain runs from the burst's
        // first shot until the weapon stops, or just after its last shot where the recording has no stop. Once over it shows
        // nothing, as the tree has no other shot clip. None where the mode has no chain, and its single shots show.
        std::optional<ChainClip> FireByMode(const Clips& clips, const std::vector<ChampionMoves::AbilityClips>& modes, const ChampionMoves::TreePlays& tree, const Doings& doings, const Burst& burst, float clock) {
            if (modes.empty()) return std::nullopt;
            const ChampionMoves::SlotPlay& play = tree.read ? tree.fire : UnreadFirePlay;
            // The burst's newest start or shot says the mode, where a slot that waits for the shot may see the next Start first.
            const auto& chain = modes[(std::min)(ModeAt(doings, burst.last), modes.size() - 1)];
            if (chain.hold < 0) return std::nullopt;
            // A gun that spins up fires its first shots further apart than a burst's.
            const bool spins = !chain.spun.empty();
            const float stillFiring = spins ? 1 : 0.2f, stopped = burst.stopped < FLT_MAX ? burst.stopped : burst.last + stillFiring;
            const float first = spins ? (std::min)(burst.first, FiringSince(doings, burst.last)) : burst.first;
            ChainClip shown = ChainAt(clips, chain, play, Use{first, stopped}, stopped, clock);
            shown.started = burst.last;
            if (spins && shown.clip == chain.hold) ShowSpun(shown, clips, chain.spun, doings, stopped, clock);
            return shown;
        }

        Paces PacesOf(const Doings& doings, std::uint8_t equip, const ChampionMoves::SlotPlay& play, float started, float ended, std::span<const std::pair<int, float>> rates) {
            const Pace own{0, rates};
            const auto paceAt = [&](float moment) -> Pace {
                for (const FlashRecord& record : Window(doings.flash, moment - SameMoment, moment + SameMoment))
                    if (record.player == doings.slot && record.slot == equip && record.value > 0 && (play.startsOnFire ? IsFire(record) : Is(record, EventCode::Start))) return {record.value / play.rateScale};
                return own;
            };
            if (play.fitsDuration) {
                const Pace all = paceAt(started);
                return {all, all, all};
            }
            if (play.fitsWays) return {paceAt(started), own, paceAt(ended)};
            return {own, own, own};
        }

        namespace {
            // The slot leaves as the last of the clips is over, or, where the tree says so, as the device stops, and that clip
            // stays under its blend out. One that doesn't loop holds its last frame until the next is up, as a tree's sequence
            // does: Androxus's Reversal buildup until it hits or misses.
            ChainClip ChainAt(const Clips& clips, const ChampionMoves::AbilityClips& chain, const ChampionMoves::SlotPlay& play, const Use& use, float stopped, float clock, const Paces& paces) {
                ChainClip shown;
                if (!chain.Any() || clock < use.start) return shown;
                const float holdBegins = use.start + (chain.start >= 0 ? paces.start.LengthOf(clips, chain.start) : 0);
                // A loop that would only start once the use is over has nothing to hold.
                const bool holds = chain.hold >= 0 && !(chain.holdLoops && use.end <= holdBegins);

                bool loops = false;
                Pace pace = paces.start;
                if (chain.end >= 0 && clock >= use.end) {
                    shown.clip = chain.end;
                    shown.began = use.end;
                    pace = paces.end;
                } else if (holds && clock >= holdBegins) {
                    shown.clip = chain.hold;
                    shown.began = holdBegins;
                    loops = chain.holdLoops;
                    pace = paces.hold;
                } else {
                    shown.clip = chain.start;
                    shown.began = use.start;
                }
                if (shown.clip < 0) return shown;
                const float seconds = SecondsOf(clips, shown.clip), into = (clock - shown.began) * pace.RateOf(clips, shown.clip);
                shown.time = loops ? Looped(seconds, into) : (std::min)(into, LastFrame(seconds));

                float over = holdBegins;
                if (chain.end >= 0)
                    over = use.end + paces.end.LengthOf(clips, chain.end);
                else if (holds)
                    over = chain.holdLoops ? use.end : holdBegins + paces.hold.LengthOf(clips, chain.hold);
                shown.left = play.untilStopped && stopped > use.start ? play.untilClipEnds ? (std::min)(over, stopped) : stopped : over;
                shown.started = shown.took = use.start;
                shown.blendIn = play.blendIn;
                shown.blendOut = play.blendOut;
                shown.weight = shown.WeightAt(clock);
                return shown;
            }

            // Recordings from before the ability streams have the abilities' flags on the points: a use is a run of them.
            constexpr std::array<std::uint32_t, ChampionMoves::AbilitySlots> AbilityFlags = {TrackAltFire, TrackAbilityQ, TrackAbilityF, TrackUltimate};
            std::optional<Use> UseFromFlags(std::span<const TrackRecord> points, int index, float clock, std::uint32_t flag) {
                constexpr float LongestShown = 3;
                const auto burst = LatestBurst(points, index, clock, flag, LongestShown);
                if (!burst) return std::nullopt;
                return Use{burst->first, burst->last};
            }

            std::uint8_t EquipOf(int ability) {
                return static_cast<std::uint8_t>(ChampionMoves::AbilityEquipSlotOf[static_cast<std::size_t>(ability)]);
            }

            // The newest press of a bomb's button (TreePlays::throwsBomb) that an ability's slot plays.
            std::optional<Use> BombPress(const ChampionMoves::TreePlays& tree, const Doings& doings, float clock, int ability) {
                constexpr float LongestShown = 3;
                std::optional<Use> newest;
                for (const FlashRecord& record : Window(doings.flash, clock - LongestShown, clock)) {
                    if (record.player != doings.slot || record.slot != EquipOf(tree.throwsBomb) || !Is(record, EventCode::Start)) continue;
                    if (EquipPlayed(tree, doings, record) == EquipOf(ability)) newest = Use{record.at, record.at + record.value};
                }
                return newest;
            }
        } // namespace

        std::uint8_t EquipPlayed(const ChampionMoves::TreePlays& tree, const Doings& doings, const FlashRecord& event) {
            if (tree.throwsBomb < 0 || event.slot != EquipOf(tree.throwsBomb) || !Is(event, EventCode::Start)) return event.slot;
            for (const FlashRecord& record : Window(doings.flash, event.at, event.at + event.value)) {
                if (&record <= &event || record.player != event.player || record.slot != event.slot) continue;
                if (IsFire(record)) return event.slot;
                if (Is(record, EventCode::Start)) break;
            }
            return EquipOf(tree.setsOffBomb);
        }

        // The newest use of an ability as recorded, from its Start.
        std::optional<Use> RecordedUse(const Doings& doings, std::span<const TrackRecord> points, int index, float clock, int ability) {
            const auto& stream = doings.abilities[static_cast<std::size_t>(ability)];
            return stream.empty() ? UseFromFlags(points, index, clock, AbilityFlags[static_cast<std::size_t>(ability)]) : LatestUse(doings, static_cast<std::size_t>(ability), clock);
        }

        // The newest of a player's abilities to show something at the clock. The game's tree plays an ability from its
        // BuildUp, which comes its build-up time before the Start (Betty's and Bomb King's ultimates, 1.25 and 2 s), so a use
        // starts there, and is under way while the build-up runs.
        std::optional<Use> AbilityUse(const ChampionMoves::TreePlays& tree, const Doings& doings, std::span<const TrackRecord> points, int index, float clock, int ability) {
            constexpr float LongestBuildUp = 5, StartLate = 0.25f;
            auto use = RecordedUse(doings, points, index, clock, ability);
            // Each press of a bomb's button is a use. The recorded ones run on, as a press that sets a bomb off has no end there.
            if (HasEvents(doings) && tree.throwsBomb >= 0 && (ability == tree.throwsBomb || ability == tree.setsOffBomb)) {
                const auto press = BombPress(tree, doings, clock, ability);
                if (ability == tree.throwsBomb || (press && (!use || press->start > use->start))) return press;
            }
            if (!HasEvents(doings) || doings.abilities[static_cast<std::size_t>(ability)].empty()) return use;
            const FlashRecord* buildUp = nullptr;
            for (const auto& record : Window(doings.flash, clock - LongestBuildUp, clock))
                if (record.player == doings.slot && record.slot == ChampionMoves::AbilityEquipSlotOf[static_cast<std::size_t>(ability)] && Is(record, EventCode::BuildUp)) buildUp = &record;
            if (!buildUp) return use;
            const float startsBy = buildUp->at + (std::max)(buildUp->value, 0.0f) + StartLate;
            if (!use || use->start < buildUp->at) {
                // Still building up, or a build-up given up on before its Start: it shows as far as it went.
                const auto next = LatestUse(doings, static_cast<std::size_t>(ability), startsBy);
                if (!next || next->start < buildUp->at) return Use{buildUp->at, startsBy - StartLate};
                use = next;
            }
            if (use->start > startsBy) return use;
            use->start = buildUp->at;
            return use;
        }

        namespace {
            // What the tree's slot plays of a use. LatestUse keeps a device the server stopped and started again at once as one
            // use, which the slot's node ends at each stop and plays again from each start: Androxus's dashes follow on 0.04 s apart.
            Use PlayOfUse(std::span<const AbilityRecord> stream, const Use& use, float clock) {
                const auto active = [](const AbilityRecord& record) { return (record.flags & AbilityActive) != 0; };
                const auto inUse = Window(stream, use.start, use.end);
                std::size_t from = inUse.size();
                bool restarted = false, stopped = false;
                for (std::size_t at = 0; at < inUse.size() && inUse[at].at <= clock; ++at) {
                    if (inUse[at].code == static_cast<std::uint8_t>(EventCode::Start) && active(inUse[at])) {
                        if (from == inUse.size() || stopped) {
                            restarted = from < inUse.size();
                            from = at;
                        }
                        stopped = false;
                    } else if (from < inUse.size() && !active(inUse[at]) && !ClosedByRespawn(inUse[at], inUse[from].at)) {
                        stopped = true;
                    }
                }
                if (from == inUse.size()) return use;
                Use play{restarted ? inUse[from].at : use.start, use.end};
                for (std::size_t at = from + 1; at < inUse.size(); ++at)
                    if (!active(inUse[at]) && !ClosedByRespawn(inUse[at], inUse[from].at)) {
                        play.end = inUse[at].at;
                        break;
                    }
                return play;
            }

            // When a play's use ended, one that ran out as the player's own game has it (Doings::stopsLater).
            float EndForPlayer(const Doings& doings, std::span<const AbilityRecord> stream, const Use& play) {
                float runsOut = play.end;
                for (const AbilityRecord& record : Window(stream, play.start, play.end))
                    if (record.code == static_cast<std::uint8_t>(EventCode::Start) && !(record.flags & AbilityOpenEnded)) runsOut = record.activeEnds;
                return runsOut > play.end && runsOut - play.end <= doings.stopsLater ? runsOut : play.end;
            }

            // How many plays of an ability's slot came one after another before the one from `start`, each within `reset` seconds
            // of the next, or any time apart for a reset of 0. A play starts where the device starts after it was idle.
            int PlaysBefore(std::span<const AbilityRecord> stream, float start, float reset) {
                const auto active = [](const AbilityRecord& record) { return (record.flags & AbilityActive) != 0; };
                const auto first = std::lower_bound(stream.begin(), stream.end(), start, [](const AbilityRecord& record, float at) { return record.at < at; });
                int plays = 0;
                float next = start;
                for (auto record = first; record != stream.begin();) {
                    --record;
                    if (reset > 0 && next - record->at >= reset) break;
                    if (record->code != static_cast<std::uint8_t>(EventCode::Start) || !active(*record) || (record != stream.begin() && active(*std::prev(record)))) continue;
                    ++plays;
                    next = record->at;
                }
                return plays;
            }

            // Where the device's Generic1 moved the slot on by the clock (AbilityClips::caught, missed): TgDevice_VanguardGrab's
            // VanguardGrabAnimUpdate, which the ring keeps in the extra byte above its lowest bit. A catch plays its lift, holds,
            // and throws at the next such update.
            void MoveOnByGeneric1(AbilityPlay& play, const Doings& doings, int ability, float clock) {
                constexpr std::uint8_t Generic1 = 0x50;
                constexpr unsigned Missed = 1, Caught = 2, Thrown = 3;
                const auto& chain = play.chain;
                if (chain.caught < 0 && chain.missed < 0) return;
                const auto equip = ChampionMoves::AbilityEquipSlotOf[static_cast<std::size_t>(ability)];
                const FlashRecord* turn = nullptr;
                for (const FlashRecord& record : Window(doings.flash, play.use.start, (std::min)(clock, play.use.end))) {
                    const unsigned update = (record.packed >> 24) >> 1;
                    if (record.player == doings.slot && record.slot == equip && record.code == Generic1 && (update == Missed || update == Caught)) turn = &record;
                }
                if (!turn) return;
                ChampionMoves::AbilityClips moved;
                if ((turn->packed >> 24) >> 1 == Missed) {
                    moved.start = chain.missed;
                    play = {{turn->at, play.use.end}, moved};
                    return;
                }
                moved.start = chain.caught;
                moved.hold = chain.caughtHold;
                moved.holdLoops = true;
                moved.end = chain.end;
                float thrown = play.use.end;
                for (const FlashRecord& record : Window(doings.flash, turn->at, play.use.end))
                    if (record.player == doings.slot && record.slot == equip && record.code == Generic1 && (record.packed >> 24) >> 1 == Thrown) {
                        thrown = record.at;
                        break;
                    }
                play = {{turn->at, thrown}, moved};
            }

            void EndOnGeneric1(AbilityPlay& play, const Doings& doings, int ability) {
                constexpr std::uint8_t Generic1 = 0x50;
                const auto equip = ChampionMoves::AbilityEquipSlotOf[static_cast<std::size_t>(ability)];
                for (const FlashRecord& record : Window(doings.flash, play.use.start, play.use.end))
                    if (record.player == doings.slot && record.slot == equip && record.code == Generic1) {
                        play.use.end = record.at;
                        return;
                    }
            }

            // Where the hook's device events moved its node on by the clock (TgDeviceForm_Drag): its first Hit catches, Generic1
            // pulls, Generic2 misses and Generic3 lets go of what can't be pulled. Each way out plays as the device stops.
            void MoveOnByDrag(AbilityPlay& play, const Doings& doings, int ability, float clock) {
                constexpr std::uint8_t Pull = 0x50, Miss = 0x51, Invalid = 0x52;
                const auto chain = play.chain;
                const auto equip = ChampionMoves::AbilityEquipSlotOf[static_cast<std::size_t>(ability)];
                const FlashRecord* caught = nullptr;
                const FlashRecord* turn = nullptr;
                for (const FlashRecord& record : Window(doings.flash, play.use.start, (std::min)(clock, play.use.end))) {
                    if (record.player != doings.slot || record.slot != equip) continue;
                    if (Is(record, EventCode::Hit) && !caught && !turn) caught = &record;
                    if (record.code == Pull || record.code == Miss || record.code == Invalid) turn = &record;
                }

                ChampionMoves::AbilityClips moved;
                moved.end = chain.end;
                if (!turn && !caught) {
                    // The throw holds its last frame until the hook catches or misses.
                    moved.start = chain.start;
                    play.chain = moved;
                    return;
                }
                if (!turn) {
                    moved.start = chain.caught;
                    moved.hold = chain.caughtHold;
                } else if (turn->code == Pull) {
                    moved.start = chain.pull;
                    moved.hold = chain.hold;
                } else if (turn->code == Miss) {
                    moved.start = chain.missed;
                    moved.end = chain.missedEnd;
                } else {
                    moved.hold = chain.invalid;
                    moved.end = chain.invalidEnd;
                }
                moved.holdLoops = true;
                play = {{(turn ? turn : caught)->at, play.use.end}, moved};
            }

            // Whether a hit of the device's own shots lands after a moment and before the use ends, as far as one could take.
            bool HitAfter(const Doings& doings, std::uint8_t equip, float after, float useEnd) {
                constexpr float LongestFlight = 3;
                for (const FlashRecord& record : Window(doings.flash, after, (std::min)(useEnd, after + LongestFlight)))
                    if (record.player == doings.slot && record.slot == equip && record.mode == 0 && Is(record, EventCode::Hit)) return true;
                return false;
            }

            // Where the device's Generic1 set the node's state by the clock (AbilityClips::states): each change plays that
            // state's lead-in and loop from when it came. Azaan's ultimate flashes its later states with the device's id and
            // not its instance's, which the ring leaves at equip slot 0. A state flashed again goes on, and the first state
            // again as the device stops (Vatu's) is only the node made ready for the next use. A hit that sets a state
            // (stateOnHit) is of the shot's own mode: Khan's throw lands a hit of another. Flashes go on a moment after the
            // use as recorded is over, as Zhin's ultimate strikes and is cut off 0.3 s after its device stops.
            void MoveOnByState(AbilityPlay& play, const Doings& doings, int ability, float clock) {
                constexpr float LateFlash = 1;
                const auto equip = ChampionMoves::AbilityEquipSlotOf[static_cast<std::size_t>(ability)];
                const auto& chain = play.chain;
                std::size_t state = 0;
                float since = play.use.start;
                if (chain.stateInAir > 0) {
                    const auto before = Window(doings.points, play.use.start - LongestTrackGap, play.use.start);
                    if (!before.empty() && Falling(before.back())) state = static_cast<std::size_t>(chain.stateInAir);
                }
                bool fired = false, hit = false;
                const float lastFlash = play.use.end < clock - LateFlash ? play.use.end + LateFlash : clock;
                for (const FlashRecord& record : Window(doings.flash, play.use.start, lastFlash)) {
                    if (record.player != doings.slot) continue;
                    std::size_t set = 0;
                    const bool own = record.slot == equip;
                    if (chain.stateFlash && record.code == chain.stateFlash && (own || record.slot == 0)) {
                        set = (record.packed >> 24) >> 1;
                    } else if (own && chain.stateOnFire > 0 && !fired && IsFire(record)) {
                        fired = true;
                        if (!chain.fireStateNeedsHit || HitAfter(doings, equip, record.at, play.use.end)) set = static_cast<std::size_t>(chain.stateOnFire);
                    } else if (own && chain.stateOnHit > 0 && !hit && record.mode == 0 && Is(record, EventCode::Hit)) {
                        hit = true;
                        set = static_cast<std::size_t>(chain.stateOnHit);
                    }
                    // A state whose child holds no clip shows nothing, as Zhin's interrupted outro.
                    if (set == 0 || set == state || set >= chain.states.size()) continue;
                    state = set;
                    since = record.at;
                }
                if (state == 0) return;
                ChampionMoves::AbilityClips moved;
                moved.start = chain.states[state].start;
                moved.hold = chain.states[state].hold;
                moved.holdLoops = moved.hold >= 0;
                play = {{since, (std::max)(since, play.use.end)}, moved};
            }

            // Whether the pawn is in its secondary stance (Imani's fire) from a moment on. The recording doesn't have it, but
            // the ability that changes it always goes to the other stance, and a shot tells which one it was made in: the weapon
            // and the alternate fire are of the first, the support devices of the second. With no shot near, only her changes
            // count, as she comes into a match in the first.
            bool SecondStanceFrom(const Doings& doings, int ability, float moment) {
                constexpr float Within = 60;
                constexpr std::uint8_t AltFireSlot = 16, SecondSupportSlot = 12;
                const std::uint8_t change = EquipOf(ability);
                const auto tells = [&](const FlashRecord& record) -> std::optional<bool> {
                    if (!IsFire(record) || LetGoByStart(record, doings.flash)) return std::nullopt;
                    const bool second = record.slot == ChampionMoves::SupportEquipSlot || record.slot == SecondSupportSlot;
                    if (!second && record.slot != WeaponSlot && record.slot != AltFireSlot) return std::nullopt;
                    // Her dragon breathes from the weapon's slot in either.
                    const TrackRecord* point = LastAt(doings.points, record.at);
                    return point && MayBePossessed(*point) ? std::nullopt : std::optional(second);
                };
                const auto stanceBy = [&](auto&& records) -> std::optional<bool> {
                    bool changed = false;
                    for (const FlashRecord& record : records) {
                        if (record.player != doings.slot) continue;
                        if (record.slot == change && Is(record, EventCode::Start)) changed = !changed;
                        if (const auto told = tells(record)) return *told != changed;
                    }
                    return std::nullopt;
                };

                if (const auto next = stanceBy(Window(doings.flash, moment + SameMoment, moment + Within))) return *next;
                if (const auto before = stanceBy(std::views::reverse(Window(doings.flash, moment - Within, moment + SameMoment)))) return *before;
                const auto changes = Window(doings.abilities[static_cast<std::size_t>(ability)], -FLT_MAX, moment + SameMoment);
                return std::ranges::count(changes, static_cast<std::uint8_t>(EventCode::Start), &AbilityRecord::code) % 2 != 0;
            }

            // Whether the player respawned between a use of an ability and the one before it, which gives every device a cooldown
            // of no length.
            bool RespawnedSinceUse(const Doings& doings, std::uint8_t equip, float start) {
                for (const FlashRecord& record : std::views::reverse(Window(doings.flash, -FLT_MAX, start - SameMoment))) {
                    if (record.player != doings.slot || record.slot != equip) continue;
                    if (Is(record, EventCode::Start)) return false;
                    if (Is(record, EventCode::Cooldown) && record.packed >> 24 == 0) return true;
                }
                return false;
            }

            // The clip is that of the stance the player's own game has them in, so from the press on it is the way into the one
            // they are leaving. The server's word of the change (TgPawn_Imani.r_bUseSecondaryStance) then starts the way into
            // the new one from its beginning (TgAnimNodeBlendBySimpleStance.ChangeStance). After a respawn the first change out of
            // the second stance is the way into the first at once: the tree is then a new one in the first (TgPawn.OnRespawn),
            // which nothing changes in between (TgWeaponMeshActor_ImaniInhand.UpdateCurrentStance).
            void MoveOnByStance(AbilityPlay& play, const Doings& doings, float clock, int ability) {
                const float told = play.use.start + doings.lead;
                const bool second = SecondStanceFrom(doings, ability, play.use.start);
                if (!second && RespawnedSinceUse(doings, EquipOf(ability), play.use.start)) return;
                if (second == (clock >= told)) play.chain.start = play.chain.secondStance;
                if (clock >= told) play.use = {told, (std::max)(told, play.use.end)};
            }

            // A slot aimed in first (AbilityClips::aims) plays its end from the device's start, however long that then goes on.
            std::optional<AbilityPlay> AimedPlayAt(const ChampionMoves::AbilityClips& chain, bool needsAim, const Doings& doings, float clock, int ability) {
                const AimedUse use = AimedUseAt(doings, ChampionMoves::AbilityEquipSlotOf[static_cast<std::size_t>(ability)], clock);
                AbilityPlay play;
                play.started = needsAim ? use.aimed : (std::min)(use.aimed, use.started);
                if (play.started == FLT_MAX) return std::nullopt;
                play.chain = chain;
                play.use = {play.started, use.started < FLT_MAX ? use.started : use.letGo};
                play.stopped = use.stopped;
                if (use.started == FLT_MAX) {
                    play.chain.end = chain.letGo;
                    if (chain.letGo < 0) play.stopped = use.letGo;
                }
                return play;
            }
        } // namespace

        AimedUse AimedUseAt(const Doings& doings, std::uint8_t equip, float clock) {
            // Taking aim and stopping flash the same event, so they go in pairs. The second may follow the device's stop by a
            // moment, and a start may follow it. A pair cut in two by the look back is long over by the clock.
            constexpr float LookBack = 30;
            constexpr float Together = 0.25f;
            AimedUse use;
            for (const FlashRecord& record : Window(doings.flash, clock - LookBack, clock)) {
                if (record.player != doings.slot || record.slot != equip) continue;
                if (Is(record, EventCode::Targeting)) {
                    const bool underWay = use.letGo == FLT_MAX && (std::min)(use.aimed, use.started) < FLT_MAX && record.at - use.stopped <= Together;
                    if (underWay)
                        use.letGo = record.at;
                    else
                        use = {record.at};
                } else if (Is(record, EventCode::Start)) {
                    const bool ofAim = use.aimed < FLT_MAX && use.started == FLT_MAX && record.at - use.letGo <= Together;
                    if (!ofAim) use = {};
                    use.started = record.at;
                } else if (Is(record, EventCode::Stop) && use.started < FLT_MAX) {
                    use.stopped = record.at;
                }
            }
            return use;
        }

        bool InUseAt(const Doings& doings, int ability, float moment) {
            if (doings.abilities[static_cast<std::size_t>(ability)].empty()) return false;
            const auto use = LatestUse(doings, static_cast<std::size_t>(ability), moment);
            return use && moment < use->end;
        }

        unsigned AbilitiesInUse(const Doings& doings, float moment) {
            unsigned bits = 0;
            for (int ability = 0; ability < static_cast<int>(ChampionMoves::AbilitySlots); ++ability)
                if (InUseAt(doings, ability, moment)) bits |= 1u << ability;
            return bits;
        }

        std::optional<AbilityPlay> AbilityPlayAt(const ChampionMoves::AbilityClips& chain, const ChampionMoves::TreePlays& tree, const Doings& doings, std::span<const TrackRecord> points, int index, float clock, int ability) {
            if (chain.aims && HasEvents(doings)) return AimedPlayAt(chain, tree.abilities[static_cast<std::size_t>(ability)].needsAim, doings, clock, ability);
            const auto use = AbilityUse(tree, doings, points, index, clock, ability);
            if (!use) return std::nullopt;
            const auto stream = doings.abilities[static_cast<std::size_t>(ability)];
            AbilityPlay play{PlayOfUse(stream, *use, clock), chain};
            play.use.end = EndForPlayer(doings, stream, play.use);
            const Use device = play.use;
            if (chain.aims) {
                // When the player took aim isn't known without the events.
                play.chain = {};
                play.chain.start = chain.end;
            }
            // A toggle's second press, putting Strix's pistol or Koga's claws away, is a use of a hundredth of a second at most,
            // after which the node shows its other side.
            constexpr float UsedAfter = 0.1f;
            if (chain.usedAbility >= 0 && InUseAt(doings, chain.usedAbility, play.use.start + UsedAfter)) play.chain = chain.WhileUsed();
            if (chain.Alternates() && PlaysBefore(stream, play.use.start, chain.alternateReset) % 2 == 0) play.chain = play.chain.Alternated();
            if (chain.secondStance >= 0 && ability == AltFire) {
                // The device picks its stance by its fire mode as it starts (TgDeviceForm_TiberiusRMB.StartFire).
                if (const AbilityRecord* start = LastAt(stream, play.use.start); start && start->mode > 0) {
                    play.chain.start = chain.secondStance;
                    play.chain.hold = chain.secondStanceHold;
                }
            } else if (chain.secondStance >= 0)
                MoveOnByStance(play, doings, clock, ability);
            else if (chain.drags)
                MoveOnByDrag(play, doings, ability, clock);
            else if (chain.ByState())
                MoveOnByState(play, doings, ability, clock);
            else if (chain.endsOnGeneric1)
                EndOnGeneric1(play, doings, ability);
            else
                MoveOnByGeneric1(play, doings, ability, clock);
            play.started = device.start;
            play.stopped = (std::max)(device.end, play.use.start);
            return play;
        }

        namespace {
            // When a slot is through with a use. A leap plays its landing out where the slot doesn't go with its device, which
            // stops as the player comes down.
            float ShownUntil(const Clips& clips, const ChampionMoves::AbilityClips& chain, const ChampionMoves::SlotPlay& play, const Use& use, std::span<const TrackRecord> points, int index, float clock) {
                if (!chain.airOnly || chain.land < 0 || play.untilStopped) return use.end;
                float until = use.end;
                const Falls falls = FallsUntil(points, index, clock);
                for (const FallSpan& fall : falls.All())
                    if (fall.start < use.end && fall.end > use.start) until = (std::max)(until, fall.end + SecondsOf(clips, chain.land) / chain.fallBlends.RateOf(ChampionMoves::FallState::Land, fall.movesOn));
                return until;
            }

            // Where a held use's slot plays from: a slot with only a clip to play replays it from each start that follows a shot,
            // as Moji's Spit is thrown again every 0.7 s while held.
            float ReplayedFrom(std::span<const AbilityRecord> stream, const Use& use, float clock) {
                float latest = use.start;
                bool fired = false;
                for (const AbilityRecord& record : Window(stream, use.start, clock)) {
                    if (record.code == static_cast<std::uint8_t>(EventCode::Fire)) fired = true;
                    if (fired && record.at > latest && record.code == static_cast<std::uint8_t>(EventCode::Start) && (record.flags & AbilityActive)) {
                        latest = record.at;
                        fired = false;
                    }
                }
                return latest;
            }
        } // namespace

        // The tree's slot for it from the device's latest Start, as the slot blends in when the device starts to fire, or from
        // its newest shot where the slot waits for shots (Imani's fire stance) or the tree is unread, until the device stops
        // (Strix's pistol, Koga's claws). The clip a charge picks where the slot picks by one, the other side's on every other
        // shot in a row where a stance transitioner swaps sides (Makoa's anchor in his ultimate), and the stance a play in a row
        // comes to where the slot steps through them (Koga's claws). A play that comes while the one before still shows takes
        // over at once, as the slot node only plays its child again.
        std::optional<SlotUse> SupportUsed(const Clips& clips, const ChampionMoves::AbilityClips& support, const ChampionMoves::TreePlays& tree, const Doings& doings, float clock) {
            if (!support.Any() || !HasEvents(doings)) return std::nullopt;
            const auto used = SupportUseOf(doings, ChampionMoves::SupportEquipSlot, clock);
            if (!used) return std::nullopt;
            ChampionMoves::SlotPlay play = tree.read ? tree.support : UnreadAbilityPlay;
            const float start = SupportOnShots(tree) ? used->lastFire : play.replays ? used->latestStart : used->start;
            if (start < 0) return std::nullopt;
            ChampionMoves::AbilityClips shot = support;
            // A play shows the stance it finds and moves on to the next: Makoa's anchor swings from the right, then the left.
            if (support.Alternates() && SupportPlaysInRow(tree, doings, start, support.alternateReset).count % 2 == 0) shot = support.Alternated();
            if (const int charged = ChargedClip(tree.supportByCharge, tree.supportChargeSeconds, doings, ChampionMoves::SupportEquipSlot, used->lastFire); charged >= 0) shot = {charged};
            const auto& stances = tree.supportStances;
            const float reset = stances.empty() ? 0 : tree.supportStanceReset;
            const ShotRun row = SupportPlaysInRow(tree, doings, start, reset);
            const auto stanceOf = [&stances](int nth) { return stances[static_cast<std::size_t>(nth) % stances.size()]; };
            int before = shot.start;
            if (!stances.empty()) {
                shot.start = stanceOf((std::max)(row.count, 1) - 1);
                before = stanceOf(row.count + static_cast<int>(stances.size()) - 2);
            }
            const Use use{start, (std::max)(start, used->end)};
            const Paces paces = PacesOf(doings, ChampionMoves::SupportEquipSlot, play, use.start, use.end, tree.rates);
            if (row.count >= 2 && before >= 0 && start - row.previous < paces.start.LengthOf(clips, before)) play.blendIn = 0;
            return SlotUse{shot, play, use, paces};
        }

        namespace {
            // One the pawn's own event or the weapon's form plays, which no device's stop ends.
            std::optional<SlotUse> ScriptPlayed(const Clips& clips, const ChampionMoves::DeviceSlot& slot, const Doings& doings, float clock) {
                constexpr float LongestShown = 3;
                for (const FlashRecord& record : std::views::reverse(Window(doings.flash, clock - LongestShown, clock))) {
                    if (record.player != doings.slot || !(slot.afterFire > 0 ? WindsDown(doings, record, slot.afterFire) : record.code == slot.pawnEvent)) continue;
                    ChampionMoves::SlotPlay play = slot.play;
                    play.untilStopped = false;
                    // The form plays it just before it stops the shot.
                    if (slot.afterFire > 0) play.blendIn = play.blendOver[static_cast<std::size_t>(ChampionMoves::TreeSlot::Fire)];
                    const float started = slot.chain.start >= 0 ? SecondsOf(clips, slot.chain.start) : 0;
                    return SlotUse{slot.chain, play, {record.at, record.at + started}, {}};
                }
                return std::nullopt;
            }
        } // namespace

        std::optional<SlotUse> DeviceSlotUsed(const Clips& clips, const ChampionMoves::DeviceSlot& slot, const Doings& doings, std::span<const TrackRecord> points, int index, float clock) {
            if (slot.pawnEvent || slot.afterFire > 0) return ScriptPlayed(clips, slot, doings, clock);
            const auto used = SupportUseOf(doings, slot.equip, clock);
            if (!used) return std::nullopt;
            const float started = slot.play.replays ? used->latestStart : used->start;
            Use use{slot.play.startsOnFire && used->fired != FLT_MAX ? used->fired : started, used->end};
            if (clock < use.start) return std::nullopt;
            use.end = ShownUntil(clips, slot.chain, slot.play, use, points, index, clock);
            return SlotUse{slot.chain, slot.play, use, PacesOf(doings, slot.equip, slot.play, use.start, use.end)};
        }

        ChainClip ShownOf(const Clips& clips, const std::optional<SlotUse>& used, float clock) {
            if (!used) return {};
            ChainClip clip = ChainAt(clips, used->chain, used->play, used->use, used->use.end, clock, used->paces);
            clip.use = used->use;
            return clip;
        }

        ChainClip AbilityClipAt(const Clips& clips, const ChampionMoves::AbilityClips& own, const ChampionMoves::TreePlays& tree, const Doings& doings, std::span<const TrackRecord> points, int index, float clock, int ability, float from) {
            const auto played = own.Any() ? AbilityPlayAt(own, tree, doings, points, index, clock, ability) : std::nullopt;
            if (!played) return {};
            auto [use, chain, started, stopped] = *played;
            const auto& play = tree.read ? tree.abilities[static_cast<std::size_t>(ability)] : UnreadAbilityPlay;
            if (play.replays && ability != tree.throwsBomb && chain.hold < 0 && chain.end < 0) {
                const float again = ReplayedFrom(doings.abilities[static_cast<std::size_t>(ability)], use, clock);
                if (again > use.start) use.start = started = again;
            }
            if (use.start < from) {
                const auto later = Window(doings.abilities[static_cast<std::size_t>(ability)], from, (std::min)(use.end, clock));
                const auto start = std::ranges::find_if(later, [](const AbilityRecord& record) { return record.code == static_cast<std::uint8_t>(EventCode::Start) && (record.flags & AbilityActive); });
                if (start == later.end()) return {};
                use.start = started = start->at;
            }

            const Paces paces = PacesOf(doings, EquipOf(ability), play, started, use.end, tree.rates);
            ChainClip clip = ChainAt(clips, chain, play, use, stopped, clock, paces);
            if (clip.clip < 0) return clip;
            clip.ability = ability;
            clip.use = use;
            clip.started = clip.took = started;
            // A play that comes while the clip of the one before still runs only starts the clip over.
            const bool blendsIn = clock < started + clip.blendIn && chain.start >= 0;
            if (blendsIn && play.replays && !play.untilStopped && StartsInRow(doings, EquipOf(ability), started, paces.start.LengthOf(clips, chain.start)).count > 1) clip.blendIn = 0;
            clip.weight = clip.WeightAt(clock);
            // A shot plays at once over the hold and blends back as the trees blend a shot out.
            constexpr float ShotBlendOut = 0.2f;
            if (const ShotRecord* shot = chain.fire >= 0 && clip.weight > 0 ? LatestAbilityShot(doings, ability, use, clock, tree.abilityGunEquip) : nullptr) {
                const float length = SecondsOf(clips, chain.fire), since = clock - shot->at;
                clip.over[0] = {chain.fire, (std::min)(since, LastFrame(length)), since < length ? 1 : 1 - Blended(ShotBlendOut, since - length)};
            }
            return clip;
        }

        namespace {
            constexpr auto FirstAbilitySlot = static_cast<std::size_t>(ChampionMoves::TreeSlot::Alt);
        } // namespace

        void AddAbilityPlays(SlotNode::Plays& plays, const Clips& clips, const ChampionMoves::AbilityChains& chains, std::span<const ChampionMoves::DeviceSlot> deviceSlots, const ChampionMoves::TreePlays& tree, const Doings& doings, std::span<const TrackRecord> points, int index, float clock, unsigned skipped) {
            for (std::size_t ability = 0; ability < ChampionMoves::AbilitySlots; ++ability)
                if (!((skipped >> ability) & 1)) plays[FirstAbilitySlot + ability] = AbilityClipAt(clips, chains[ability], tree, doings, points, index, clock, static_cast<int>(ability));
            for (const auto& slot : deviceSlots)
                if (slot.child > 0 && slot.child < SlotNode::Children) {
                    ChainClip& play = plays[static_cast<std::size_t>(slot.child)];
                    play = ShownOf(clips, DeviceSlotUsed(clips, slot, doings, points, index, clock), clock);
                    if (slot.afterFire > 0 && play.clip >= 0) ShowSpun(play, clips, slot.chain.spun, doings, play.took, clock);
                }
        }

        std::array<int, SlotNode::Children> SettleAbilities(const SlotNode& node, SlotNode::Plays& plays, const Clips& clips, const ChampionMoves::AbilityChains& chains, const ChampionMoves::TreePlays& tree, const Doings& doings, std::span<const TrackRecord> points, int index, float clock, unsigned skipped) {
            auto order = node.Settle(plays, clock);
            for (std::size_t ability = 0; ability < ChampionMoves::AbilitySlots; ++ability) {
                ChainClip& play = plays[FirstAbilitySlot + ability];
                if (((skipped >> ability) & 1) || play.clip >= 0 || play.left >= clock) continue;
                play = AbilityClipAt(clips, chains[ability], tree, doings, points, index, clock, static_cast<int>(ability), play.left);
                if (play.clip >= 0) order = node.Settle(plays, clock);
            }
            return order;
        }

        ReloadState ReloadStateAt(const ChampionMoves::Reload& reload, const ToggleState& toggle, const Motion& motion, const Doings& doings, const ReloadEvent& event, float clock) {
            constexpr int LastPart = 2;
            ReloadState state{toggle.on, motion.speed >= StillSpeed, motion.direction, static_cast<int>(ModeAt(doings, clock))};
            if (std::ranges::any_of(reload.clips, [](const ChampionMoves::ReloadClip& each) { return each.when.used >= 0; })) state.inUse = AbilitiesInUse(doings, event.at);
            // A reload that goes shell by shell is longer in its last part alone (TgDevice_BuckInhand.StartReload).
            const bool byParts = std::ranges::any_of(reload.clips, [](const ChampionMoves::ReloadClip& each) { return each.when.part >= 0; });
            if (!byParts || event.part == LastPart) state.longer = doings.reloadLonger;
            return state;
        }

        // Shots and reloads over the upper body, and abilities over all of it or the upper body, the newest on top.
        std::array<std::optional<DroneLife>, 2> DroneLives(const Doings& doings, float clock) {
            constexpr std::size_t UltimateAbility = 3;
            constexpr float ListedWithin = 2;
            std::array<std::optional<DroneLife>, 2> lives;
            const auto ult = doings.abilities[UltimateAbility];
            const auto upTo = std::upper_bound(ult.begin(), ult.end(), clock, [](float at, const AbilityRecord& record) { return at < record.at; });
            const auto fired = std::find_if(std::make_reverse_iterator(upTo), ult.rend(), [](const AbilityRecord& record) {
                const auto code = static_cast<EventCode>(record.code);
                return code == EventCode::Fire || code == EventCode::FireNoSim || code == EventCode::FireMulti;
            });
            if (fired == ult.rend() || doings.slot == NoStreamPlayer) return lives;
            const auto listAt = [&](const ListIndexRecord& list) -> std::span<const DeployableRecord> {
                if (list.offset > doings.deployables.size() || list.count > doings.deployables.size() - list.offset) return {};
                return doings.deployables.subspan(list.offset, list.count);
            };

            const auto has = [](std::span<const DeployableRecord> list, std::int32_t id) { return std::any_of(list.begin(), list.end(), [id](const DeployableRecord& entry) { return entry.id == id && !(entry.flags & DeployableDestroyed); }); };
            const auto* before = LastAt(doings.deployableIndex, fired->at);
            const float after = std::nextafter(fired->at, FLT_MAX);
            std::vector<std::int32_t> ids;
            for (const auto& list : Window(doings.deployableIndex, after, fired->at + ListedWithin))
                for (const auto& entry : listAt(list))
                    if (ids.size() < lives.size() && entry.owner == doings.slot && !(before && has(listAt(*before), entry.id)) && std::find(ids.begin(), ids.end(), entry.id) == ids.end()) ids.push_back(entry.id);
            for (std::size_t side = 0; side < ids.size(); ++side) {
                DroneLife life{ids[side], fired->at};
                bool listed = false;
                for (const auto& list : Window(doings.deployableIndex, after, clock)) {
                    const bool now = has(listAt(list), ids[side]);
                    if (listed && !now) {
                        life.gone = list.at;
                        break;
                    }
                    listed = listed || now;
                }
                lives[side] = life;
            }
            return lives;
        }

        // Each drone on its joints: hidden while it isn't out, then as it spawns, idles and dies. Its inactive clip holds the
        // idle's pose, which the game never shows.
        void AddDrones(Pose& pose, const Clips& clips, const std::vector<ChampionMoves::Drone>& drones, const Doings& doings, float clock) {
            if (drones.empty()) return;
            const auto lives = DroneLives(doings, clock);
            for (const auto& drone : drones) {
                const auto& life = lives[drone.left ? 0 : 1];
                int clip = drone.inactive;
                float time = clock;
                if (life && clock >= life->gone) {
                    if (drone.destroyed >= 0 && clock - life->gone < SecondsOf(clips, drone.destroyed)) clip = drone.destroyed, time = clock - life->gone;
                } else if (life) {
                    const float since = clock - life->spawned, spawning = drone.spawned >= 0 ? SecondsOf(clips, drone.spawned) : 0;
                    if (since < spawning) {
                        clip = drone.spawned, time = since;
                    } else if (drone.idle >= 0) {
                        clip = drone.idle, time = since - spawning;
                    }
                }
                pose.Add({clip, Looped(SecondsOf(clips, clip), time), 1, drone.joint});
                if (clip == drone.inactive)
                    for (const int joint : drone.own)
                        pose.Resize(joint, 0);
            }
        }

        // The clip into the stance the tree's toggles switch to as they go on, and back as they go off: over the whole
        // body standing and from the spine up running, as the tree blends it over the legs.

    } // namespace Detail

    namespace {
        using namespace Detail;
    } // namespace

    const TrackRecord* PointAt(const Track& track, double time) {
        const auto next = std::upper_bound(track.points.begin(), track.points.end(), static_cast<float>(time), [](float at, const TrackRecord& point) { return at < point.at; });
        return next == track.points.begin() ? nullptr : &*std::prev(next);
    }

    namespace {
        // Flying (EPhysics::PHYS_Flying as the recorder keeps it) without the movement ability, which flies Imani too.
        bool FliesFree(const TrackRecord& point) {
            constexpr std::uint32_t Flying = 4;
            return ((point.flags >> TrackPhysicsShift) & TrackPhysicsMask) == Flying && !(point.flags & TrackActiveF);
        }

    } // namespace

    bool MayBePossessed(const TrackRecord& point) {
        return (point.flags & TrackAvatar) || FliesFree(point);
    }

    std::optional<Possession> PossessionAt(std::span<const TrackRecord> points, double time) {
        constexpr float AfterUltimate = 1;
        const auto next = std::upper_bound(points.begin(), points.end(), static_cast<float>(time), [](float at, const TrackRecord& point) { return at < point.at; });
        if (next == points.begin()) return std::nullopt;
        const auto joined = [&points](std::size_t from, std::size_t to) { return points[to].at - points[from].at <= LongestTrackGap; };
        const auto at = static_cast<std::size_t>(next - points.begin()) - 1;
        if (!MayBePossessed(points[at])) return std::nullopt;
        Possession found{at, at};
        while (found.first > 0 && MayBePossessed(points[found.first - 1]) && joined(found.first - 1, found.first))
            --found.first;
        while (found.last + 1 < points.size() && MayBePossessed(points[found.last + 1]) && joined(found.last, found.last + 1))
            ++found.last;
        if (found.first > 0 && joined(found.first - 1, found.first)) found.body = &points[found.first - 1];
        const bool goesOn = found.last + 1 < points.size() && joined(found.last, found.last + 1);
        found.until = goesOn ? points[found.last + 1].at : points[found.last].at + LongestTrackGap;
        if (points[found.first].flags & TrackAvatar) return found;
        for (std::size_t before = found.first; before > 0 && points[found.first].at - points[before - 1].at <= AfterUltimate; --before)
            if (points[before - 1].flags & TrackActiveUltimate) return found;
        return std::nullopt;
    }

    std::optional<SupportUse> SupportUseOf(const Doings& doings, std::uint8_t equip, float clock) {
        if (doings.slot == NoStreamPlayer) return std::nullopt;
        const auto codeOf = [&](const FlashRecord& event) { return event.player == doings.slot && event.slot == equip ? std::optional(static_cast<EventCode>(event.code)) : std::nullopt; };
        const auto fires = [](EventCode code) { return code == EventCode::Fire || code == EventCode::FireNoSim || code == EventCode::FireMulti; };
        const auto ends = [](EventCode code) { return code == EventCode::Stop || code == EventCode::Interrupt || code == EventCode::InterruptAlternate; };
        std::optional<SupportUse> use;
        for (const FlashRecord& event : Window(doings.flash, clock - LongestHold, clock)) {
            const auto code = codeOf(event);
            if (!code) continue;
            const bool starts = *code == EventCode::Start;
            if ((starts || fires(*code)) && (!use || use->end != FLT_MAX)) use = SupportUse{event.at, FLT_MAX, event.at};
            if (starts) {
                use->latestStart = event.at;
                use->fired = FLT_MAX;
            } else if (fires(*code)) {
                use->fired = (std::min)(use->fired, event.at);
                use->firstFire = (std::min)(use->firstFire, event.at);
                use->lastFire = event.at;
                use->mode = event.mode;
                use->gunFired[use->fires++ % use->gunFired.size()] = event.at;
            } else if (ends(*code) && use && use->end == FLT_MAX) {
                use->end = event.at;
                use->finalFire = use->lastFire;
            }
        }
        if (use) use->end = (std::min)(use->end, (std::max)(use->start, doings.killedAt));
        if (!use || use->end != FLT_MAX) return use;
        bool startedAgain = false;
        float finalFire = use->lastFire;
        for (const FlashRecord& event : Window(doings.flash, clock, use->start + LongestHold)) {
            const auto code = codeOf(event);
            if (!code || event.at <= clock) continue;
            startedAgain = startedAgain || *code == EventCode::Start;
            if (fires(*code)) finalFire = event.at;
            if (fires(*code) && !startedAgain) use->fired = (std::min)(use->fired, event.at);
            if (ends(*code)) {
                use->end = event.at;
                use->finalFire = finalFire;
                break;
            }
        }

        // Nothing ended it while the recording went on.
        const float recordedUntil = (std::max)(doings.ringEnd, doings.flash.empty() ? -FLT_MAX : doings.flash.back().at);
        if (use->end == FLT_MAX && recordedUntil > use->start + LongestHold) use->end = (std::max)(use->start, use->lastFire);
        return use;
    }

    std::optional<Use> LatestUse(std::span<const AbilityRecord> stream, float clock) {
        // A use's records are whole states, each written on a change. A held device writes two each refire (Io's heal
        // every 0.12 s), so a minute of holding fits.
        constexpr std::ptrdiff_t LongestWalk = 1024;
        const auto record = [&stream](std::ptrdiff_t at) -> const AbilityRecord& { return stream[static_cast<std::size_t>(at)]; };
        const auto active = [&](std::ptrdiff_t at) { return (record(at).flags & AbilityActive) != 0; };
        const auto isStart = [&](std::ptrdiff_t at) { return record(at).code == static_cast<std::uint8_t>(EventCode::Start) && active(at); };
        const auto count = static_cast<std::ptrdiff_t>(stream.size());
        // A held channel the server stops and starts again at once (Moji's alternate fire, every 0.7 s, back within 0.13 s).
        constexpr float PressedAgain = 0.2f;
        const auto resumes = [&](std::ptrdiff_t stop) { return stop + 1 < count && !active(stop) && record(stop).code == static_cast<std::uint8_t>(EventCode::Stop) && isStart(stop + 1) && record(stop + 1).device == record(stop).device && record(stop + 1).at - record(stop).at <= PressedAgain; };
        // A device held down fires again before it ever stops, and the server flashes a Start for each refire: those are
        // one use, as the game's tree keeps the slot's held clip going while the device fires.
        const auto refires = [&](std::ptrdiff_t at) { return at > 0 && isStart(at) && ((active(at - 1) && record(at - 1).device == record(at).device) || resumes(at - 1)); };
        const std::ptrdiff_t last = std::upper_bound(stream.begin(), stream.end(), clock, [](float at, const AbilityRecord& record) { return at < record.at; }) - stream.begin() - 1;
        // A use the server confirmed with no Start of its own seen is over as it begins.
        const auto usedAlone = [&](std::ptrdiff_t at) { return at > 0 && !active(at) && record(at).uses > record(at - 1).uses; };
        std::ptrdiff_t at = last;
        while (at >= 0 && last - at < LongestWalk && !isStart(at) && !usedAlone(at))
            --at;
        if (at < 0 || last - at >= LongestWalk) return std::nullopt;
        // The Cooldown that confirms a use often comes with its Stop or soon after, and is that use's however long it went on.
        constexpr float ConfirmedAfterStop = 1.5f;
        const float confirmed = record(at).at;
        const std::ptrdiff_t farthest = (std::max)(last - LongestWalk, std::ptrdiff_t{0});
        const auto wentOn = [&](std::ptrdiff_t closed) { return closed > 0 && isStart(closed - 1) && ClosedByRespawn(record(closed), record(closed - 1).at); };
        while (!isStart(at) && at > farthest && (active(at - 1) || wentOn(at - 1) || confirmed - record(at - 1).at <= ConfirmedAfterStop))
            --at;
        if (!isStart(at)) return Use{confirmed, confirmed};
        // The device fires until a record says it doesn't, a Stop or Interrupt or a respawn, however short its refire time:
        // Viktor's sprint refires in 0.15 s and runs for 5. A recording that ends while it fires leaves it going.
        Use use{record(at).at, FLT_MAX};
        std::ptrdiff_t next = at + 1;
        for (; next < count && next - at <= LongestWalk; ++next) {
            if (resumes(next) || ClosedByRespawn(record(next), use.start)) continue;
            if (!active(next) || (isStart(next) && !refires(next))) {
                use.end = record(next).at;
                break;
            }
        }
        if (next < count && next - at > LongestWalk) use.end = (record(next - 1).flags & AbilityOpenEnded) ? FLT_MAX : (std::max)(record(next - 1).at, record(next - 1).activeEnds);
        const std::ptrdiff_t latest = at;
        while (refires(at) && latest - at < LongestWalk) {
            std::ptrdiff_t before = at - 1;
            while (before > 0 && ((active(before) && !isStart(before)) || resumes(before)))
                --before;
            if (!isStart(before)) break;
            at = before;
        }

        use.start = record(at).at;
        return use;
    }

    float FirstFireOf(std::span<const AbilityRecord> stream, const Use& use, float clock) {
        const auto fires = [](std::uint8_t code) { return code == static_cast<std::uint8_t>(EventCode::Fire) || code == static_cast<std::uint8_t>(EventCode::FireNoSim) || code == static_cast<std::uint8_t>(EventCode::FireMulti); };
        const float until = (std::min)(clock, use.end);
        const auto byTime = [](const AbilityRecord& record, float at) { return record.at < at; };
        for (auto record = std::lower_bound(stream.begin(), stream.end(), use.start, byTime); record != stream.end() && record->at <= until; ++record)
            if (fires(record->code)) return record->at;
        return FLT_MAX;
    }

    std::optional<Use> LatestUse(const Doings& doings, std::size_t ability, float clock) {
        constexpr std::array<std::uint32_t, ChampionMoves::AbilitySlots> ActiveBits = {TrackActiveAlt, TrackActiveQ, TrackActiveF, TrackActiveUltimate};
        // The pawn shows a device active from its build-up, and in 472 recorded matches never then quiet this long
        // while a use that some record ended went on.
        constexpr float ShownBefore = 0.5f;
        constexpr float QuietFor = 0.3f;
        auto use = LatestUse(doings.abilities[ability], clock);
        if (use) use->end = (std::min)(use->end, (std::max)(use->start, doings.killedAt));
        if (!use || use->end <= use->start) return use;
        const std::uint32_t bit = ActiveBits[ability];
        bool shown = false;
        float quietSince = -1;
        for (const TrackRecord& point : Window(doings.points, use->start - ShownBefore, use->end)) {
            // Another pawn's points say nothing of their own, and how long it was quiet counts from their return to it.
            if (point.flags & TrackAvatar) {
                quietSince = -1;
                continue;
            }
            if (point.flags & bit) {
                shown = true;
                quietSince = -1;
            } else if (shown && point.at >= use->start) {
                if (quietSince < 0) quietSince = point.at;
                if (point.at - quietSince >= QuietFor) {
                    use->end = quietSince;
                    break;
                }
            }
        }
        return use;
    }

    std::optional<bool> InSecondStance(const ChampionMoves::AbilityChains& chains, const Doings& doings, float clock) {
        const auto swap = std::find_if(chains.begin() + Detail::AltFire + 1, chains.end(), [](const ChampionMoves::AbilityClips& chain) { return chain.secondStance >= 0; });
        if (swap == chains.end()) return std::nullopt;
        return HasEvents(doings) && SecondStanceFrom(doings, static_cast<int>(swap - chains.begin()), clock);
    }

    std::optional<Dance> EmoteAt(const Doings& doings, float clock) {
        // TgDevice_Emote fires for as long as its emote plays.
        constexpr float LongestEmote = 20;
        if (doings.slot == NoStreamPlayer) return std::nullopt;
        const auto recent = Window(doings.flash, clock - LongestEmote, clock);
        for (auto record = recent.rbegin(); record != recent.rend(); ++record) {
            if (record->player != doings.slot || record->slot != EmoteSlot) continue;
            const auto code = static_cast<EventCode>(record->code);
            if (code == EventCode::Stop || code == EventCode::Interrupt || code == EventCode::InterruptAlternate) return std::nullopt;
            if (code != EventCode::Start) continue;
            // TgDevice_Emote starts its fire with the selected slot as the mode.
            const auto* equipped = LastAt(doings.emotes, clock);
            return Dance{record->at, equipped && record->mode < EmoteSlots ? equipped->items[record->mode] : 0};
        }
        return std::nullopt;
    }

    namespace {
        // A reload that the use of another device cut short, as most do in the game, and the next shot or reload after it.
        struct ReloadCut {
            float at = 0;
            float next = 0;
            int found = 0; // The rounds the next one found.
        };

        // Tells one by the next finding less than a full magazine (clip). None for a reload that went through.
        std::optional<ReloadCut> CutOf(const Doings& doings, const FlashRecord& reload, int clip) {
            constexpr float LongestWait = 30;
            const auto during = Window(doings.flash, reload.at, reload.at + reload.value);
            const auto other = std::ranges::find_if(during, [&](const FlashRecord& each) { return each.player == doings.slot && each.slot != reload.slot && (Is(each, EventCode::BuildUp) || Is(each, EventCode::Start)); });
            if (other == during.end()) return std::nullopt;
            for (const FlashRecord& each : Window(doings.flash, reload.at, reload.at + LongestWait)) {
                if (&each <= &reload || each.player != doings.slot || each.slot != reload.slot || !(Is(each, EventCode::Start) || Is(each, EventCode::Reload))) continue;
                const int found = static_cast<int>(each.packed >> 24);
                return found < clip ? std::optional(ReloadCut{other->at, each.at, found}) : std::nullopt;
            }
            return std::nullopt;
        }
    } // namespace

    std::optional<int> AmmoAt(const Doings& doings, double time, int clip, std::span<const ChampionAssets::DeviceView::ModeAmmo> modes) {
        constexpr float LookBack = 120, LongestReload = 20;
        if (!HasEvents(doings)) return std::nullopt;
        const auto perShot = [&](const FlashRecord& start) { return start.mode < modes.size() && modes[start.mode].perShot >= 1 ? static_cast<int>(modes[start.mode].perShot) : 1; };
        const auto taken = [&](const FlashRecord& start) {
            const int usual = perShot(start);
            // Ying's and Atlas's bursts take their round with the first shot, the only one that waits before the next.
            if (usual == 1 && start.value <= 0) return 0;
            // Some shots are free, as those of Kinessa's ultimate, which the next one tells by finding as many.
            constexpr float NextShot = 5;
            for (const FlashRecord& each : Window(doings.flash, start.at, start.at + NextShot))
                if (&each > &start && OfWeapon(each, doings) && (Is(each, EventCode::Start) || Is(each, EventCode::Reload))) return each.packed >> 24 == start.packed >> 24 ? 0 : usual;
            return usual;
        };
        const auto clock = static_cast<float>(time);
        const auto recent = Window(doings.flash, clock - LookBack, clock);
        for (auto record = recent.rbegin(); record != recent.rend(); ++record) {
            const bool start = Is(*record, EventCode::Start), reload = Is(*record, EventCode::Reload);
            if (!OfWeapon(*record, doings) || (!start && !reload)) continue;
            // A reload's own byte is what it began with.
            const int found = static_cast<int>(record->packed >> 24);
            int ammo = start ? (std::max)(found - taken(*record), 0) : found;
            float since = record->at;
            // A shot's byte ends at 255. How many more there were is the recorded count less the shots since.
            constexpr int MostOfByte = 255;
            if (const auto* before = start && found == MostOfByte ? LastAt(doings.states, since) : nullptr; before && before->ammo > found) {
                int left = before->ammo;
                for (const FlashRecord& each : Window(doings.flash, before->at, since))
                    if (OfWeapon(each, doings) && Is(each, EventCode::Start)) left -= perShot(each);
                ammo = (std::max)(ammo, left);
            }

            if (reload && record->value > 0 && record->value < LongestReload) {
                const auto cut = CutOf(doings, *record, clip);
                // A weapon can fill up while it is put away, as Koga's guns with some loadouts.
                if (cut && clock >= cut->at) return found + static_cast<int>(static_cast<float>(cut->found - found) * (clock - cut->at) / (cut->next - cut->at));
                const float full = record->at + record->value * (record->mode < modes.size() ? modes[record->mode].reloadFills : 1);
                if (!cut && clock >= full) {
                    if (clip <= 0) return std::nullopt;
                    ammo = clip;
                    since = full;
                }
            }
            const auto states = Window(doings.states, since, clock);
            if (std::any_of(states.begin(), states.end(), [](const PlayerStateRecord& state) { return (state.flags & StateDead) != 0; })) {
                if (clip <= 0) return std::nullopt;
                ammo = clip;
            }

            // A weapon that refills without a reload says so only in the recorded count, which comes a second late or a little
            // more: one no higher than what the shots of that time found may be from before them.
            constexpr float CountLate = 1.1f;
            if (const auto* counted = LastAt(doings.states, clock); counted && counted->at > since) {
                int old = reload ? found : 0;
                for (const FlashRecord& each : Window(doings.flash, counted->at - CountLate, since))
                    if (OfWeapon(each, doings) && Is(each, EventCode::Start)) old = (std::max)(old, static_cast<int>(each.packed >> 24));
                // One between what a shot found and what it should have left is from after it: that one took less.
                if (counted->ammo > old || (start && counted->ammo > ammo && counted->ammo < found)) ammo = counted->ammo;
            }
            return clip > 0 ? (std::min)(ammo, clip) : ammo;
        }
        return std::nullopt;
    }

    std::optional<float> LastCharge(const Doings& doings, std::uint8_t equip, float fullCharge, float shot) {
        constexpr float SameMoment = 0.05f;
        if (!HasEvents(doings) || fullCharge <= 0) return std::nullopt;
        std::optional<float> charge, begun;
        float fired = -FLT_MAX;
        for (const FlashRecord& record : Window(doings.flash, shot - LongestHold, shot + SameMoment)) {
            if (record.player != doings.slot || record.slot != equip) continue;
            // A free shot isn't held: it fires as it starts, and its ToggleOn comes behind that in the same moment.
            if (record.code == ToggleOn && record.at != fired) begun = record.at;
            if (!EndsCharge(record)) continue;
            if (record.code == Generic1) {
                if (begun) charge = std::clamp((record.at - *begun) / fullCharge, 0.0f, 1.0f);
                fired = record.at;
            }
            begun.reset();
        }
        return charge;
    }

    std::optional<float> ChargingAt(const Doings& doings, std::uint8_t equip, float fullCharge, double time) {
        if (!HasEvents(doings) || fullCharge <= 0) return std::nullopt;
        const auto clock = static_cast<float>(time);
        const auto recent = Window(doings.flash, clock - LongestHold, clock);
        for (auto record = recent.rbegin(); record != recent.rend(); ++record) {
            if (record->player != doings.slot || record->slot != equip) continue;
            if (EndsCharge(*record)) return std::nullopt;
            if (record->code != ToggleOn) continue;
            // A death lets go of the charge without an event.
            const auto states = Window(doings.states, record->at, clock);
            if (std::any_of(states.begin(), states.end(), [](const PlayerStateRecord& state) { return (state.flags & StateDead) != 0; })) return std::nullopt;
            return std::clamp((clock - record->at) / fullCharge, 0.0f, 1.0f);
        }
        return std::nullopt;
    }

    namespace {
        ChampionLook::Setting Scalar(std::string_view name, float value) {
            return {name, {value, value, value, value}};
        }

        bool Fires(std::uint8_t code) {
            return code == static_cast<std::uint8_t>(EventCode::Fire) || code == static_cast<std::uint8_t>(EventCode::FireNoSim) || code == static_cast<std::uint8_t>(EventCode::FireMulti);
        }

        bool Stops(std::uint8_t code) {
            return code == static_cast<std::uint8_t>(EventCode::Stop) || code == static_cast<std::uint8_t>(EventCode::Interrupt) || code == static_cast<std::uint8_t>(EventCode::InterruptAlternate);
        }

        // The newest of a player's fires and stops at an equip slot within the seconds before the clock, or null.
        const FlashRecord* LatestFireOrStop(const Doings& doings, std::uint8_t equip, float clock, float seconds) {
            const auto recent = Window(doings.flash, clock - seconds, clock);
            for (auto record = recent.rbegin(); record != recent.rend(); ++record)
                if (record->player == doings.slot && record->slot == equip && (Fires(record->code) || Stops(record->code))) return &*record;
            return nullptr;
        }
    } // namespace
    ChampionLook::MeshSettings ScriptedSettings(std::string_view champion, const Doings& doings, double time, bool firstPerson, const std::function<Magazine()>& magazineOf) {
        ChampionLook::MeshSettings settings;
        if (!HasEvents(doings)) return settings;
        std::string_view pawn;
        for (const auto& entry : ChampionNames::kPawnChampions)
            if (entry.champion == champion) pawn = entry.pawnClass;
        const auto clock = static_cast<float>(time);
        const auto ammoShare = [&]() -> std::optional<float> {
            const Magazine held = magazineOf();
            const auto ammo = held.clip > 0 ? AmmoAt(doings, time, held.clip, held.weapon->modeAmmo) : std::nullopt;
            return ammo ? std::optional<float>(static_cast<float>(*ammo) / static_cast<float>(held.clip)) : std::nullopt;
        };

        if (pawn == "TgPawn_Viktor" && firstPerson) {
            // TgDeviceForm_ViktorInhand.SetAmmoBlendNodesAmount, by its own count of 30: the rifle's light turns red at 10.
            constexpr float Rounds = 30;
            constexpr int Low = 10;
            const Magazine held = magazineOf();
            if (const auto ammo = AmmoAt(doings, time, held.clip, held.weapon->modeAmmo)) settings.weapon = {Scalar("Percent", static_cast<float>(*ammo) / Rounds), Scalar("LowAmmo", *ammo <= Low ? 1.0f : 0.0f)};
        } else if (pawn == "TgPawn_Churchill") {
            // TgPawn_Churchill.OnInhandAmmoCountUpdated, on both of the gun's meshes.
            if (const auto share = ammoShare()) settings.weapon = {Scalar("GreenChannel", *share), Scalar("BlueChannel", *share)};
        } else if (pawn == "TgPawn_Darklord" && firstPerson) {
            // TgDeviceForm_DarklordInhand.UpdateMeshMaterials, between its defaults' bounds.
            if (auto share = ammoShare()) {
                // As she reloads they fill up over a part of it (m_fAnimatedReloadStartNormalizedTime to EndNormalizedTime).
                constexpr float From = 0.35f, To = 0.55f, LongestReload = 5;
                for (const FlashRecord& reload : Window(doings.flash, clock - LongestReload, clock)) {
                    if (!OfWeapon(reload, doings) || !Is(reload, EventCode::Reload)) continue;
                    const float past = (clock - reload.at) / (reload.value + doings.reloadLonger);
                    if (past < 1) share = (std::max)(*share, std::clamp((past - From) / (To - From), 0.0f, 1.0f));
                }
                const auto between = [&share](float low, float high) { return low + (high - low) * *share; };
                settings.weapon = {Scalar("Fade", between(0.5f, 1)), Scalar("Ammo", between(0.1f, 1)), Scalar("Emissive Ramp Mask", between(0.1f, 1))};
            }
        } else if (pawn == "TgPawn_Grohk" && firstPerson) {
            // TgWeaponMeshActor_Orb: lit by each shot, fading over its m_fFireGlowFadeTime once the weapon stops.
            constexpr float FadeSeconds = 1.5f, LookBack = 30;
            if (const FlashRecord* last = LatestFireOrStop(doings, WeaponSlot, clock, LookBack)) settings.weapon = {Scalar("ActiveGlow", Fires(last->code) ? 1.0f : (std::max)(0.0f, 1 - (clock - last->at) / FadeSeconds))};
        } else if (pawn == "TgPawn_Drogoz" && firstPerson) {
            // TgDeviceForm_Salvo, his Q: from its shot until it stops.
            constexpr std::uint8_t SalvoSlot = 3;
            constexpr float LookBack = 30;
            if (const FlashRecord* last = LatestFireOrStop(doings, SalvoSlot, clock, LookBack)) settings.weapon = {Scalar("Ultimate", Fires(last->code) ? 1.0f : 0.0f)};
        }
        return settings;
    }

    void AddStanceSettings(const ChampionMoves::AbilityChains& chains, const Doings& doings, double time, const ChampionModel::Body* body, const ChampionModel::Body* weapon, ChampionLook::MeshSettings& settings) {
        const auto second = InSecondStance(chains, doings, static_cast<float>(time));
        if (!second) return;
        const std::string_view stance = *second ? "Stance2" : "Stance1";
        if (body && body->look) ChampionLook::AddState(*body->look, stance, settings.body);
        if (weapon && weapon->look) ChampionLook::AddState(*weapon->look, stance, settings.weapon);
    }

    void AddClipSettings(std::span<const ChampionAssets::ClipSetting> keyed, const ChampionModel::Pose& pose, std::vector<ChampionLook::Setting>& own, std::vector<ChampionLook::Setting>& other, std::vector<ChampionLook::Setting>* laidOver) {
        if (keyed.empty()) return;
        for (const auto& layer : std::span(pose.layers).first(static_cast<std::size_t>(pose.count))) {
            if (layer.weight <= 0) continue;
            for (const auto& each : keyed) {
                if (each.clip != layer.clip || layer.time < each.keys.front().first) continue;
                ChampionLook::Setting setting = Scalar(each.name, ChampionMoves::KeyedAt(each.keys, layer.time));
                if (!each.instead.empty())
                    if (auto look = ChampionAssets::ReadOverlay(each.instead).look) setting.instead = std::make_shared<ChampionLook::Replacement>(std::move(look), each.takesOver);
                if (laidOver && each.laidOver) laidOver->push_back(setting);
                setting.sections = each.own;
                if (each.own) own.push_back(setting);
                setting.sections = each.other;
                if (each.other) other.push_back(setting);
            }
        }
    }

} // namespace MatchLedger::FightPose
