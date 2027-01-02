#pragma once

#include <cstddef>
#include <cstdint>

#ifdef _WIN32
#include <xmmintrin.h>
#endif

// Asks for memory about to be read. By the time of a poll the caches have lost the few hundred places it reads, and waiting
// for all of them together takes a fraction of waiting for each in turn. Any address will do, live or not.
namespace MatchLedger::ReadAhead {
    inline void Ask(const void* at, std::size_t bytes) noexcept {
#ifdef _WIN32
        constexpr std::uintptr_t Line = 64;
        const auto begin = reinterpret_cast<std::uintptr_t>(at);
        for (std::uintptr_t line = begin & ~(Line - 1); line < begin + bytes; line += Line)
            _mm_prefetch(reinterpret_cast<const char*>(line), _MM_HINT_T0);
#else
        (void)at;
        (void)bytes;
#endif
    }

    // From `begin` up to, not including, `end`.
    inline void AskBetween(const void* begin, const void* end) noexcept {
        Ask(begin, static_cast<std::size_t>(static_cast<const char*>(end) - static_cast<const char*>(begin)));
    }

    template<class T, class... Members>
    void AskFor(const T* object, Members... members) noexcept {
        if (object) (Ask(&(object->*members), sizeof(object->*members)), ...);
    }
} // namespace MatchLedger::ReadAhead
