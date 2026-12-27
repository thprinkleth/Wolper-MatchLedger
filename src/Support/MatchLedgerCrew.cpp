#include "Support/MatchLedgerCrew.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <thread>
#include <utility>

#include "Support/MatchLedgerWorker.h"

namespace MatchLedger::Crew {

    namespace {
        // The crew's parts end and a picture's jobs follow each other sooner than a thread falls asleep and wakes up.
        template<typename Come>
        void StayAwakeFor(const Come& come) {
            constexpr auto Longest = std::chrono::microseconds(100);
            const auto until = std::chrono::steady_clock::now() + Longest;
            while (!come() && std::chrono::steady_clock::now() < until)
                std::this_thread::yield();
        }
    } // namespace

    struct Job::State {
        State(std::size_t most, std::function<void(std::size_t, std::size_t)> each, std::size_t early) : count(most), first(early), work(std::move(each)) {}

        void Do(std::size_t index, std::size_t hand) {
            try {
                work(index, hand);
            } catch (...) {
                if (!failed.exchange(true)) failure = std::current_exception();
            }
            if (index < first && ++firstDone == first) firstDone.notify_all();
            if (++done == count) done.notify_all();
        }

        void Share(std::size_t hand) {
            for (std::size_t index = next++; index < count; index = next++)
                Do(index, hand);
        }

        void FinishFirst() {
            for (std::size_t index = next; index < first; index = next)
                if (next.compare_exchange_strong(index, index + 1)) Do(index, 0);
            Await(firstDone, first);
        }

        void Finish() {
            Share(0);
            Await(done, count);
        }

        static void Await(const std::atomic<std::size_t>& reached, std::size_t all) {
            StayAwakeFor([&] { return reached >= all; });
            for (std::size_t now = reached; now < all; now = reached)
                reached.wait(now);
        }

        const std::size_t count, first;
        const std::function<void(std::size_t, std::size_t)> work;
        std::atomic<std::size_t> next = 0, done = 0, firstDone = 0;
        std::atomic<bool> failed = false;
        std::exception_ptr failure;
    };

    class Job::Hands {
    public:
        // Never destroyed: its threads may outlast the statics.
        static Hands& Shared() {
            static Hands* hands = new Hands;
            return *hands;
        }

        void Offer(const std::shared_ptr<State>& job) {
            // Half the processor's threads at most, so that the game keeps the others.
            static const std::size_t helpers = std::clamp<std::size_t>(std::thread::hardware_concurrency() / 2, 1, MostHands) - 1;
            {
                std::scoped_lock lock(mutex_);
                job_ = job;
                ++offers_;
                for (std::size_t helper = 0; helper < helpers && helper < job->count; ++helper)
                    LaunchPinnedWorker(running_[helper], [this, helper] { Run(helper); }, NormalPriority);
            }
            WakeOne();
        }

    private:
        // Waking a thread takes the one that does it microseconds, so each wakes the next.
        void WakeOne() {
            if (asleep_) offered_.notify_one();
        }

        void Run(std::size_t helper) {
            constexpr auto Idle = std::chrono::seconds(5);
            std::shared_ptr<State> last;
            std::unique_lock lock(mutex_);
            ++asleep_;
            while (offered_.wait_for(lock, Idle, [&] { return job_ != last; })) {
                --asleep_;
                last = job_;
                const std::size_t taken = offers_;
                lock.unlock();
                WakeOne();
                last->Share(helper + 1);
                StayAwakeFor([&] { return offers_ != taken; });
                lock.lock();
                ++asleep_;
            }
            --asleep_;
            running_[helper] = false;
        }

        std::mutex mutex_;
        std::condition_variable offered_;
        std::atomic<std::size_t> offers_ = 0, asleep_ = 0;
        std::shared_ptr<State> job_;
        std::array<bool, MostHands - 1> running_{};
    };

    Job::Job(std::size_t count, std::function<void(std::size_t, std::size_t)> work, std::size_t first) : state_(std::make_shared<State>(count, std::move(work), first)) {
        if (count) Hands::Shared().Offer(state_);
    }

    Job::~Job() {
        state_->Finish();
    }

    void Job::FinishFirst() {
        state_->FinishFirst();
    }

    void Job::Finish() {
        state_->Finish();
        if (state_->failure) std::rethrow_exception(std::exchange(state_->failure, nullptr));
    }

} // namespace MatchLedger::Crew
