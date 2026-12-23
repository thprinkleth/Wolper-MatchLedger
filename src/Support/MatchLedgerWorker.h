#pragma once

#ifdef _WIN32
#include <windows.h>
#else
#include <thread>
#endif

namespace MatchLedger {

#ifdef _WIN32
    inline constexpr int LowestPriority = THREAD_PRIORITY_LOWEST;
    inline constexpr int NormalPriority = THREAD_PRIORITY_NORMAL;

    // Spawns a background thread that pins the owning DLL via GetModuleHandleExW
    // and releases it with FreeLibraryAndExitThread on exit, avoiding loader-lock
    // deadlocks during DLL unload or process exit.
    // Call under the caller's mutex; runningFlag is set to true on success.
    template<class Fn>
    bool LaunchPinnedWorker(bool& runningFlag, Fn&& work, int threadPriority = LowestPriority) {
        if (runningFlag) return true;

        struct Payload {
            HMODULE module;
            int priority;
            Fn work;
        };

        struct Runner {
            static DWORD WINAPI Entry(void* raw) {
                Payload* payload = static_cast<Payload*>(raw);
                HMODULE module = payload->module;
                const int priority = payload->priority;
                Fn fn = static_cast<Fn&&>(payload->work);
                delete payload;

                SetThreadPriority(GetCurrentThread(), priority);
                fn();
                FreeLibraryAndExitThread(module, 0);
            }
        };

        HMODULE module = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&Runner::Entry), &module)) return false;

        auto* payload = new Payload{module, threadPriority, static_cast<Fn&&>(work)};
        if (HANDLE thread = CreateThread(nullptr, 0, &Runner::Entry, payload, 0, nullptr)) {
            CloseHandle(thread);
            runningFlag = true;
            return true;
        }

        delete payload;
        FreeLibrary(module);
        return false;
    }
#else
    inline constexpr int LowestPriority = 0;
    inline constexpr int NormalPriority = 0;

    // In the browser no module unloads and no game shares the threads: a plain detached thread.
    template<class Fn>
    bool LaunchPinnedWorker(bool& runningFlag, Fn&& work, int = LowestPriority) {
        if (runningFlag) return true;
        std::thread(static_cast<Fn&&>(work)).detach();
        runningFlag = true;
        return true;
    }
#endif

} // namespace MatchLedger
