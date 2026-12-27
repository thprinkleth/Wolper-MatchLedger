#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <shared_mutex>

namespace MatchLedger {

    // A shared mutex for what several threads read all the time and seldom write. Even a shared lock writes to its mutex, so
    // readers of one would wait for each other's cache line: here each thread has one of a few, and a writer takes them all.
    class ReadersMutex {
    public:
        void lock() {
            for (Stripe& stripe : stripes_)
                stripe.mutex.lock();
        }

        void unlock() {
            for (Stripe& stripe : stripes_)
                stripe.mutex.unlock();
        }

        void lock_shared() {
            Own().lock_shared();
        }

        void unlock_shared() {
            Own().unlock_shared();
        }

    private:
        static constexpr std::size_t CacheLine = 64;

        struct Stripe {
            std::shared_mutex mutex;
            std::array<std::byte, CacheLine> apart;
        };

        std::shared_mutex& Own() {
            static std::atomic<std::size_t> threads = 0;
            thread_local const std::size_t own = threads++;
            return stripes_[own % stripes_.size()].mutex;
        }

        std::array<Stripe, 8> stripes_;
    };

} // namespace MatchLedger
