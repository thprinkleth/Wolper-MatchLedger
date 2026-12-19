#pragma once

#include <atomic>
#include <memory>
#include <utility>

namespace MatchLedger {

#ifdef _LIBCPP_VERSION
    // libc++ (the browser build) has no std::atomic<std::shared_ptr> yet: the same calls through the shared_ptr
    // atomic functions.
    template<class T>
    class AtomicShared {
    public:
        AtomicShared() = default;
        AtomicShared(std::shared_ptr<T> value) : value_(std::move(value)) {}

        std::shared_ptr<T> load(std::memory_order order = std::memory_order_seq_cst) const {
            return std::atomic_load_explicit(&value_, order);
        }

        void store(std::shared_ptr<T> value, std::memory_order order = std::memory_order_seq_cst) {
            std::atomic_store_explicit(&value_, std::move(value), order);
        }

        std::shared_ptr<T> exchange(std::shared_ptr<T> value, std::memory_order order = std::memory_order_seq_cst) {
            return std::atomic_exchange_explicit(&value_, std::move(value), order);
        }

    private:
        std::shared_ptr<T> value_;
    };
#else
    template<class T>
    using AtomicShared = std::atomic<std::shared_ptr<T>>;
#endif

} // namespace MatchLedger
