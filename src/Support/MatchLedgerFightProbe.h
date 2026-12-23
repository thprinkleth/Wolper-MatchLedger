#pragma once

// TEMPORARY: the measuring build for the fight view's cost. To remove it, delete this file
// and every line that names FightProbe or fightProbe. It only reads timings and counters,
// and writes one line per state every few seconds to
// %APPDATA%\Wolper\match-ledger\fight-view-timing.txt. Everything runs on the presentation
// thread except the raw packet counters, which the window thread adds to. Only internal builds
// (WOLPER_MATCH_LEDGER_FIGHT_PROBE) keep timings, query the GPU or write the file.

#ifdef _WIN32
#include <windows.h>
#ifdef __d3d11_h__
#include <wrl/client.h>
#endif
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <vector>
#include "Storage/MatchLedgerStorage.h"

namespace MatchLedger::FightProbe {
#ifdef WOLPER_MATCH_LEDGER_FIGHT_PROBE
    inline constexpr bool Enabled = true;
#else
    inline constexpr bool Enabled = false;
#endif
    enum State {
        MenuClosed,
        MenuOpen,
        ViewLoading,
        ViewIdle,
        ViewMoving,
        ViewFlying,
        StateCount
    };

    inline constexpr const char* StateNames[StateCount] = {"closed", "menu", "loading", "idle", "moving", "flying"};
    inline constexpr double WindowMs = 5000;
    // Redraws further apart than this mean nothing asked for one, so they say nothing about pacing.
    inline constexpr double PauseMs = 250;

#ifdef _WIN32
    inline std::int64_t Ticks() {
        LARGE_INTEGER value;
        QueryPerformanceCounter(&value);
        return value.QuadPart;
    }

    inline double TicksPerMs() {
        static const double perMs = [] {
            LARGE_INTEGER frequency;
            QueryPerformanceFrequency(&frequency);
            return static_cast<double>(frequency.QuadPart) / 1000.0;
        }();
        return perMs;
    }
#else
    inline std::int64_t Ticks() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    inline double TicksPerMs() {
        return 1e6;
    }
#endif

    inline float MsSince(std::int64_t started) {
        return static_cast<float>(static_cast<double>(Ticks() - started) / TicksPerMs());
    }

    struct Series {
        std::vector<float> values;
        double sum = 0;
        void Add(float ms) {
            if constexpr (Enabled) {
                values.push_back(ms);
                sum += ms;
            }
        }

        // Writes name=mean/p1/p50/p99/max(count) and starts over.
        void Append(std::string& line, const char* name) {
            if (values.empty()) return;
            const auto percentile = [this](double share) {
                const auto at = static_cast<std::ptrdiff_t>(share * static_cast<double>(values.size() - 1) + 0.5);
                std::nth_element(values.begin(), values.begin() + at, values.end());
                return values[static_cast<std::size_t>(at)];
            };

            const float p1 = percentile(0.01), p50 = percentile(0.5), p99 = percentile(0.99), max = *std::max_element(values.begin(), values.end());
            char text[128];
            std::snprintf(text, sizeof(text), " %s=%.3f/%.3f/%.3f/%.3f/%.3f(%zu)", name, sum / static_cast<double>(values.size()), p1, p50, p99, max, values.size());
            line += text;
            values.clear();
            sum = 0;
        }
    };

    struct Counters {
        std::uint64_t wanted = 0, held = 0, redraws = 0, pauses = 0, gpuDisjoint = 0, gpuDropped = 0, cursorTravel = 0;
        std::uint64_t draws = 0, triangles = 0, statTriangles = 0, statClipped = 0, statVertices = 0, statPixels = 0;
        int width = 0, height = 0, samples = 0;
    };

    struct Block {
        Series frame, redraw, renderCpu, gpu, gpuMap, cursor, fly, page, target, pose, modelUpload;
        Counters counts;
    };

    inline Block* Blocks() {
        // Never destroyed: Present can still run while the process exits.
        static Block* blocks = new Block[StateCount];
        return blocks;
    }

    inline State currentState = MenuClosed;
    inline Block& Current() {
        return Blocks()[currentState];
    }

    inline bool viewLoading = false, viewReady = false, viewFloating = false;
    inline std::int64_t lastRedraw = 0;
    inline float lastFlushMs = 0;
    inline std::atomic<std::uint64_t> rawMouse{0}, rawAbsolute{0}, rawTravel{0}, rawKeyboard{0}, rawOther{0};

    struct Timed {
        Series& series;
        std::int64_t started = Ticks();
        explicit Timed(Series& target) : series(target) {}
        ~Timed() {
            series.Add(MsSince(started));
        }
    };

    // Before each Draw: the floating size counts as flying from its first redraw to its last,
    // fades included, so the other states only ever report the card's size.
    inline void NoteFloating(bool floating) {
        viewFloating = floating;
        if (floating)
            currentState = ViewFlying;
        else if (currentState == ViewFlying)
            currentState = ViewMoving;
    }

    inline void NoteRedraw() {
        const std::int64_t now = Ticks();
        Block& block = Current();
        ++block.counts.redraws;
        if (lastRedraw) {
            const double ms = static_cast<double>(now - lastRedraw) / TicksPerMs();
            if (ms <= PauseMs)
                block.redraw.Add(static_cast<float>(ms));
            else
                ++block.counts.pauses;
        }

        lastRedraw = now;
    }

    template<typename Batches>
    void NoteDrawn(const Batches& batches, std::size_t actorVertices, std::size_t modelDraws, std::size_t modelTriangles, int width, int height, int samples) {
        Counters& counts = Current().counts;
        // Each actor vertex is drawn twice: once behind walls and once in front.
        counts.draws = batches.size() + (actorVertices ? 2 : 0) + modelDraws;
        counts.triangles = actorVertices * 2 / 3 + modelTriangles;
        for (const auto& batch : batches)
            counts.triangles += batch.indexCount / 3;
        counts.width = width;
        counts.height = height;
        counts.samples = samples;
    }

    inline void NoteCursor(std::int64_t started, int moveX, int moveY) {
        Block& block = Current();
        block.cursor.Add(MsSince(started));
        block.counts.cursorTravel += static_cast<std::uint64_t>(std::abs(moveX)) + static_cast<std::uint64_t>(std::abs(moveY));
    }

#ifdef _WIN32
    // Window thread, for packets already read while flying.
    inline void NoteRawPacket(const RAWINPUT& input) {
        if (input.header.dwType == RIM_TYPEKEYBOARD) {
            rawKeyboard.fetch_add(1, std::memory_order_relaxed);
        } else if (input.header.dwType != RIM_TYPEMOUSE) {
            rawOther.fetch_add(1, std::memory_order_relaxed);
        } else if (input.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) {
            rawMouse.fetch_add(1, std::memory_order_relaxed);
            rawAbsolute.fetch_add(1, std::memory_order_relaxed);
        } else {
            rawMouse.fetch_add(1, std::memory_order_relaxed);
            rawTravel.fetch_add(static_cast<std::uint64_t>(std::abs(input.data.mouse.lLastX)) + static_cast<std::uint64_t>(std::abs(input.data.mouse.lLastY)), std::memory_order_relaxed);
        }
    }

    inline std::filesystem::path LogPath() {
        return Storage::Directory().parent_path() / L"fight-view-timing.txt";
    }

    inline void WriteLine(std::string line) {
        static const HANDLE file = [] {
            const auto path = LogPath();
            std::error_code error;
            std::filesystem::create_directories(path.parent_path(), error);
            return CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        }();
        if (file == INVALID_HANDLE_VALUE) return;
        line += "\r\n";
        DWORD written = 0;
        WriteFile(file, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
    }

    // qpc is the clock the lows recorder stamps its marks and frames with.
    inline std::string Stamp() {
        SYSTEMTIME time;
        GetLocalTime(&time);
        char text[64];
        std::snprintf(text, sizeof(text), "%04d-%02d-%02d %02d:%02d:%02d qpc=%lld", time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute, time.wSecond, static_cast<long long>(Ticks()));
        return text;
    }

    // What the display and the raw mouse look like: read once, when flying starts.
    inline void LogEnvironment(HWND window) {
        std::string line = Stamp() + " environment";
        char text[256];
        RECT client{};
        if (window) GetClientRect(window, &client);
        MONITORINFOEXW monitor{};
        monitor.cbSize = sizeof(monitor);
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        const HMONITOR handle = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
        const bool hasMonitor = handle && GetMonitorInfoW(handle, &monitor);
        const bool hasMode = hasMonitor && EnumDisplaySettingsW(monitor.szDevice, ENUM_CURRENT_SETTINGS, &mode);
        int pointer[3]{}, pointerSpeed = 0;
        SystemParametersInfoW(SPI_GETMOUSE, 0, pointer, 0);
        SystemParametersInfoW(SPI_GETMOUSESPEED, 0, &pointerSpeed, 0);
        std::snprintf(text, sizeof(text), " hertz=%lu client=%ldx%ld monitor=%ldx%ld pointerAcceleration=%d pointerSpeed=%d host=%p", hasMode ? mode.dmDisplayFrequency : 0, client.right, client.bottom, monitor.rcMonitor.right - monitor.rcMonitor.left, monitor.rcMonitor.bottom - monitor.rcMonitor.top, pointer[2], pointerSpeed, static_cast<void*>(window));
        line += text;
        RAWINPUTDEVICE devices[16];
        UINT count = 16;
        const UINT registered = GetRegisteredRawInputDevices(devices, &count, sizeof(RAWINPUTDEVICE));
        if (registered == UINT(-1)) {
            line += " rawDevices=failed";
        } else {
            for (UINT i = 0; i < registered; ++i) {
                char className[64]{};
                if (devices[i].hwndTarget) GetClassNameA(devices[i].hwndTarget, className, sizeof(className));
                std::snprintf(text, sizeof(text), " raw[page=%u,usage=%u,flags=0x%lx,target=%p,class=%s]", devices[i].usUsagePage, devices[i].usUsage, devices[i].dwFlags, static_cast<void*>(devices[i].hwndTarget), className);
                line += text;
            }
        }

        WriteLine(std::move(line));
    }

    inline void Flush(HWND window) {
        const std::int64_t started = Ticks();
        static bool wroteHeader = false;
        if (!wroteHeader) {
            wroteHeader = true;
            WriteLine("# session " + Stamp() + " series are mean/p1/p50/p99/max(count) in ms");
            LogEnvironment(window);
        }

        const std::uint64_t mouse = rawMouse.exchange(0, std::memory_order_relaxed), absolute = rawAbsolute.exchange(0, std::memory_order_relaxed), travel = rawTravel.exchange(0, std::memory_order_relaxed), keyboard = rawKeyboard.exchange(0, std::memory_order_relaxed), other = rawOther.exchange(0, std::memory_order_relaxed);
        for (int i = 0; i < StateCount; ++i) {
            Block& block = Blocks()[i];
            if (block.frame.values.empty()) continue;
            const Counters& counts = block.counts;
            char text[256];
            std::string line = Stamp() + " state=" + StateNames[i];
            block.frame.Append(line, "frameMs");
            std::snprintf(text, sizeof(text), " redraws=%llu wanted=%llu held=%llu pauses=%llu", counts.redraws, counts.wanted, counts.held, counts.pauses);
            line += text;
            block.redraw.Append(line, "redrawMs");
            block.renderCpu.Append(line, "renderCpuMs");
            block.gpu.Append(line, "gpuMs");
            block.gpuMap.Append(line, "gpuMapMs");
            if (counts.gpuDisjoint || counts.gpuDropped) {
                std::snprintf(text, sizeof(text), " gpuDisjoint=%llu gpuDropped=%llu", counts.gpuDisjoint, counts.gpuDropped);
                line += text;
            }
            block.cursor.Append(line, "cursorMs");
            block.fly.Append(line, "flyMs");
            block.page.Append(line, "pageMs");
            block.target.Append(line, "targetMs");
            block.pose.Append(line, "poseMs");
            block.modelUpload.Append(line, "modelUploadMs");
            if (counts.draws) {
                std::snprintf(text, sizeof(text), " draws=%llu triangles=%llu pixels=%dx%d samples=%d", counts.draws, counts.triangles, counts.width, counts.height, counts.samples);
                line += text;
            }
            if (counts.statTriangles) {
                std::snprintf(text, sizeof(text), " statTriangles=%llu statClipped=%llu statVertices=%llu statPixels=%llu", counts.statTriangles, counts.statClipped, counts.statVertices, counts.statPixels);
                line += text;
            }
            if (i == ViewFlying) {
                std::snprintf(text, sizeof(text), " cursorTravel=%llu rawMouse=%llu rawAbsolute=%llu rawTravel=%llu rawKeyboard=%llu rawOther=%llu", counts.cursorTravel, mouse, absolute, travel, keyboard, other);
                line += text;
            }

            std::snprintf(text, sizeof(text), " lastFlushMs=%.3f", lastFlushMs);
            line += text;
            WriteLine(std::move(line));
            block.counts = {};
        }

        lastFlushMs = MsSince(started);
    }

    // Each Present, before the menu is built.
    inline void EndFrame(HWND window, bool menuOpen, bool flying) {
        const std::int64_t now = Ticks();
        static std::int64_t lastFrame = now, lastFlush = now;
        static State lastState = MenuClosed;
        const bool recentRedraw = lastRedraw && static_cast<double>(now - lastRedraw) / TicksPerMs() < PauseMs;
        const State state = viewLoading ? ViewLoading : !viewReady ? (menuOpen ? MenuOpen : MenuClosed) : flying || viewFloating ? ViewFlying : recentRedraw ? ViewMoving : ViewIdle;
        viewLoading = viewReady = viewFloating = false;
        Blocks()[state].frame.Add(static_cast<float>(static_cast<double>(now - lastFrame) / TicksPerMs()));
        lastFrame = now;
        if (state == ViewFlying && lastState != ViewFlying) LogEnvironment(window);
        lastState = state;
        currentState = state;
        if (static_cast<double>(now - lastFlush) / TicksPerMs() >= WindowMs) {
            lastFlush = now;
            Flush(window);
        }
    }
#endif

#ifdef __d3d11_h__
    // GPU time of a redraw from timestamp queries. Results are picked up later without waiting,
    // and a redraw that finds no free slot goes unmeasured rather than stalling.
    class GpuTimer {
    public:
        void Begin(ID3D11Device* device, ID3D11DeviceContext* context) {
            if (!created_) Create(device);
            timing_ = counting_ = false;
            // Now and then the counters instead. They can slow a redraw, so these go untimed.
            constexpr unsigned CountEvery = 32;
            if (++redraws_ % CountEvery == 0) {
                if (statistics_ && !statisticsPending_) {
                    context->Begin(statistics_.Get());
                    counting_ = true;
                }
                return;
            }
            if (pending_ == slots_.size()) {
                ++Current().counts.gpuDropped;
                return;
            }
            Slot& slot = slots_[next_];
            if (!slot.disjoint) return;
            slot.state = currentState;
            context->Begin(slot.disjoint.Get());
            context->End(slot.start.Get());
            timing_ = true;
        }

        void AfterMap(ID3D11DeviceContext* context) {
            if (timing_) context->End(slots_[next_].map.Get());
        }

        void End(ID3D11DeviceContext* context) {
            if (counting_) {
                context->End(statistics_.Get());
                statisticsPending_ = true;
                statisticsState_ = currentState;
            }
            if (!timing_) return;
            const Slot& slot = slots_[next_];
            context->End(slot.end.Get());
            context->End(slot.disjoint.Get());
            next_ = (next_ + 1) % slots_.size();
            ++pending_;
        }

        void Poll(ID3D11DeviceContext* context) {
            constexpr UINT NoFlush = D3D11_ASYNC_GETDATA_DONOTFLUSH;
            while (pending_) {
                const Slot& slot = slots_[oldest_];
                D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint{};
                UINT64 start = 0, map = 0, end = 0;
                if (context->GetData(slot.disjoint.Get(), &disjoint, sizeof(disjoint), NoFlush) != S_OK || context->GetData(slot.start.Get(), &start, sizeof(start), NoFlush) != S_OK || context->GetData(slot.map.Get(), &map, sizeof(map), NoFlush) != S_OK || context->GetData(slot.end.Get(), &end, sizeof(end), NoFlush) != S_OK) break;
                oldest_ = (oldest_ + 1) % slots_.size();
                --pending_;
                Block& block = Blocks()[slot.state];
                if (disjoint.Disjoint || !disjoint.Frequency) {
                    ++block.counts.gpuDisjoint;
                    continue;
                }
                const double msPerTick = 1000.0 / static_cast<double>(disjoint.Frequency);
                block.gpu.Add(static_cast<float>(static_cast<double>(end - start) * msPerTick));
                block.gpuMap.Add(static_cast<float>(static_cast<double>(map - start) * msPerTick));
            }
            if (!statisticsPending_) return;
            D3D11_QUERY_DATA_PIPELINE_STATISTICS statistics{};
            if (context->GetData(statistics_.Get(), &statistics, sizeof(statistics), NoFlush) != S_OK) return;
            statisticsPending_ = false;
            Counters& counts = Blocks()[statisticsState_].counts;
            counts.statTriangles = statistics.IAPrimitives;
            counts.statClipped = statistics.CPrimitives;
            counts.statVertices = statistics.VSInvocations;
            counts.statPixels = statistics.PSInvocations;
        }

    private:
        struct Slot {
            Microsoft::WRL::ComPtr<ID3D11Query> disjoint, start, map, end;
            State state = MenuClosed;
        };

        void Create(ID3D11Device* device) {
            created_ = true;
            D3D11_QUERY_DESC timestamp{D3D11_QUERY_TIMESTAMP, 0}, disjoint{D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, statistics{D3D11_QUERY_PIPELINE_STATISTICS, 0};
            for (Slot& slot : slots_) {
                if (FAILED(device->CreateQuery(&disjoint, &slot.disjoint)) || FAILED(device->CreateQuery(&timestamp, &slot.start)) || FAILED(device->CreateQuery(&timestamp, &slot.map)) || FAILED(device->CreateQuery(&timestamp, &slot.end))) slot.disjoint.Reset();
            }
            device->CreateQuery(&statistics, &statistics_);
        }

        std::array<Slot, 8> slots_;
        Microsoft::WRL::ComPtr<ID3D11Query> statistics_;
        std::size_t next_ = 0, oldest_ = 0, pending_ = 0;
        unsigned redraws_ = 0;
        State statisticsState_ = MenuClosed;
        bool created_ = false, timing_ = false, counting_ = false, statisticsPending_ = false;
    };
#endif
} // namespace MatchLedger::FightProbe
