#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include "ext/json.hpp"
#include "src/Game/GamePackage.h"
#include "src/Game/UpkTool.h"

// Reads the player's own game files through Tempest's tool (UpkTool). Background threads run the jobs, one
// while a match is played or expected and more outside one, taking turns on one open copy of the tool, which stays
// open while jobs are waiting and for 5 seconds after. Three copies side by side loaded slower than one and took
// far more memory.
// In game, the tool's answers to reads are kept on disk for the current game files, all but the largest, and what loads
// make of them is kept beside them (FindBaked), so a load seen before neither starts the tool nor works it out again.
// In the browser each load does both, from the game's files kept there.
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

    // From the most pressing on. Each waits until none of those before it do, so a match loads its map, then what is seen
    // through a player's eyes, then the players, then their effects.
    enum class Priority : std::uint8_t {
        Urgent, // The latest first: the map, and what the eyes a picture looks through need.
        FirstPerson,
        Normal,       // Models in the third person, and what has no place of its own.
        ShownEffects, // The latest first: those a picture has now.
        Effects,
        Idle, // Reading ahead of any need.
        Count
    };

    // Any thread.
    bool MatchIsPlayed();
    // Any thread. While a match is played or expected (ExpectMatch), background work gives way to the game: it takes one
    // thread with the tool and one aside, below the game's priority, and little memory, and on a PC the game leaves
    // nothing to spare it rests for as long as it works, so that its loads take longer there.
    bool GivesWay();
    // From a match's draft until it begins.
    void ExpectMatch(bool expected);
    // For a job that works long without a call, now and then: the rest it owes while it gives way.
    void RestIfBusy();

    // Safe on any thread: the job runs on one of the tool's background threads, beside any other job, so what jobs
    // share goes under a lock. Whatever a job points at must never be destroyed.
    // Reading is what a loading bar says while it runs, as "Loading mounts". A waiting job with a key can be brought
    // forward by Promote.
    void Run(Job job, Priority priority = Priority::Normal, const char* reading = nullptr, std::string key = {});
    // Moves the job of this key, if it still waits at a less pressing priority, to this one.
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
    // What a load made of the tool's answers, kept on disk under a key that names it and everything that decided it, for
    // these game files (Assets/MatchLedgerBaked.h puts values in and takes them out, and tells builds apart). FindBaked hands
    // the bytes kept under the key to `read`, false when there are none or `read` refuses them. KeepBaked makes the
    // bytes and writes them later, on a background thread: `bytes` gives them with that many more left free ahead of
    // them, a multiple of 16, for what the record says of itself. Any thread.
    bool FindBaked(const std::string& key, const std::function<bool(std::span<const std::uint8_t>)>& read);
    void KeepBaked(std::string key, std::function<std::vector<std::uint8_t>(std::size_t ahead)> bytes);
    // What all of that and the tool's answers take on disk, and deleting it, for the player to have the space back: loads
    // read the game's files again after it. ForgetKept is false when another game process still uses some. Both block.
    std::uint64_t KeptBytes();
    bool ForgetKept();
    // How many answers so far were refusals that pass, of a tool that had stopped or wasn't ready: they say nothing of
    // the game's files, so what a load made while this went up is not for KeepBaked.
    unsigned PassingRefusals();
    // In a job of Run: until this is called again on its thread, what the tool reports while it
    // exports a map goes into progress->within. Null stops it.
    void ReportExportTo(LoadProgress* progress);
    std::string Utf8(const std::filesystem::path& path);
    // One of the game's packages, read without the tool. The last few asked for are shared while jobs run, as the loads of
    // one champion ask for the same a dozen times. Null for one that can't be read. Any thread.
    std::shared_ptr<const GamePackage::Package> OpenPackage(const std::filesystem::path& path);
    // GamePackage::ReadTextures of one opened so.
    std::unordered_map<std::string, GamePackage::Image> ReadTextures(const std::filesystem::path& path, std::span<const std::string> names);
    // Whether a mod changed this package of the game's, a path as the tool gives it, and whether one changed any: the
    // launcher keeps the original of each file its mods change. Never in the browser.
    bool ChangedByMod(std::string_view package);
    bool AnyChangedByMods();
    // Lets go of this reference away from the calling thread, as freeing a whole map takes a frame's worth of time.
    void FreeInBackground(std::shared_ptr<const void> held);
} // namespace MatchLedger::GameFiles
