#pragma once

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <cstddef>
#include <cstdint>

namespace MatchLedger::WwiseApi {

    constexpr int AkSuccess = 1;

    // AkTransform: front, top, then position, each as Wwise holds an engine vector (-X, Z, Y).
    using Transform = float[9];

    struct PoolStats {
        std::uint32_t reserved;
        std::uint32_t used;
        std::uint32_t maximumFreeBlock;
        std::uint32_t allocations;
        std::uint32_t frees;
        std::uint32_t peakUsed;
    };

    // AkObjectInfo: sound or container targeted by an event (depth 0 for direct targets).
    struct ObjectInfo {
        std::uint32_t object;
        std::uint32_t parent;
        std::int32_t depth;
    };

    // AkPositioningInfo layout in Wwise 2016.2; 2D sounds have attenuated == false.
    struct PositioningInfo {
        float centerPercent;
        std::int32_t panner;
        std::int32_t source;
        bool updateEachFrame;
        bool spatialized;
        bool attenuated;
        bool cone;
        std::uint8_t rest[0x2c];
    };

    static_assert(sizeof(ObjectInfo) == 12 && sizeof(PositioningInfo) == 0x3c);

    // The sound engine calls the replay player makes: the game's Wwise in game, and Wolper's own engine
    // (MatchLedgerSoundEngine) in the browser viewer and for a saved clip.
    struct Wwise {
        using BankCallback = void (*)(std::uint32_t bank, const void* inMemory, int result, int pool, void* cookie);

        bool (*isInitialized)() = nullptr;
        int (*registerObject)(std::uint64_t object, std::uint32_t listeners) = nullptr;
        int (*unregisterObject)(std::uint64_t object) = nullptr;
        int (*setPosition)(std::uint64_t object, const Transform& where) = nullptr;
        int (*setListenerPosition)(const Transform& where, std::uint32_t listener) = nullptr;
        std::uint32_t (*postEvent)(std::uint32_t event, std::uint64_t object, std::uint32_t flags, void* callback, void* cookie, std::uint32_t externals, void* sources, std::uint32_t playing) = nullptr;
        int (*setSwitch)(std::uint32_t group, std::uint32_t state, std::uint64_t object) = nullptr;
        void (*stopAll)(std::uint64_t object) = nullptr;
        void (*stopPlaying)(std::uint32_t playing, std::int32_t fadeMs, int curve) = nullptr;
        int (*setVolume)(std::uint64_t object, float volume) = nullptr;
        // SetRTPCValue by ID, on one object.
        int (*setParameter)(std::uint32_t parameter, float value, std::uint64_t object, std::int32_t fadeMs, int curve, bool bypassInterpolation) = nullptr;
        int (*setListenerSpatialization)(std::uint32_t listener, bool spatialized, std::uint32_t channels, float* offsets) = nullptr;
        int (*poolStats)(int pool, PoolStats* stats) = nullptr;
        const int* defaultPool = nullptr;
        // LoadBank blocks; UnloadBank queues. Banks are not ref-counted, so game-requested banks must never be unloaded here.
        int (*loadBank)(const wchar_t* name, int pool, std::uint32_t& bank) = nullptr;
        int (*unloadBank)(const wchar_t* name, const void* inMemory, BankCallback done, void* cookie) = nullptr;
        // Query APIs take Wwise's main audio lock: call only on the background runner thread.
        int (*queryObjects)(std::uint32_t event, std::uint32_t& count, ObjectInfo* objects) = nullptr;
        int (*positioning)(std::uint32_t object, PositioningInfo& info) = nullptr;
        // Readies what these events play ahead of their posts, where an engine has to fetch its sounds. Runner thread.
        void (*prefetch)(const std::uint32_t* events, std::size_t count) = nullptr;
    };

#ifdef _WIN32
    namespace Exports {
        inline constexpr const char* UnregisterGameObj = "?UnregisterGameObj@SoundEngine@AK@@YA?AW4AKRESULT@@_K@Z";
        inline constexpr const char* StopAll = "?StopAll@SoundEngine@AK@@YAX_K@Z";
        inline constexpr const char* StopPlayingID = "?StopPlayingID@SoundEngine@AK@@YAXKJW4AkCurveInterpolation@@@Z";
        inline constexpr const char* SetPosition = "?SetPosition@SoundEngine@AK@@YA?AW4AKRESULT@@_KAEBVAkTransform@@@Z";
    } // namespace Exports

    inline HMODULE GameModule() {
        return GetModuleHandleW(L"Paladins.exe");
    }

    template<class T>
    T FindExport(HMODULE game, const char* name) {
        return game ? reinterpret_cast<T>(GetProcAddress(game, name)) : nullptr;
    }
#endif

} // namespace MatchLedger::WwiseApi
