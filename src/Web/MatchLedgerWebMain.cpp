// Match Ledger in the browser: the in-game page on the whole canvas, reading the game's files from the folder the
// page picked (mounted at /game) and keeping matches and settings in the page's storage (/cache). That storage is
// never read on the browser's main thread: Firefox reads it through the main thread, which deadlocks while the main
// thread waits for the read.

#include <emscripten/emscripten.h>
#include <emscripten/html5.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cfloat>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <span>
#include <utility>
#include <vector>

#include "Audio/MatchLedgerSoundPlayer.h"
#include "FightView/MatchLedgerFightView.h"
#include "Model/MatchLedgerModel.h"
#include "Storage/MatchLedgerLiveMatch.h"
#include "Storage/MatchLedgerStorage.h"
#include "Storage/MatchLedgerStreamFile.h"
#include "Support/MatchLedgerFileUtil.h"
#include "Ui/MatchLedgerUi.h"
#include "Web/MatchLedgerPictureSize.h"
#include "ext/imgui/imgui.h"
#include "ext/json.hpp"
#include "src/Game/UpkTool.h"
#include "src/Game/upk/web/GameFolder.h"
#include "src/Overlay/OverlayMenuTheme.h"
#include "src/Settings/Settings.h"
#include "src/State/OverlayState.h"
#include "src/Web/WebHost.h"
#include "src/Web/WebStorage.h"

namespace MatchLedger {
    void RegisterSettings();
}

namespace {
    using Json = nlohmann::json;

    enum class Start {
        Mounting,
        Mounted,
        Ready,
        NoGameFolder
    };

    struct Imported {
        std::filesystem::path path;
        std::shared_ptr<MatchLedger::Snapshot> summary;
        std::string problem;
        // The storage refused it, which the page answers by making room and sending it again.
        bool unsaved = false;
    };

    std::atomic<Start> start{Start::Mounting};

    std::mutex importsLock;
    std::vector<Imported> imported;

    // The page queues each match it downloaded or was dropped (index.html): the match's file, after an empty part, or
    // the save and recording an older build kept it as.
    EM_JS(double, PageMatchSize, (int part), {
        const next = Module.matchImports && Module.matchImports[0];
        return next ? next[part].length : -1;
    });

    EM_JS(void, TakePageMatch, (char* save, char* recording), {
        const next = Module.matchImports.shift();
        HEAPU8.set(next[0], save);
        HEAPU8.set(next[1], recording);
    });

    EM_JS(void, TellPage, (const char* problem, int unsaved), {
        if (Module.onMatchImported) Module.onMatchImported(problem ? UTF8ToString(problem) : null, unsaved != 0);
    });

    std::string LocalTime(std::time_t time) {
        std::tm local{};
        localtime_r(&time, &local);
        char stamp[32]{};
        std::strftime(stamp, sizeof(stamp), "%Y-%m-%d_%H-%M-%S", &local);
        return stamp;
    }

    // As the report site names a match it hands out: the local time it arrived, then its session, so History lists
    // the newest first and two copies of one match never share a name.
    std::string ImportName(double session) {
        return LocalTime(std::time(nullptr)) + "_" + std::to_string(session > 0.0 ? static_cast<std::uint64_t>(session) : 0);
    }

    // The page brings a match along each time it is opened, so a saved one is of no use after its visit. Those of the
    // last day stay, as another page may be showing one.
    void DropPastVisits() {
        constexpr std::time_t Day = 24 * 60 * 60;
        const std::string dayAgo = LocalTime(std::time(nullptr) - Day);
        std::vector<std::filesystem::path> past;
        std::error_code ignored;
        for (const auto& entry : std::filesystem::directory_iterator(MatchLedger::Storage::Directory(), ignored))
            if (entry.path().filename().string() < dayAgo) past.push_back(entry.path());
        for (const auto& match : past)
            std::filesystem::remove(match, ignored);
        // Where older builds kept what loads had worked out.
        std::filesystem::remove_all("/cache/match-ledger/tool-cache", ignored);
    }

    void MountFolders() {
        Web::MountPageStorage("/cache");
        const int gameFiles = game_folder_mount("/game");
        LoadSettings();
        start.store(gameFiles > 0 ? Start::Mounted : Start::NoGameFolder, std::memory_order_release);
        DropPastVisits();
    }

    // Reads a match just saved back, as History lists it.
    Imported Opened(const std::filesystem::path& path) {
        Imported result;
        auto summary = std::make_shared<MatchLedger::Snapshot>();
        if (!MatchLedger::Storage::Load(path, *summary, MatchLedger::Storage::Contents::Summary)) {
            result.problem = "The match could not be opened.";
        } else {
            result.path = path;
            result.summary = std::move(summary);
        }
        return result;
    }

    Imported Unsaved() {
        Imported result;
        result.problem = "The match could not be saved in this browser's storage.";
        result.unsaved = true;
        return result;
    }

    // A match whose stats are in the same file.
    Imported SavedAlone(const std::string& file) {
        MatchLedger::StreamFile::FileHeader header{};
        if (file.size() < sizeof(header)) {
            Imported result;
            result.problem = "That file is not a Match Ledger match.";
            return result;
        }
        std::memcpy(&header, file.data(), sizeof(header));

        const auto path = MatchLedger::Storage::Directory() / (ImportName(static_cast<double>(header.session)) + ".wls");
        if (!MatchLedger::FileUtil::WriteAtomically(path, file)) return Unsaved();
        Imported result = Opened(path);
        std::error_code ignored;
        if (!result.summary) std::filesystem::remove(path, ignored);
        return result;
    }

    Imported Saved(const std::string& save, const std::string& recording) {
        if (save.empty()) return SavedAlone(recording);

        Imported result;
        Json root = Json::parse(save, nullptr, false);
        if (!root.is_object() || !root.contains("streams")) {
            result.problem = "That file is not a Match Ledger match.";
        } else {
            const std::string name = ImportName(root.value("session", 0.0));
            root["streams"] = name + ".wls";
            const auto folder = MatchLedger::Storage::Directory();
            const auto path = folder / (name + ".json");
            if (!MatchLedger::FileUtil::WriteAtomically(folder / (name + ".wls"), recording) || !MatchLedger::FileUtil::WriteAtomically(path, root.dump())) {
                std::error_code ignored;
                std::filesystem::remove(folder / (name + ".wls"), ignored);
                return Unsaved();
            }
            result = Opened(path);
        }
        return result;
    }

    void SaveImport(const std::string& save, const std::string& recording) {
        Imported result;
        // The file is whatever was dropped or linked: a session that isn't a number or text that isn't UTF-8 throws,
        // and nothing above this thread catches.
        try {
            result = Saved(save, recording);
        } catch (...) {
            result = {};
            result.problem = "That file is not a Match Ledger match.";
        }
        std::scoped_lock hold(importsLock);
        imported.push_back(std::move(result));
    }

    // Saving and reading back run on a worker, which also keeps the writes' flushes out of the frames.
    void TakePageMatches() {
        if (const double saveSize = PageMatchSize(0); saveSize >= 0) {
            std::string save(static_cast<std::size_t>(saveSize), '\0');
            std::string recording(static_cast<std::size_t>(PageMatchSize(1)), '\0');
            TakePageMatch(save.data(), recording.data());
            std::thread([save = std::move(save), recording = std::move(recording)] { SaveImport(save, recording); }).detach();
        }

        std::vector<Imported> done;
        {
            std::scoped_lock hold(importsLock);
            done.swap(imported);
        }
        for (auto& match : done) {
            if (!match.summary) {
                TellPage(match.problem.c_str(), match.unsaved);
                continue;
            }
            MatchLedger::Ui::OpenSavedMatch(match.path, std::move(match.summary));
            TellPage(nullptr, 0);
        }
    }

    // A match followed from a live stream (the page's `?live=`): the page long-polls the server and queues what it
    // releases, and a worker of its own builds the match from those bytes, so the frames never parse them.
    class Following {
    public:
        static Following& Instance() {
            static Following& following = *new Following;
            return following;
        }

        void Add(std::vector<std::byte> bytes) {
            {
                std::scoped_lock hold(lock_);
                queue_.push_back(std::move(bytes));
                if (!started_) {
                    started_ = true;
                    std::thread([this] { Run(); }).detach();
                }
            }
            wake_.notify_one();
        }

        std::shared_ptr<const MatchLedger::Snapshot> TakeNewest() {
            std::scoped_lock hold(lock_);
            return std::exchange(newest_, nullptr);
        }

    private:
        // The stream is a stranger's data, and a throw from reading it would end the page's viewer.
        void Run() {
            try {
                Follow();
            } catch (...) {
                std::printf("The live stream's recording could not be read\n");
            }
        }

        void Follow() {
            MatchLedger::LiveMatch::Match match;
            while (true) {
                std::vector<std::vector<std::byte>> taken;
                {
                    std::unique_lock hold(lock_);
                    wake_.wait(hold, [this] { return !queue_.empty(); });
                    taken.swap(queue_);
                }
                for (const auto& bytes : taken) {
                    if (match.Add(bytes)) continue;
                    std::printf("The live stream's recording could not be read\n");
                    return;
                }
                if (auto snapshot = match.Take()) {
                    std::scoped_lock hold(lock_);
                    newest_ = std::move(snapshot);
                }
            }
        }

        std::mutex lock_;
        std::condition_variable wake_;
        std::vector<std::vector<std::byte>> queue_;
        std::shared_ptr<const MatchLedger::Snapshot> newest_;
        bool started_ = false;
    };

    EM_JS(int, FollowsLive, (), { return Module.liveBytes ? 1 : 0; });

    EM_JS(double, LiveBytesSize, (), {
        const next = Module.liveBytes && Module.liveBytes[0];
        return next ? next.length : -1;
    });

    EM_JS(void, TakeLiveBytes, (char* into), { HEAPU8.set(Module.liveBytes.shift(), into); });

    void FollowLiveMatch() {
        for (double size = LiveBytesSize(); size >= 0; size = LiveBytesSize()) {
            std::vector<std::byte> bytes(static_cast<std::size_t>(size));
            TakeLiveBytes(reinterpret_cast<char*>(bytes.data()));
            Following::Instance().Add(std::move(bytes));
        }
        static bool opened = false;
        if (auto newest = Following::Instance().TakeNewest()) MatchLedger::Ui::ShowFollowed(std::move(newest), !std::exchange(opened, true));
    }

    // Settings are saved as the in-game menu saves them on closing: here when the page is hidden or left, which
    // stops its frames, so the worker reads them unchanged.
    bool SaveWhenHidden(int, const EmscriptenVisibilityChangeEvent* event, void*) {
        if (event->hidden && start.load(std::memory_order_acquire) == Start::Ready) std::thread(SaveSettings).detach();
        return false;
    }

    // The player to watch, from the page's `?watch=<player id>`; 0 for the recorder.
    EM_JS(int, WatchedPlayer, (), {
        const watch = Number(new URLSearchParams(location.search).get('watch'));
        return Number.isInteger(watch) && watch > 0 && watch < 2147483648 ? watch : 0;
    });

    // Lines in the middle of an empty page, the first one strong.
    void Message(const char* title, const char* text) {
        const ImGuiViewport* viewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(viewport->Pos);
        ImGui::SetNextWindowSize(viewport->Size);
        constexpr ImGuiWindowFlags Flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus;
        if (ImGui::Begin("##WolperMessage", nullptr, Flags)) {
            ImFont* strong = OverlayMenuTheme::StrongFont();
            const float size = ImGui::GetFontSize();
            const ImVec2 middle(viewport->Size.x * 0.5f, viewport->Size.y * 0.5f);
            auto* draw = ImGui::GetWindowDrawList();
            const ImVec2 titleSize = strong->CalcTextSizeA(size, FLT_MAX, 0.0f, title);
            draw->AddText(strong, size, {middle.x - titleSize.x * 0.5f, middle.y - size}, OverlayMenuTheme::Palette::Text, title);
            if (text) {
                const ImVec2 textSize = ImGui::CalcTextSize(text);
                draw->AddText({middle.x - textSize.x * 0.5f, middle.y + size * 0.4f}, OverlayMenuTheme::Palette::TextMuted, text);
            }
        }
        ImGui::End();
    }

    EM_JS(void, TellLoadState, (const char* state), {
        if (Module.onLoadState) Module.onLoadState(UTF8ToString(state));
    });

    // How long the first picture and the whole load took, for the page's console, and each to the page as it comes.
    // Returns whether everything has loaded.
    bool NoteLoadTimes() {
        static const double openedAt = emscripten_get_now();
        static bool shown = false;
        static bool loaded = false;
        const double seconds = (emscripten_get_now() - openedAt) / 1000.0;
        if (!shown && MatchLedger::Ui::PlayerPictureShows()) {
            shown = true;
            std::printf("Replay showing after %.1f s\n", seconds);
            TellLoadState("shown");
        }
        if (!loaded && MatchLedger::Ui::PlayerFullyLoaded()) {
            loaded = true;
            std::printf("Replay fully loaded after %.1f s\n", seconds);
            TellLoadState("loaded");
        }
        return loaded;
    }

    void ShowPage() {
        if (start.load(std::memory_order_acquire) == Start::Mounted) {
            overlayState.menuOpen.store(true, std::memory_order_release);
            start.store(Start::Ready, std::memory_order_release);
        }
        if (start.load(std::memory_order_acquire) == Start::NoGameFolder) {
            Message("Your Paladins folder could not be read", "Reload the page and choose the folder Paladins is installed in, the one holding ChaosGame and Binaries.");
            return;
        }
        if (start.load(std::memory_order_acquire) != Start::Ready) {
            Message("Opening your Paladins folder", nullptr);
            return;
        }
        TakePageMatches();
        static const bool live = FollowsLive() != 0;
        if (live) FollowLiveMatch();
        static const int watch = WatchedPlayer();
        if (!MatchLedger::Ui::RenderPlayer(watch)) {
            if (live)
                Message("Waiting for the match", "It shows here once the stream's delay lets the first of it through.");
            else
                Message("Drop a match here", "Its .wls file, or a replay.zip.");
        } else if (NoteLoadTimes()) {
            MatchLedger::Web::FollowFrameRate(ImGui::GetIO().DeltaTime);
        }
        // As at the game's present: the 3D view draws into its own picture, so its per-frame work needs nothing
        // from the canvas.
        MatchLedger::FightView::OnPresent();
        MatchLedger::SoundPlayer::OnPresent();
    }
} // namespace

int main() {
    MatchLedger::RegisterSettings();
    InitializeSettings(true);
    emscripten_set_visibilitychange_callback(nullptr, false, SaveWhenHidden);

    Web::Callbacks callbacks;
    callbacks.ready = [](WGPUDevice) {
        UpkTool::StartWebReader();
        std::thread(MountFolders).detach();
    };
    callbacks.build = ShowPage;
    Web::Run(std::move(callbacks));
    return 0;
}
