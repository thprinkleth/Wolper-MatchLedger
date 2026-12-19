#include "Audio/MatchLedgerSoundCapture.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <mutex>
#include "Audio/MatchLedgerWwiseApi.h"
#include "src/Hooks/DetourTransaction.h"

namespace MatchLedger::SoundCapture {

    namespace {

        using PostEventFn = std::uint32_t (*)(const wchar_t*, std::uint64_t, std::uint32_t, void*, void*, std::uint32_t, void*, std::uint32_t);
        using SetSwitchFn = int (*)(const wchar_t*, const wchar_t*, std::uint64_t);
        using UnregisterFn = int (*)(std::uint64_t);
        using StopAllFn = void (*)(std::uint64_t);
        using StopPlayingFn = void (*)(std::uint32_t, std::int32_t, int);
        using SetPositionFn = int (*)(std::uint64_t, const WwiseApi::Transform&);
        using IdFromStringFn = std::uint32_t (*)(const wchar_t*);

        PostEventFn postEvent = nullptr;
        SetSwitchFn setSwitch = nullptr;
        UnregisterFn unregister = nullptr;
        StopAllFn stopAll = nullptr;
        StopPlayingFn stopPlaying = nullptr;
        SetPositionFn setPosition = nullptr;
        IdFromStringFn idFromString = nullptr;

        DWORD heardThread = 0;
        const AWorldInfo* listening = nullptr;

        // Double-buffered capture ring: the poll drains one while game-thread hooks fill the other.
        constexpr std::size_t Room = 2048;
        std::array<std::array<Heard, Room>, 2> buffers{};
        std::array<std::size_t, 2> counts{};
        std::size_t filling = 0;

        // Tracks the newest posted emitter until its next SetPosition so SetPosition pays one compare on all others.
        std::uint64_t awaitingPlace = 0;
        std::size_t awaitingAt = 0;

        std::mutex installing;
        bool installed = false;
        bool tried = false;

        // Emitter IDs below this threshold are engine sentinels (e.g. 2 for global sounds), not UAkComponent addresses.
        constexpr std::uint64_t LowestObject = 0x10000;

        bool Placeless(std::uint64_t object) {
            return object < LowestObject || object == ~std::uint64_t{0};
        }

        bool Hearing() {
            return listening && GetCurrentThreadId() == heardThread;
        }

        std::size_t HashSoundObject(std::uint64_t x) noexcept {
            x ^= x >> 33;
            x *= 0xff51afd7ed558ccdull;
            x ^= x >> 33;
            return static_cast<std::size_t>(x);
        }

        void Note(SoundKind kind, std::uint64_t object, std::uint32_t id, std::uint32_t value, std::uint8_t side = 0, std::uint32_t thirdPerson = 0) {
            auto& count = counts[filling];
            if (count == Room) return;

            Heard& heard = buffers[filling][count];
            if (!GameReads::ReadWorldSeconds(listening, heard.worldSeconds)) return;

            // Events heard both ways are posted as third-person first, then immediately as first-person.
            if (thirdPerson && count > 0) {
                const Heard& before = buffers[filling][count - 1];
                if (before.kind == SoundKind::Post && before.object == object && before.id == thirdPerson) thirdPerson = 0;
            }

            heard.object = object;
            heard.id = id;
            heard.value = value;
            heard.kind = kind;
            heard.side = side;
            heard.thirdPerson = thirdPerson;
            heard.owner = {};
            heard.placedByGame = false;

            if ((kind == SoundKind::Post || kind == SoundKind::Switch) && !Placeless(object)) GameReads::ReadSoundOwner(object, heard.owner);
            if (kind == SoundKind::Post && !Placeless(object)) {
                awaitingPlace = object;
                awaitingAt = count;
            }
            ++count;
        }

        std::uint32_t PostEventHook(const wchar_t* name, std::uint64_t object, std::uint32_t flags, void* callback, void* cookie, std::uint32_t externals, void* sources, std::uint32_t playing) {
            const auto result = postEvent(name, object, flags, callback, cookie, externals, sources, playing);
            if (result && Hearing()) {
                const auto event = ReadEventName(name);
                Note(SoundKind::Post, object, event.id, result, event.side, event.thirdPerson);
            }
            return result;
        }

        int SetSwitchHook(const wchar_t* group, const wchar_t* state, std::uint64_t object) {
            const int result = setSwitch(group, state, object);
            if (result == WwiseApi::AkSuccess && Hearing()) Note(SoundKind::Switch, object, NameId(group), NameId(state));
            return result;
        }

        int UnregisterHook(std::uint64_t object) {
            if (Hearing()) Note(SoundKind::End, object, 0, 0);
            return unregister(object);
        }

        void StopAllHook(std::uint64_t object) {
            if (Hearing()) Note(SoundKind::End, object, 0, 0);
            stopAll(object);
        }

        void StopPlayingHook(std::uint32_t playing, std::int32_t fade, int curve) {
            if (Hearing()) Note(SoundKind::StopPlaying, 0, playing, 0);
            stopPlaying(playing, fade, curve);
        }

        int SetPositionHook(std::uint64_t object, const WwiseApi::Transform& transform) {
            if (object == awaitingPlace && Hearing()) {
                awaitingPlace = 0;
                Heard& heard = buffers[filling][awaitingAt];
                if (std::isfinite(transform[6]) && std::isfinite(transform[7]) && std::isfinite(transform[8])) {
                    heard.placedByGame = true;
                    heard.x = -transform[6];
                    heard.y = transform[8];
                    heard.z = transform[7];
                }
            }
            return setPosition(object, transform);
        }

    } // namespace

    Targets GameTargets() {
        const HMODULE game = WwiseApi::GameModule();
        if (!game) return {};

        const auto find = [game](const char* name) { return WwiseApi::FindExport<void*>(game, name); };
        return {
            find("?PostEvent@SoundEngine@AK@@YAKPEB_W_KKP6AXW4AkCallbackType@@PEAUAkCallbackInfo@@@ZPEAXKPEAUAkExternalSourceInfo@@K@Z"),
            find("?SetSwitch@SoundEngine@AK@@YA?AW4AKRESULT@@PEB_W0_K@Z"),
            find(WwiseApi::Exports::UnregisterGameObj),
            find(WwiseApi::Exports::StopAll),
            find(WwiseApi::Exports::StopPlayingID),
            find(WwiseApi::Exports::SetPosition),
            find("?GetIDFromString@SoundEngine@AK@@YAKPEB_W@Z"),
        };
    }

    bool Install(const Targets& targets) {
        std::scoped_lock lock(installing);
        if (tried) return installed;
        tried = true;

        if (!targets.postEvent || !targets.setSwitch || !targets.unregister || !targets.stopAll || !targets.stopPlaying || !targets.setPosition || !targets.idFromString) return false;

        postEvent = reinterpret_cast<PostEventFn>(targets.postEvent);
        setSwitch = reinterpret_cast<SetSwitchFn>(targets.setSwitch);
        unregister = reinterpret_cast<UnregisterFn>(targets.unregister);
        stopAll = reinterpret_cast<StopAllFn>(targets.stopAll);
        stopPlaying = reinterpret_cast<StopPlayingFn>(targets.stopPlaying);
        setPosition = reinterpret_cast<SetPositionFn>(targets.setPosition);
        idFromString = reinterpret_cast<IdFromStringFn>(targets.idFromString);
        UseGameIds(idFromString);
        heardThread = GetCurrentThreadId();

        // Suspend all threads because SoundPlayer may concurrently call SetPosition or StopAll on the presentation thread.
        DetourTransaction transaction("match ledger sounds", DetourTransaction::Threads::All);
        transaction.Attach(&postEvent, &PostEventHook, "PostEvent");
        transaction.Attach(&setSwitch, &SetSwitchHook, "SetSwitch");
        transaction.Attach(&unregister, &UnregisterHook, "UnregisterGameObj");
        transaction.Attach(&stopAll, &StopAllHook, "StopAll");
        transaction.Attach(&stopPlaying, &StopPlayingHook, "StopPlayingID");
        transaction.Attach(&setPosition, &SetPositionHook, "SetPosition");
        installed = transaction.Commit();
        return installed;
    }

    void Listen(const AWorldInfo* world) {
        if (!world) {
            counts = {};
            awaitingPlace = 0;
        }

        listening = installed ? world : nullptr;
    }

    std::span<const Heard> Take() {
        const std::size_t taken = filling;
        filling ^= 1;
        counts[filling] = 0;
        awaitingPlace = 0;
        return {buffers[taken].data(), counts[taken]};
    }

    void Filer::Reset() {
        if (sources_.empty()) {
            sources_.resize(4096);
        } else if (count_ > 0) {
            std::fill(sources_.begin(), sources_.end(), SourceEntry{});
        }

        count_ = 0;
        next_ = 0;
    }

    void Filer::Rehash(std::size_t capacity) {
        std::vector<SourceEntry> nextTable(capacity);
        const std::size_t mask = capacity - 1;
        for (const auto& entry : sources_) {
            if (!entry.occupied) continue;
            std::size_t slot = HashSoundObject(entry.object) & mask;
            while (nextTable[slot].occupied)
                slot = (slot + 1) & mask;
            nextTable[slot] = entry;
        }

        sources_ = std::move(nextTable);
    }

    std::uint16_t Filer::SourceOf(std::uint64_t object) {
        if (sources_.empty()) sources_.resize(4096);

        std::size_t mask = sources_.size() - 1;
        std::size_t slot = HashSoundObject(object) & mask;
        while (sources_[slot].occupied) {
            if (sources_[slot].object == object) return sources_[slot].source;
            slot = (slot + 1) & mask;
        }

        const auto source = NewSource();
        if (source == NoSoundSource) return source;

        if ((count_ + 1) * 2 > sources_.size()) {
            Rehash(sources_.size() * 2);
            mask = sources_.size() - 1;
            slot = HashSoundObject(object) & mask;
            while (sources_[slot].occupied)
                slot = (slot + 1) & mask;
        }

        sources_[slot] = {object, source, true};
        ++count_;
        return source;
    }

    std::uint16_t Filer::EraseSource(std::uint64_t object) {
        if (!count_ || sources_.empty()) return NoSoundSource;

        const std::size_t mask = sources_.size() - 1;
        std::size_t slot = HashSoundObject(object) & mask;
        while (sources_[slot].occupied) {
            if (sources_[slot].object == object) {
                const std::uint16_t found = sources_[slot].source;
                std::size_t empty = slot;
                std::size_t cursor = (slot + 1) & mask;
                while (sources_[cursor].occupied) {
                    const std::size_t home = HashSoundObject(sources_[cursor].object) & mask;
                    if ((empty <= cursor) ? (home <= empty || home > cursor) : (home <= empty && home > cursor)) {
                        sources_[empty] = sources_[cursor];
                        empty = cursor;
                    }
                    cursor = (cursor + 1) & mask;
                }
                sources_[empty] = {};
                --count_;
                return found;
            }
            slot = (slot + 1) & mask;
        }

        return NoSoundSource;
    }

    std::uint16_t Filer::NewSource() {
        return next_ < NoSoundSource ? static_cast<std::uint16_t>(next_++) : NoSoundSource;
    }

    void Filer::File(Model& model, std::span<const Heard> heard, std::span<const PawnSlot> pawns, std::uintptr_t pool, double startTime) {
        // Discard leftover events from a previous world before the session clock starts.
        constexpr double Late = 0.5;
        const auto playerOf = [pawns](const GameReads::SoundOwner& owner) {
            for (const auto& pawn : pawns) {
                if (pawn.pawn && (pawn.pawn == owner.owner || pawn.pawn == owner.instigator || pawn.pawn == owner.ownerOwner)) return pawn.slot;
            }
            return NoStreamPlayer;
        };

        for (const auto& h : heard) {
            const double at = h.worldSeconds - startTime;
            if (at < -Late) continue;

            SoundRecord record{};
            record.at = static_cast<float>((std::max)(at, 0.0));
            record.kind = h.kind;
            record.id = h.id;
            record.value = h.value;
            record.player = NoStreamPlayer;
            record.source = NoSoundSource;

            switch (h.kind) {
                case SoundKind::Post:
                case SoundKind::Switch: {
                    if (Placeless(h.object)) {
                        record.flags = SoundGlobal;
                        record.source = SourceOf(h.object);
                        break;
                    }

                    const bool pooled = pool && h.owner.owner == pool;
                    record.source = pooled && h.kind == SoundKind::Post ? NewSource() : SourceOf(h.object);
                    record.player = pooled ? NoStreamPlayer : playerOf(h.owner);
                    if (h.kind == SoundKind::Switch) break;

                    if (h.placedByGame) {
                        record.x = h.x;
                        record.y = h.y;
                        record.z = h.z;
                        record.flags = SoundPlaced;
                    } else if (h.owner.placed && !pooled) {
                        record.x = h.owner.x;
                        record.y = h.owner.y;
                        record.z = h.owner.z;
                        record.flags = SoundPlaced;
                    }
                    break;
                }
                case SoundKind::End: {
                    const auto known = EraseSource(h.object);
                    if (known == NoSoundSource) continue;
                    record.source = known;
                    break;
                }
                case SoundKind::StopPlaying:
                    break;
            }

            model.AddSound(record, h.kind == SoundKind::Post ? h.side : 0, h.thirdPerson);
        }
    }

} // namespace MatchLedger::SoundCapture
