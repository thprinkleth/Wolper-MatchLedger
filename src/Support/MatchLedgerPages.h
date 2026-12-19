#pragma once

#ifdef _WIN32
#include <windows.h>
#else
#include <cstdlib>
#endif

#include <cstddef>

// Memory reserved up front and committed as it fills, so what is published never moves. Without lazy commit
// (wasm) a reservation is the whole zeroed allocation.
namespace MatchLedger::Pages {
#ifdef _WIN32
    inline std::byte* Reserve(std::size_t bytes) {
        return static_cast<std::byte*>(VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_READWRITE));
    }

    inline bool Commit(std::byte* at, std::size_t bytes) {
        return VirtualAlloc(at, bytes, MEM_COMMIT, PAGE_READWRITE) != nullptr;
    }

    inline void Release(std::byte* base) {
        VirtualFree(base, 0, MEM_RELEASE);
    }
#else
    inline std::byte* Reserve(std::size_t bytes) {
        return static_cast<std::byte*>(std::calloc(1, bytes));
    }

    inline bool Commit(std::byte*, std::size_t) {
        return true;
    }

    inline void Release(std::byte* base) {
        std::free(base);
    }
#endif
} // namespace MatchLedger::Pages
