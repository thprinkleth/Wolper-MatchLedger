#pragma once

#include <cstddef>
#include <functional>
#include <memory>

namespace MatchLedger::Crew {

    // The caller's thread and the crew's own.
    inline constexpr std::size_t MostHands = 6;

    // Work of one picture that the crew does while the thread that draws goes on. The crew's threads end once no
    // picture has asked for them for a while.
    class Job {
    public:
        // Calls work(index, hand) once for every index below count. No two calls run at once with the same hand.
        Job(std::size_t count, std::function<void(std::size_t index, std::size_t hand)> work, std::size_t first = 0);
        ~Job();
        Job(const Job&) = delete;
        Job& operator=(const Job&) = delete;

        // As Finish, only of the indices below `first`.
        void FinishFirst();
        // Does what nobody has begun, waits for the rest and throws what the work threw.
        void Finish();

        // Has the crew's threads awake for the first job of a picture.
        static void Wake();

    private:
        struct State;
        class Hands;

        std::shared_ptr<State> state_;
    };

} // namespace MatchLedger::Crew
