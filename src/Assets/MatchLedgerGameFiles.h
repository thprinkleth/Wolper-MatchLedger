#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "ext/json.hpp"
#include "src/Game/UpkTool.h"

// Reads the player's own game files through Tempest's tool (UpkTool). Background threads run the jobs, two
// while a match is played and more outside one, taking turns on one open copy of the tool, which stays open
// while jobs are waiting and for 5 seconds after. Three copies side by side loaded slower than one and took
// far more memory.
// The tool's answers to reads are kept on disk for the current game files, so a load seen before
// never starts the tool.
namespace MatchLedger::GameFiles {
    using Reply = UpkTool::Reply;
    using Call = std::function<Reply(const char* method, const nlohmann::json& params)>;
    using Job = std::function<void(const Call&)>;
    // How far one load has got. The background thread writes it and any thread reads it, with no lock.
    struct LoadProgress {
        using Clock = std::chrono::steady_clock;
        std::atomic<int> stage{0};
        std::atomic<float> within{0}; // How far through the stage, 0 until something measures it.
        std::atomic<Clock::rep> stageStart{Clock::now().time_since_epoch().count()};
        // Stage last: a reader who sees it also sees what goes with it.
        void Begin(int next) {
            within.store(0);
            stageStart.store(Clock::now().time_since_epoch().count());
            stage.store(next);
        }
    };

    enum class Priority : std::uint8_t {
        Urgent, // Ahead of those waiting, after the one running.
        Normal, // In turn.
        Idle    // Only once nothing else waits: reading ahead of any need.
    };

    // Safe on any thread: the job runs on one of the tool's background threads, beside any other job, so what jobs
    // share goes under a lock. Whatever a job points at must never be destroyed.
    // Reading is what a loading bar says while it runs, as "Loading mounts". A waiting job with a key can be brought
    // forward by Promote.
    void Run(Job job, Priority priority = Priority::Normal, const char* reading = nullptr, std::string key = {});
    // Moves the job of this key, if it hasn't started, to wait in turn or ahead: an idle one to either, one in turn ahead.
    void Promote(const std::string& key, Priority priority);
    // The tool's jobs so far, for how far a load has got: all are done when finished reaches posted.
    struct Backlog {
        std::uint64_t posted = 0, finished = 0;
        const char* reading = nullptr; // The latest running job's that named one.
    };

    Backlog ToolBacklog();
    // Work that needs no tool, on a few background threads at once, so that the tool's goes on meanwhile.
    // Jobs may run side by side and in any order. Whatever they point at must never be destroyed either.
    void RunAside(std::function<void()> work);
    // As RunAside, ahead of the jobs waiting: for short work a picture waits on.
    void RunAsideFirst(std::function<void()> work);
    // For work aside that needs the tool now and then: each call goes ahead of the tool's waiting jobs and
    // blocks until the tool answers, so the tool reads for others while that work goes on. Never in a job of Run.
    Call CallFromAside();
    // In a job of Run: until this is called again on its thread, what the tool reports while it
    // exports a map goes into progress->within. Null stops it.
    void ReportExportTo(LoadProgress* progress);
    std::string Utf8(const std::filesystem::path& path);
    // Lets go of this reference away from the calling thread, as freeing a whole map takes a frame's worth of time.
    void FreeInBackground(std::shared_ptr<const void> held);
} // namespace MatchLedger::GameFiles
