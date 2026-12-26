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

    struct Job::State {
        State(std::size_t most, std::function<void(std::size_t, std::size_t)> each) : count(most), work(std::move(each)) {}

        void Share(std::size_t hand) {
            for (std::size_t index = next++; index < count; index = next++) {
                try {
                    work(index, hand);
                } catch (...) {
                    if (!failed.exchange(true)) failure = std::current_exception();
                }
                if (++done == count) done.notify_all();
            }
        }

        void Finish() {
            Share(0);
            for (std::size_t now = done; now < count; now = done)
                done.wait(now);
        }

        const std::size_t count;
        const std::function<void(std::size_t, std::size_t)> work;
        std::atomic<std::size_t> next = 0, done = 0;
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
                for (std::size_t helper = 0; helper < helpers && helper < job->count; ++helper)
                    LaunchPinnedWorker(running_[helper], [this, helper] { Run(helper); }, NormalPriority);
            }
            offered_.notify_all();
        }

    private:
        void Run(std::size_t helper) {
            constexpr auto Idle = std::chrono::seconds(5);
            std::shared_ptr<State> last;
            std::unique_lock lock(mutex_);
            while (offered_.wait_for(lock, Idle, [&] { return job_ != last; })) {
                last = job_;
                lock.unlock();
                last->Share(helper + 1);
                lock.lock();
            }
            running_[helper] = false;
        }

        std::mutex mutex_;
        std::condition_variable offered_;
        std::shared_ptr<State> job_;
        std::array<bool, MostHands - 1> running_{};
    };

    Job::Job(std::size_t count, std::function<void(std::size_t, std::size_t)> work) : state_(std::make_shared<State>(count, std::move(work))) {
        if (count) Hands::Shared().Offer(state_);
    }

    Job::~Job() {
        state_->Finish();
    }

    void Job::Finish() {
        state_->Finish();
        if (state_->failure) std::rethrow_exception(std::exchange(state_->failure, nullptr));
    }

} // namespace MatchLedger::Crew
