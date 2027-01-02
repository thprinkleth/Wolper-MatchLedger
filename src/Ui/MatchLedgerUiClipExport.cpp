#include "Ui/MatchLedgerUiClipExport.h"

#include <windows.h>
#include <d3d11.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "Assets/MatchLedgerChampionAssets.h"
#include "Assets/MatchLedgerGameFiles.h"
#include "Audio/MatchLedgerSoundPlayer.h"
#include "FightView/MatchLedgerD3D11Util.h"
#include "FightView/MatchLedgerKillcamLayer.h"
#include "Product/MatchLedgerQuality.h"
#include "Product/MatchLedgerRuntime.h"
#include "Support/MatchLedgerDesktopNotice.h"
#include "Support/MatchLedgerVideoFile.h"
#include "Support/MatchLedgerVideoFrames.h"
#include "Ui/MatchLedgerUiReplayHud.h"
#include "src/Hooks/HookRuntime.h"
#include "src/Overlay/SetupSheet.h"
#include "src/Overlay/UiFeedback.h"
#include "src/Runtime/ProductExtension.h"
#include "src/State/OverlayState.h"

namespace MatchLedger::Ui::Detail::ClipExport {

    namespace {
        using D3D11Util::ComPtr;
        using Clock = std::chrono::steady_clock;

        constexpr double ShortestSeconds = 1;
        // The least of the match the range bar zooms in to, in seconds.
        constexpr double ShortestSeen = 3;
        constexpr double MebiByte = 1024.0 * 1024.0;

        enum class Stage {
            Idle,
            Choosing,
            // The sheet asks what a play is saved as.
            Asking,
            // A play's intro and camera moves are made ready, which says how long it is.
            Staging,
            // The map and everything the clip shows are read before its first picture is kept.
            Preparing,
            Drawing,
            Finishing,
            Done,
            Failed,
            Cancelled
        };

        enum class Grab {
            None,
            Start,
            End,
            Both,
            // Beside the clip: the match itself, moved along under the bar.
            View
        };

        using MatchKey = std::tuple<std::int64_t, std::uint64_t, std::uint32_t>;

        MatchKey KeyOf(const Snapshot& s) {
            return {s.finishedAt, s.session, s.matchId};
        }

        // Where a picture's sound is heard from, through whose ears and how loud.
        struct Ears {
            SoundPlayer::Listener listener;
            SoundPlayer::Hearing hearing;
            float level = 1;
        };

        struct Clip {
            Stage stage = Stage::Idle;
            bool sheetOpen = false;
            // The last of the interface's frames that had the sheet on it.
            int sheetFrame = -1;
            std::shared_ptr<const Snapshot> match;
            Fight fight;
            std::vector<FightEvent> events;
            double from = 0;
            double to = 0;
            int watching = 0;
            FightView::Camera camera;
            FightPicture picture;
            BarFades fades;
            // A play from its page, in place of a stretch with one view, and what that page calls it.
            std::unique_ptr<PlayShow> play;
            std::string playTitle;

            // The menu's range bar: the section of the match it shows, the one it glides to, and what is dragged, held this
            // many seconds from where it was taken.
            double seenFrom = 0;
            double seenTo = 0;
            double goalFrom = 0;
            double goalTo = 0;
            Grab grab = Grab::None;
            double heldAside = 0;
            bool openedFullscreen = false;

            int width = 0;
            int height = 0;
            int framesPerSecond = 0;
            std::uint32_t bitsPerSecond = 0;
            std::uint32_t soundBitsPerSecond = 0;
            bool hud = true;
            int frames = 0;
            // The picture to draw next. It moves on once the one before is on its way to the file.
            int next = 0;
            // Pictures drawn in each of the game's frames, as many as its frame time leaves room for.
            int atOnce = 1;
            std::unique_ptr<VideoFile::Writer> writer;
            // One for each picture, set before the picture goes to the writer, whose thread reads it only then.
            std::shared_ptr<std::vector<Ears>> ears;
            std::filesystem::path file;
            std::uintmax_t bytes = 0;
            std::string error;
            int sample = 0;
            int sampleDraws = 0;
            Clock::time_point settledAt;
            Clock::time_point heldSince;
            bool holding = false;
            bool holdSpent = false;
            bool finishAsked = false;
            bool paused = false;
            const char* loading = "";
            // The 3D view is drawn once a frame: the first frame after the one the page last drew it in.
            int viewFrom = 0;
        };

        // What the draw callbacks use, kept apart from the clip so that a clip cancelled in the frame that drew it leaves
        // them something to work on.
        struct Gpu {
            struct Issued {
                int number = 0;
                int place = 0;
            };

            ComPtr<IDXGIAdapter> adapter;
            ComPtr<ID3D11DeviceContext> context;
            ComPtr<ID3D11Buffer> projection;
            std::unique_ptr<VideoFile::Frames> frames;
            // The pictures built into this frame of the interface. A callback is given its picture's index.
            std::vector<Issued> issued;
            // From the middle of a play, for its sheet once it is saved: the play's own end is black.
            ID3D11ShaderResourceView* middle = nullptr;
            int width = 0;
            int height = 0;
        };

        struct Suggestion {
            MatchKey match{};
            double from = 0;
            double to = -1;
            // Whose eyes were left as it ran out, and where the free camera stood then.
            int watching = 0;
            FightView::Camera camera;
        };

        // What became of a clip whose sheet the player didn't have open, shown over the game for a while.
        struct Notice {
            std::string title;
            std::string text;
            // Empty when nothing was saved.
            std::filesystem::path file;
            float shown = 0;
        };

        Clip clip;
        Gpu gpu;
        Suggestion suggested;
        std::optional<Notice> notice;

        bool Rendering() {
            return clip.stage == Stage::Staging || clip.stage == Stage::Preparing || clip.stage == Stage::Drawing;
        }

        double Seconds() {
            return clip.play ? clip.play->Seconds() : clip.to - clip.from;
        }

        bool MatchBeingPlayed(const Snapshot& live) {
            return live.active && !live.practice;
        }

        // A match being played, and its killcam and plays, have the 3D view and the graphics card's time.
        bool ViewTaken() {
            const auto live = Runtime::Read();
            return live && (MatchBeingPlayed(*live) || KillcamShows(*live) || PotgShows(*live));
        }

        // ShowFightPicture draws the page's picture: this one stands in for it meanwhile.
        class InPlaceOfPagePicture {
        public:
            explicit InPlaceOfPagePicture(FightPicture& picture) : picture_(picture) {
                std::swap(fightPicture, picture_);
            }

            ~InPlaceOfPagePicture() {
                std::swap(fightPicture, picture_);
            }

            InPlaceOfPagePicture(const InPlaceOfPagePicture&) = delete;
            InPlaceOfPagePicture& operator=(const InPlaceOfPagePicture&) = delete;

        private:
            FightPicture& picture_;
        };

        std::string Tenths(double seconds) {
            char buffer[32];
            std::snprintf(buffer, sizeof(buffer), "%.1f", seconds);
            return buffer;
        }

        // A clip this long is told in minutes, to whole seconds.
        constexpr double ToldInMinutes = 100;

        std::string LengthText(double seconds) {
            return seconds < ToldInMinutes ? Tenths(seconds) + " seconds" : Duration(seconds) + " minutes";
        }

        std::string Moment(double seconds) {
            const int tenths = static_cast<int>(std::lround((std::max)(0.0, seconds) * 10));
            char buffer[32];
            std::snprintf(buffer, sizeof(buffer), "%d:%02d.%d", tenths / 600, tenths / 10 % 60, tenths % 10);
            return buffer;
        }

        std::string SizeText(double bytes) {
            const double size = bytes / MebiByte;
            char buffer[32];
            if (size < 1000)
                std::snprintf(buffer, sizeof(buffer), size < 10 ? "%.1f MiB" : "%.0f MiB", size);
            else
                std::snprintf(buffer, sizeof(buffer), "%.1f GiB", size / 1024);
            return buffer;
        }

        // As ClipSettings names them.
        constexpr std::array<int, 4> Heights{720, 1080, 1440, 2160};
        constexpr std::array<int, 3> Rates{30, 60, 120};
        // In MiB: what Discord takes from anyone, from Nitro Basic and from Nitro.
        constexpr std::array<int, 4> Limits{0, 10, 50, 500};

        // H.264 has no level for the largest picture at the fastest rate.
        int RateOf(const ClipSettings& settings) {
            constexpr int LargestSize = 3;
            constexpr int FastestAtLargest = 1;
            return settings.size == LargestSize ? (std::min)(settings.rate, FastestAtLargest) : settings.rate;
        }

        struct Saved {
            int height = 0;
            int framesPerSecond = 0;
            std::uint32_t bitsPerSecond = 0;
            std::uint32_t soundBitsPerSecond = 0;
            // Smaller or slower than chosen, to keep under the limit.
            bool reduced = false;

            constexpr int Width() const {
                return (height * 16 / 9 + 1) / 2 * 2;
            }

            constexpr double PixelsPerSecond() const {
                return static_cast<double>(Width()) * height * framesPerSecond;
            }
        };

        // Twenty megabits a second for 1080p at 60, which leaves a fast fight clean. Twice the pictures or pixels need
        // less than twice as many.
        std::uint32_t CleanBits(int height, int framesPerSecond) {
            constexpr double Usual = 20'000'000;
            return static_cast<std::uint32_t>(Usual * std::pow(height / 1080.0, 1.7) * std::pow(framesPerSecond / 60.0, 0.7));
        }

        // Under a limit the picture needs the bits more.
        std::uint32_t SoundBits(int limit) {
            return limit ? 96'000 : 192'000;
        }

        // An encoder keeps to its rate only over a while. Measured, a file has the bits of up to this many seconds.
        double SecondsOfBits(double seconds) {
            return seconds + (std::min)(seconds / 8, 0.75);
        }

        // The bits a second that a limit leaves the picture of a clip this long.
        double PictureBits(int limit, double seconds) {
            constexpr double ShareOfLimit = 0.93;
            return Limits[static_cast<std::size_t>(limit)] * MebiByte * 8 * ShareOfLimit / SecondsOfBits(seconds) - SoundBits(limit);
        }

        // Whether a clip this long stays below it at the smallest size and rate a limit reduces it to.
        bool Fits(int limit, double seconds) {
            constexpr double LeastBitsPerPixel = 0.03;
            constexpr Saved Smallest{360, 30};
            return !limit || PictureBits(limit, seconds) >= Smallest.PixelsPerSecond() * LeastBitsPerPixel;
        }

        // The chosen limit, or for a clip too long for it the next one that isn't too small.
        int LimitOf(const ClipSettings& settings, double seconds) {
            int limit = settings.limit;
            while (!Fits(limit, seconds))
                limit = (limit + 1) % static_cast<int>(Limits.size());
            return limit;
        }

        // What the settings make of a clip this long. An encoder spends some bits on every pixel however coarse the picture,
        // two to three hundredths in a fast fight, and overruns the rate it is given where that is less. So a limit first
        // lowers the bits, and then the size and rate, before the picture breaks up and the file outgrows it.
        Saved SavedAs(const ClipSettings& settings, double seconds) {
            constexpr double FairBitsPerPixel = 0.035;
            const int height = Heights[static_cast<std::size_t>(settings.size)];
            const int rate = Rates[static_cast<std::size_t>(RateOf(settings))];
            const int limit = LimitOf(settings, seconds);
            Saved saved{height, rate, CleanBits(height, rate), SoundBits(limit)};
            if (!limit) return saved;

            const double allowed = PictureBits(limit, seconds);
            const auto fair = [allowed](const Saved& each) { return allowed >= (std::min)(static_cast<double>(each.bitsPerSecond), each.PixelsPerSecond() * FairBitsPerPixel); };
            const auto reduceTo = [&](int smaller, int slower) {
                if (!fair(saved)) saved = {(std::min)(height, smaller), (std::min)(rate, slower), CleanBits((std::min)(height, smaller), (std::min)(rate, slower)), SoundBits(limit), true};
            };
            for (const int smaller : {2160, 1440, 1080, 720})
                reduceTo(smaller, 60);
            for (const int smaller : {720, 480, 360})
                reduceTo(smaller, 30);
            saved.bitsPerSecond = static_cast<std::uint32_t>((std::min)(static_cast<double>(saved.bitsPerSecond), allowed));
            return saved;
        }

        // The most it comes to: a quiet picture has too little in it to use all its bits.
        double MostBytes(const Saved& saved, double seconds) {
            return (saved.bitsPerSecond + saved.soundBitsPerSecond) / 8.0 * SecondsOfBits(seconds);
        }

        std::string FileStem(const Snapshot& s) {
            const Player* seen = clip.watching ? PlayerById(s, clip.watching) : LocalPlayer(s);
            std::time_t day = s.finishedAt > 0 ? static_cast<std::time_t>(s.finishedAt) : std::time(nullptr);
            std::tm local{};
            char date[16] = "";
            if (localtime_s(&local, &day) == 0) std::strftime(date, sizeof(date), "%Y-%m-%d", &local);
            const int second = static_cast<int>(clip.from);
            char at[24];
            std::snprintf(at, sizeof(at), "%dm%02ds", second / 60, second % 60);
            std::string stem = MapName(s);
            if (seen && !seen->champion.empty()) stem += " - " + seen->champion;
            if (clip.play) stem += " - " + clip.playTitle;
            if (*date) stem += std::string(" - ") + date;
            stem += std::string(" - ") + at;
            std::erase_if(stem, [](unsigned char letter) { return letter < 0x20 || std::strchr("<>:\"/\\|?*", letter); });
            return stem;
        }

        // What a game that was closed mid-export left. Windows refuses to delete one still being written.
        void RemoveUnfinished(const std::filesystem::path& folder) {
            std::error_code failed;
            for (const auto& entry : std::filesystem::directory_iterator(folder, failed)) {
                if (entry.path().filename().native().find(L".mp4.tmp.") != std::wstring::npos) DeleteFileW(entry.path().c_str());
            }
        }

        // In the Videos folder, under a name no file there has yet. Empty when Windows has no such folder to give.
        std::filesystem::path NewFile(const Snapshot& s) {
            PWSTR videos = nullptr;
            std::filesystem::path folder;
            if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Videos, KF_FLAG_CREATE, nullptr, &videos))) folder = std::filesystem::path(videos) / L"Wolper";
            CoTaskMemFree(videos);
            std::error_code failed;
            if (folder.empty() || (std::filesystem::create_directories(folder, failed), failed)) return {};
            RemoveUnfinished(folder);

            const std::string stem = FileStem(s);
            const std::u8string name(stem.begin(), stem.end());
            for (int copy = 1; copy < 1000; ++copy) {
                std::filesystem::path file = folder / name;
                if (copy > 1) file += L" (" + std::to_wstring(copy) + L")";
                file += L".mp4";
                if (!std::filesystem::exists(file, failed)) return file;
            }
            return {};
        }

        void ReleaseGpu() {
            gpu = {};
        }

        bool MakeGpu(int width, int height) {
            ReleaseGpu();
            const ProductGraphicsDevice graphics = ProductExtension::GraphicsDevice();
            if (graphics.renderer != ProductRenderer::D3D11 || !graphics.device) return false;
            ComPtr<ID3D11Device> device;
            if (FAILED(graphics.device->QueryInterface(IID_PPV_ARGS(&device)))) return false;
            device->GetImmediateContext(&gpu.context);
            if (ComPtr<IDXGIDevice> made; SUCCEEDED(device.As(&made))) made->GetAdapter(&gpu.adapter);
            gpu.frames = VideoFile::Frames::Make(device.Get(), width, height);
            if (!gpu.frames) return false;

            // The interface's own projection, over the clip's size in the interface's units instead of the screen's.
            const ImVec2 scale = ImGui::GetIO().DisplayFramebufferScale;
            const float right = static_cast<float>(width) / scale.x;
            const float bottom = static_cast<float>(height) / scale.y;
            const float projection[4][4] = {
                {2.0f / right, 0.0f, 0.0f, 0.0f},
                {0.0f, -2.0f / bottom, 0.0f, 0.0f},
                {0.0f, 0.0f, 0.5f, 0.0f},
                {-1.0f, 1.0f, 0.5f, 1.0f},
            };
            gpu.projection = D3D11Util::CreateConstantBuffer(device.Get(), sizeof(projection), projection, false);
            gpu.width = width;
            gpu.height = height;
            return gpu.projection != nullptr;
        }

        // Called by the interface's renderer as it reaches the clip's picture among everything drawn this frame.
        const Gpu::Issued* IssuedFor(const ImDrawCmd* command) {
            const auto index = reinterpret_cast<std::uintptr_t>(command->UserCallbackData);
            return gpu.frames && index < gpu.issued.size() ? &gpu.issued[index] : nullptr;
        }

        void BeginTarget(const ImDrawList*, const ImDrawCmd* command) {
            if (!IssuedFor(command)) return;
            gpu.frames->Bind();
            const D3D11_VIEWPORT viewport{0, 0, static_cast<float>(gpu.width), static_cast<float>(gpu.height), 0, 1};
            gpu.context->RSSetViewports(1, &viewport);
            gpu.context->VSSetConstantBuffers(0, 1, gpu.projection.GetAddressOf());
        }

        void EndTarget(const ImDrawList*, const ImDrawCmd* command) {
            const Gpu::Issued* const issued = IssuedFor(command);
            if (!issued) return;
            gpu.frames->Keep(issued->place, issued->number);
            // After the two that each picture of a frame may hold.
            if (clip.play && issued->number == clip.frames / 2) gpu.middle = gpu.frames->Hold(gpu.frames->MostAtOnce() * 2, gpu.frames->Newest());
            // Only now: a frame the interface built but never drew leaves its pictures to be drawn again.
            clip.next = (std::max)(clip.next, issued->number + 1);
        }

        bool SheetInView() {
            return clip.sheetOpen && ImGui::GetFrameCount() - clip.sheetFrame <= 1;
        }

        // The player does something else in the game meanwhile, which has to run smoothly.
        bool InBackground() {
            return !SheetInView() && Runtime::GameWindowFocused();
        }

        const char* Title() {
            switch (clip.stage) {
                case Stage::Asking:
                    return clip.playTitle.c_str();
                case Stage::Done:
                    return "Clip saved";
                case Stage::Failed:
                    return "Clip not saved";
                default:
                    return "Exporting clip";
            }
        }

        void ShowInFolder(const std::filesystem::path& file) {
            const std::wstring select = L"/select,\"" + file.wstring() + L"\"";
            ShellExecuteW(nullptr, L"open", L"explorer.exe", select.c_str(), nullptr, SW_SHOWNORMAL);
        }

        // Tells a player who has done something else meanwhile what became of the clip.
        void Tell(const std::string& text, const std::filesystem::path& file) {
            if (!SheetInView()) notice = {Title(), text, file};
            if (Runtime::GameWindowFocused()) return;
            const auto wide = [](const std::string& narrow) { return std::filesystem::path(std::u8string(narrow.begin(), narrow.end())).wstring(); };
            DesktopNotice::Show(HookRuntime::window, wide(Title()), wide(text), [file] {
                if (!file.empty()) ShowInFolder(file);
            });
        }

        void Fail(std::string why) {
            const bool working = Working();
            clip.writer.reset();
            clip.error = std::move(why);
            clip.stage = Stage::Failed;
            if (working)
                Tell(clip.error, {});
            else
                clip.sheetOpen = true;
        }

        // Hands the pictures the graphics card has finished to the writer, oldest first.
        void HandOver() {
            while (!gpu.frames->Empty() && clip.writer->HasRoom()) {
                VideoFile::Picture picture;
                const auto answer = gpu.frames->TakeNext(picture);
                if (answer == VideoFile::Frames::Answer::Lost) Fail("The graphics card stopped answering.");
                if (answer != VideoFile::Frames::Answer::Taken) return;
                clip.writer->Add(std::move(picture));
            }
        }

        bool AssetsPending() {
            const auto backlog = GameFiles::ToolBacklog();
            const auto champions = ChampionAssets::Count();
            return backlog.finished != backlog.posted || champions.done != champions.asked;
        }

        // The clip's picture that many seconds into it.
        void TakeClipPicture(const Snapshot& s, double seconds, BarFades& fades) {
            if (clip.play)
                clip.picture = clip.play->Take(s, seconds, clip.camera.aspect, fades);
            else
                clip.picture = TakePicture(s, clip.fight, fades, clip.camera, clip.from + seconds, clip.watching, true);
            if (!clip.hud) clip.picture.camera.outlines = clip.picture.camera.rings = false;
        }

        // The picture as Replay's fullscreen view or the play of the game shows it, or without the game's interface.
        void PictureWithHud(const Snapshot& s, ImTextureID texture, ImTextureID models, ImVec2 rendered, ImVec2 at, ImVec2 size) {
            if (!clip.hud && !clip.play) {
                PlainPicture(texture, rendered, at, size, 0);
                return;
            }

            // What is sized by the interface's text keeps its share of the picture, whatever the picture's size.
            const float share = std::clamp(size.y / (std::max)(1.0f, ImGui::GetIO().DisplaySize.y), 0.15f, 4.0f);
            const ImRect area(at, {at.x + size.x, at.y + size.y});
            ImGui::PushFont(nullptr, ImGui::GetFontSize() * share);
            if (clip.play) {
                PlainPicture(texture, rendered, at, size, 0);
                clip.play->Draw(s, clip.picture, models, rendered, area, clip.hud);
            } else {
                // A foot, however thin, tells ShowFightPicture the top bar is up, so the damage numbers keep clear of it.
                constexpr float Foot = 1;
                const InPlaceOfPagePicture shown(clip.picture);
                ShowFightPicture(s, MarkedEvents(clip.fight, clip.events, fightPicture.clock), texture, rendered, at, size, 0, false, Foot);
                TopOver(s, fightPicture, area, false);
                KillFeedOver(s, fightPicture, area);
                EyeOverlays(fightPicture, at, size);
            }

            ImGui::PopFont();
        }

        ImVec2 ClipPixels() {
            return {static_cast<float>(clip.width), static_cast<float>(clip.height)};
        }

        // The view goes on drawing at its last size until the new size's targets are made.
        bool DrawnAtClipSize(ImTextureID picture) {
            auto* view = reinterpret_cast<ID3D11ShaderResourceView*>(picture);
            if (!view) return false;
            ComPtr<ID3D11Resource> resource;
            view->GetResource(&resource);
            ComPtr<ID3D11Texture2D> texture;
            if (!resource || FAILED(resource.As(&texture))) return false;
            D3D11_TEXTURE2D_DESC description{};
            texture->GetDesc(&description);
            return static_cast<int>(description.Width) == clip.width;
        }

        // Builds a picture of the clip into the interface's frame, between callbacks that point the renderer at the clip's
        // target for it.
        void Composite(const Snapshot& s, ID3D11ShaderResourceView* picture, ID3D11ShaderResourceView* models, const Gpu::Issued& issued) {
            const ImVec2 scale = ImGui::GetIO().DisplayFramebufferScale;
            const ImVec2 size(static_cast<float>(clip.width) / scale.x, static_cast<float>(clip.height) / scale.y);
            ImGui::SetNextWindowPos({0, 0});
            ImGui::SetNextWindowSize(size);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
            constexpr ImGuiWindowFlags Flags = (HudPanel & ~ImGuiWindowFlags_AlwaysAutoResize) | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoBringToFrontOnFocus;
            const std::string name = "##WolperLedgerClipFrame" + std::to_string(gpu.issued.size());
            if (ImGui::Begin(name.c_str(), nullptr, Flags)) {
                ImGuiWindow* window = ImGui::GetCurrentWindow();
                ImGui::BringWindowToDisplayBack(window);
                ImDrawList* draw = window->DrawList;
                // The clip may be larger than the screen, which a window is otherwise clipped to.
                const ImRect whole({0, 0}, size);
                window->ClipRect = whole;
                draw->PushClipRect(whole.Min, whole.Max, false);
                void* const index = reinterpret_cast<void*>(static_cast<std::uintptr_t>(gpu.issued.size()));
                gpu.issued.push_back(issued);
                draw->AddCallback(BeginTarget, index);
                draw->AddRectFilled(whole.Min, whole.Max, Palette::WindowBg | IM_COL32_A_MASK);
                PictureWithHud(s, D3D11Util::TextureIdOf(picture), models ? D3D11Util::TextureIdOf(models) : ImTextureID_Invalid, ClipPixels(), whole.Min, size);
                draw->AddCallback(EndTarget, index);
                draw->AddCallback(ImDrawCallback_ResetRenderState, nullptr);
                draw->PopClipRect();
            }

            ImGui::End();
            ImGui::PopStyleVar(3);
        }

        int SampleCount() {
            constexpr double Apart = 0.5;
            constexpr int Most = 120;
            return std::clamp(static_cast<int>(std::ceil(Seconds() / Apart)) + 1, 2, Most);
        }

        BarFades FreshFades() {
            BarFades fades;
            fades.atOnce = true;
            return fades;
        }

        bool ViewLoading(const FightView::Frame& frame) {
            return frame.status != FightView::Status::Ready || (frame.loadedOpacity > 0 && frame.loaded < 1);
        }

        // Whether the view's picture is the whole one, at the clip's size. The view may load again at any time, so a
        // picture is waited for; one that never comes ends the clip.
        bool PictureSettled(const FightView::Frame& frame, bool loading) {
            constexpr auto LongestLoad = std::chrono::seconds(120);
            constexpr auto LongestResize = std::chrono::seconds(5);
            if (frame.status == FightView::Status::Failed) {
                Fail(frame.error.empty() ? "The replay could not be drawn." : frame.error);
                return false;
            }

            const auto now = Clock::now();
            if (!loading && DrawnAtClipSize(frame.texture)) {
                clip.settledAt = now;
                return true;
            }

            if (now - clip.settledAt < (loading ? LongestLoad : LongestResize)) return false;
            if (loading) Fail("The replay took too long to load.");
            return !loading;
        }

        // Draws a moment of the clip for what it has to read. True once nothing it asked for still is.
        bool DrawAhead(const Snapshot& s, double seconds) {
            TakeClipPicture(s, seconds, clip.fades);
            KillcamLayer::Hide();
            const auto frame = DrawFightView(s, clip.picture, ClipPixels());
            clip.loading = frame.loading;
            PreloadMatch(s, clip.fight, FightView::EyeOf(clip.picture.camera), clip.picture.clock, true);
            return PictureSettled(frame, ViewLoading(frame) || AssetsPending());
        }

        // Draws the clip at moments along it, each until nothing it asked for is still being read, so that the clip's
        // own pictures find everything there. False while it waits for something.
        bool PrepareNext(const Snapshot& s) {
            constexpr int DrawsPerSample = 3;
            const int samples = SampleCount();
            if (!DrawAhead(s, Seconds() * clip.sample / (samples - 1))) {
                clip.sampleDraws = 0;
                return false;
            }

            if (++clip.sampleDraws < DrawsPerSample) return true;
            clip.sampleDraws = 0;
            if (++clip.sample < samples) return true;
            clip.fades = FreshFades();
            clip.stage = Stage::Drawing;
            return true;
        }

        void Prepare(const Snapshot& s) {
            const auto until = Clock::now() + std::chrono::milliseconds(InBackground() ? 8 : 30);
            while (PrepareNext(s) && clip.stage == Stage::Preparing && Clock::now() < until) {
            }
        }

        // Draws a picture of the clip and builds it into the interface's frame. False when it has to wait.
        bool DrawPicture(const Snapshot& s, int number) {
            // A read a picture sets off is waited for this long, then the clip goes on without it.
            constexpr auto LongestHold = std::chrono::seconds(3);
            const double step = 1.0 / clip.framesPerSecond;
            const auto now = Clock::now();
            BarFades fades = clip.fades;
            TakeClipPicture(s, number * step, fades);
            KillcamLayer::Hide();
            const auto frame = DrawFightView(s, clip.picture, ClipPixels());
            if (!PictureSettled(frame, ViewLoading(frame))) return false;

            if (!AssetsPending()) {
                clip.holding = clip.holdSpent = false;
            } else if (!clip.holdSpent) {
                if (!std::exchange(clip.holding, true)) clip.heldSince = now;
                if (now - clip.heldSince < LongestHold) return false;
                clip.holdSpent = true;
            }

            // The view draws the next picture into the same texture, before the interface has drawn from it. Its models apart are
            // held beside each picture, as the two textures needn't be alike.
            const int held = static_cast<int>(gpu.issued.size()) * 2;
            auto* const drawn = gpu.frames->Hold(held, reinterpret_cast<ID3D11ShaderResourceView*>(frame.texture));
            auto* const models = frame.models != ImTextureID_Invalid ? gpu.frames->Hold(held + 1, reinterpret_cast<ID3D11ShaderResourceView*>(frame.models)) : nullptr;
            const int place = drawn ? gpu.frames->Reserve(clip.writer->TakesTextures().value_or(false)) : -1;
            if (place < 0) {
                Fail("The graphics card has no room for the clip's picture.");
                return false;
            }

            clip.fades = std::move(fades);
            (*clip.ears)[static_cast<std::size_t>(number)] = {ListenerOf(clip.picture), EyesHearing(s, clip.picture), clip.play ? clip.play->SoundLevel() : 1};
            Composite(s, drawn, models, {number, place});
            return true;
        }

        // As many pictures as keep the interface at some twenty-five frames a second, or at fifty while the player does
        // something else in the game. A slow graphics card or a short stretch of heavy pictures is left with that too.
        void DrawPictures(const Snapshot& s) {
            const bool background = InBackground();
            const float slowFrame = background ? 0.026f : 0.055f;
            const float quickFrame = background ? 0.018f : 0.035f;
            if (clip.next >= clip.frames) {
                clip.stage = Stage::Finishing;
                return;
            }

            // The encoders are still being opened.
            if (!clip.writer->TakesTextures()) return;
            const float took = ImGui::GetIO().DeltaTime;
            if (took > slowFrame)
                clip.atOnce = (std::max)(1, clip.atOnce * 2 / 3);
            else if (took < quickFrame)
                clip.atOnce = (std::min)(gpu.frames->MostAtOnce(), clip.atOnce + 1);
            const int until = (std::min)(clip.frames, clip.next + clip.atOnce);
            for (int number = clip.next; number < until && !gpu.frames->Full(); ++number)
                if (!DrawPicture(s, number)) return;
        }

        void Finish() {
            if (!gpu.frames->Empty()) return;
            if (!std::exchange(clip.finishAsked, true)) clip.writer->Finish();
            if (clip.writer->CurrentState() != VideoFile::State::Done) return;

            std::error_code failed;
            clip.bytes = std::filesystem::file_size(clip.file, failed);
            clip.writer.reset();
            clip.stage = Stage::Done;
            UiFeedback::Play(UiFeedback::Sound::Confirm);
            // The rest goes with the next page drawn, which may be a while.
            if (!clip.sheetOpen) ReleaseGpu();
            Tell(LengthText(Seconds()) + ", " + SizeText(static_cast<double>(clip.bytes)) + ", in Videos\\Wolper", clip.file);
        }

        // Evenly from one picture's level to the next one's.
        void Fade(std::span<std::int16_t> samples, float from, float to) {
            if (from == 1 && to == 1) return;
            const auto frames = samples.size() / 2;
            for (std::size_t at = 0; at < samples.size(); ++at) {
                const float share = static_cast<float>(at / 2 + 1) / static_cast<float>(frames);
                samples[at] = static_cast<std::int16_t>(std::lround(static_cast<float>(samples[at]) * (from + (to - from) * share)));
            }
        }

        // None for a match recorded without its players' movements.
        VideoFile::OpenSound SoundOf(std::shared_ptr<const Snapshot> match, std::shared_ptr<const std::vector<Ears>> ears, double from, const SoundPlayer::Rendering::Opening& opening) {
            static_assert(VideoFile::SoundRate == SoundPlayer::Rendering::SampleRate);
            if (!match->streams) return {};
            return [match = std::move(match), ears = std::move(ears), from, opening]() -> VideoFile::NextSamples {
                const auto rendering = std::make_shared<SoundPlayer::Rendering>(*match->streams, EyesHearing(*match, {}).recorder, from, opening);
                return [match, ears, rendering, picture = std::size_t{0}, level = 1.0f](std::span<std::int16_t> samples) mutable {
                    const Ears& heard = (*ears)[picture++];
                    rendering->Next(heard.listener, heard.hearing, samples);
                    Fade(samples, level, heard.level);
                    level = heard.level;
                };
            };
        }

        // From the clip's first picture. With `onCard` the pictures stay on the graphics card where its encoders take them.
        bool StartWriting(bool onCard) {
            if (!MakeGpu(clip.width, clip.height)) {
                Fail("The graphics card has no room for the clip's picture.");
                return false;
            }

            clip.next = 0;
            clip.fades = FreshFades();
            clip.finishAsked = false;
            clip.ears = std::make_shared<std::vector<Ears>>(static_cast<std::size_t>(clip.frames));
            const auto opening = clip.play ? clip.play->Opening(*clip.match) : SoundPlayer::Rendering::Opening{};
            clip.writer = VideoFile::Writer::Start(clip.file, {clip.width, clip.height, clip.framesPerSecond, clip.bitsPerSecond, clip.soundBitsPerSecond}, SoundOf(clip.match, clip.ears, clip.from, opening), onCard ? gpu.adapter.Get() : nullptr);
            if (!clip.writer) Fail("The video file could not be started.");
            return clip.writer != nullptr;
        }

        // What the settings make of the clip at its length now.
        Saved TakeSettings() {
            const ClipSettings settings = ClipExportSettings();
            const Saved saved = SavedAs(settings, Seconds());
            clip.height = saved.height;
            clip.width = saved.Width();
            clip.framesPerSecond = saved.framesPerSecond;
            clip.bitsPerSecond = saved.bitsPerSecond;
            clip.soundBitsPerSecond = saved.soundBitsPerSecond;
            clip.hud = settings.hud;
            clip.camera.aspect = static_cast<float>(clip.width) / static_cast<float>(clip.height);
            return saved;
        }

        // Once its length is known.
        void StartFile() {
            const Saved saved = TakeSettings();
            clip.frames = (std::max)(1, static_cast<int>(std::lround(Seconds() * clip.framesPerSecond)));
            clip.file = NewFile(*clip.match);
            if (clip.file.empty()) {
                Fail("Windows has no Videos folder to save the clip in.");
                return;
            }

            std::error_code unknown;
            const auto space = std::filesystem::space(clip.file.parent_path(), unknown);
            const double needed = MostBytes(saved, Seconds());
            if (!unknown && static_cast<double>(space.available) < needed) {
                Fail("The drive of your Videos folder is too full. The clip needs up to " + SizeText(needed) + ".");
                return;
            }

            if (StartWriting(true)) clip.stage = Stage::Preparing;
        }

        void Start() {
            if (!clip.play) {
                clip.watching = fightWatching;
                clip.camera = fightCamera;
                clip.camera.fieldOfView = FreeFieldOfView();
            }

            clip.sheetOpen = true;
            fightPlaying = false;
            LeaveFullscreen();
            clip.settledAt = Clock::now();
            clip.viewFrom = ImGui::GetFrameCount() + 1;
            clip.grab = Grab::None;
            if (!clip.play) {
                StartFile();
                return;
            }

            TakeSettings();
            clip.stage = Stage::Staging;
        }

        void StagePlay(const Snapshot& s) {
            const bool settled = DrawAhead(s, 0);
            if (clip.stage == Stage::Staging && clip.play->Stage(s, !settled)) StartFile();
        }

        void WritingFailed() {
            // Encoders that take textures may still refuse the clip's. They have it from memory then, from its start.
            if (clip.writer->TakesTextures().value_or(false) && clip.next > 0) {
                if (StartWriting(false)) clip.stage = Stage::Drawing;
            } else {
                Fail("Windows could not write the video file.");
            }
        }

        void Reset() {
            clip = {};
            ReleaseGpu();
        }

        float Progress() {
            constexpr float PreparingShare = 0.1f;
            if (clip.stage == Stage::Done) return 1;
            if (clip.stage == Stage::Staging) return 0;
            if (clip.stage == Stage::Preparing) return PreparingShare * static_cast<float>(clip.sample) / static_cast<float>(SampleCount());
            const int written = clip.writer ? clip.writer->FramesWritten() : 0;
            return PreparingShare + (1 - PreparingShare) * static_cast<float>(written) / static_cast<float>((std::max)(1, clip.frames));
        }

        std::string StatusText() {
            if (clip.paused) return "Paused while you play";
            if (clip.stage == Stage::Staging || clip.stage == Stage::Preparing) return *clip.loading ? clip.loading : "Loading the replay";
            if (clip.stage == Stage::Finishing) return "Finishing the file";
            const double written = clip.writer ? static_cast<double>(clip.writer->FramesWritten()) / clip.framesPerSecond : 0;
            const double length = Seconds();
            return (length < ToldInMinutes ? Tenths(written) : Duration(written)) + " of " + LengthText(length);
        }

        void ProgressBar(ImVec2 at, float width) {
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            const float height = (std::max)(3.0f, std::round(ImGui::GetFontSize() * 0.32f));
            draw->AddRectFilled(at, {at.x + width, at.y + height}, UiColor::ScaleAlpha(Palette::Fill, alpha), height * 0.5f);
            const float done = width * std::clamp(Progress(), 0.0f, 1.0f);
            if (done >= height) draw->AddRectFilled(at, {at.x + done, at.y + height}, UiColor::ScaleAlpha(Palette::Accent, alpha), height * 0.5f);
        }

        // Glides the range bar to this much of the match, moved to where the match has it and some of the clip stays in it.
        void See(double from, double length) {
            constexpr double ClipShare = 0.08;
            const auto [matchFrom, matchTo] = FightWindow(clip.fight);
            length = std::clamp(length, (std::min)(ShortestSeen, matchTo - matchFrom), matchTo - matchFrom);
            const double kept = (std::min)(clip.to - clip.from, length * ClipShare);
            from = std::clamp(from, clip.from + kept - length, clip.to - kept);
            clip.goalFrom = std::clamp(from, matchFrom, matchTo - length);
            clip.goalTo = clip.goalFrom + length;
        }

        void SeeAtOnce(double from, double length) {
            See(from, length);
            clip.seenFrom = clip.goalFrom;
            clip.seenTo = clip.goalTo;
        }

        void GlideView() {
            constexpr float Speed = 18;
            constexpr double Settled = 0.001;
            const double step = ReduceMotion() ? 1 : UiColor::Clamp01(Speed * FrameDelta());
            clip.seenFrom += (clip.goalFrom - clip.seenFrom) * step;
            clip.seenTo += (clip.goalTo - clip.seenTo) * step;
            if (std::abs(clip.goalFrom - clip.seenFrom) + std::abs(clip.goalTo - clip.seenTo) > Settled * (clip.goalTo - clip.goalFrom)) return;
            clip.seenFrom = clip.goalFrom;
            clip.seenTo = clip.goalTo;
        }

        float RangeHeight() {
            return std::round(ImGui::GetFontSize() * 1.8f);
        }

        float TimesHeight() {
            return std::round(ImGui::GetFontSize() * 1.15f);
        }

        float RowGap() {
            return std::round(ImGui::GetFontSize() * 0.5f);
        }

        constexpr const char* WholeMatchLabel = "Whole match";

        // The menu's rows: the range bar nearest the timeline with a button after it, the times along it, then the settings.
        struct Rows {
            ImRect track;
            float rangeY = 0;
            float timesY = 0;
            float settingsY = 0;
        };

        Rows RowsOf(ImVec2 at, float width, TimelineSide timeline) {
            const float font = ImGui::GetFontSize(), inset = std::round(font * 0.3f), half = std::round(font * 0.5f);
            Rows rows;
            if (timeline == TimelineSide::Above) {
                rows.rangeY = at.y;
                rows.timesY = at.y + RangeHeight();
                rows.settingsY = rows.timesY + TimesHeight() + RowGap();
            } else {
                rows.settingsY = at.y;
                rows.timesY = at.y + ImGui::GetFrameHeight() + RowGap();
                rows.rangeY = rows.timesY + TimesHeight();
            }

            const float middle = std::round(rows.rangeY + RangeHeight() * 0.5f);
            const float right = at.x + width - UiWidgets::ButtonWidth(WholeMatchLabel) - ImGui::GetStyle().ItemSpacing.x - inset;
            rows.track = ImRect({at.x + inset, middle - half}, {(std::max)(at.x + inset + 1, right), middle + half});
            return rows;
        }

        void WholeMatchButton(const Rows& rows, float right) {
            const auto [matchFrom, matchTo] = FightWindow(clip.fight);
            const float height = ImGui::GetFrameHeight();
            ImGui::SetCursorScreenPos({right - UiWidgets::ButtonWidth(WholeMatchLabel), std::round(rows.track.GetCenter().y - height * 0.5f)});
            ImGui::BeginDisabled(clip.from <= matchFrom && clip.to >= matchTo);
            const bool pressed = UiWidgets::Button(WholeMatchLabel, {0, height});
            ImGui::EndDisabled();
            if (!pressed) return;
            clip.from = matchFrom;
            clip.to = matchTo;
            See(matchFrom, matchTo - matchFrom);
        }

        // Between the match's seconds and the range bar's pixels.
        class Scale {
        public:
            explicit Scale(const ImRect& track) : left_(track.Min.x), width_(track.GetWidth()) {}

            float Place(double time) const {
                return left_ + Pixels(time - clip.seenFrom);
            }

            float PlaceInside(double time) const {
                return Place(std::clamp(time, clip.seenFrom, clip.seenTo));
            }

            double TimeAt(float x) const {
                return clip.seenFrom + Seconds(x - left_);
            }

            float Pixels(double seconds) const {
                return width_ * static_cast<float>(seconds / Seen());
            }

            double Seconds(float pixels) const {
                return Seen() * static_cast<double>(pixels / width_);
            }

        private:
            static double Seen() {
                return (std::max)(0.01, clip.seenTo - clip.seenFrom);
            }

            float left_;
            float width_;
        };

        bool Seen(double time) {
            return time >= clip.seenFrom && time <= clip.seenTo;
        }

        // About the pointer, which stays over the same moment.
        void ZoomView(float steps, double pointed) {
            constexpr double PerStep = 1.25;
            const auto [matchFrom, matchTo] = FightWindow(clip.fight);
            const double share = (pointed - clip.seenFrom) / (std::max)(0.01, clip.seenTo - clip.seenFrom);
            const double length = std::clamp((clip.goalTo - clip.goalFrom) * std::pow(PerStep, -static_cast<double>(steps)), (std::min)(ShortestSeen, matchTo - matchFrom), matchTo - matchFrom);
            See(pointed - share * length, length);
        }

        // What is dragged stops at the end of the bar. Pushed on, it brings more of the match in, the faster the further it
        // is pushed: an end widens what the bar shows, so that the other one stays in it, and the whole clip takes it along.
        void PushView(double past, const Scale& scale) {
            constexpr double SeenASecond = 0.7;
            const double seen = clip.seenTo - clip.seenFrom;
            const float pushed = UiColor::Clamp01(scale.Pixels(std::abs(past)) / (ImGui::GetFontSize() * 6));
            const double most = pushed * SeenASecond * seen * ImGui::GetIO().DeltaTime;
            const double by = std::clamp(past, -most, most);
            const bool outwards = clip.grab == Grab::Start ? past < 0 : clip.grab == Grab::End && past > 0;
            SeeAtOnce(outwards && by > 0 ? clip.seenFrom : clip.seenFrom + by, outwards ? seen + std::abs(by) : seen);
        }

        void DragRange(float mouse, const Scale& scale) {
            if (clip.grab == Grab::View) {
                const double seen = clip.seenTo - clip.seenFrom;
                SeeAtOnce(clip.heldAside - scale.Seconds(mouse - scale.Place(clip.seenFrom)), seen);
                return;
            }

            const auto [matchFrom, matchTo] = FightWindow(clip.fight);
            const double length = clip.to - clip.from;
            double least = matchFrom;
            double most = clip.to - ShortestSeconds;
            if (clip.grab == Grab::End) {
                least = clip.from + ShortestSeconds;
                most = matchTo;
            } else if (clip.grab == Grab::Both) {
                most = (std::max)(matchFrom, matchTo - length);
            }

            const double wanted = std::clamp(scale.TimeAt(mouse) - clip.heldAside, least, most);
            const auto inView = [length](double time) {
                const auto [low, high] = std::minmax({clip.seenFrom, clip.grab == Grab::Both ? clip.seenTo - length : clip.seenTo});
                return std::clamp(time, low, high);
            };
            if (const double past = wanted - inView(wanted); past != 0) PushView(past, scale);
            const double held = inView(wanted);
            if (clip.grab == Grab::End) {
                clip.to = held;
            } else {
                clip.from = held;
                if (clip.grab == Grab::Both) clip.to = held + length;
            }

            fightPlaying = false;
            fightClock = held;
        }

        constexpr float ControlText = 0.89f;

        // The minutes and seconds along the bar, as far apart as their labels need.
        void Times(const Rows& rows, const Scale& scale) {
            constexpr double Steps[] = {1, 2, 5, 10, 15, 30, 60, 120, 300, 600};
            constexpr float TextScale = 0.78f;
            constexpr const char* Hint = "Scroll to zoom";
            auto* draw = ImGui::GetWindowDrawList();
            const float font = ImGui::GetFontSize(), alpha = ImGui::GetStyle().Alpha, line = ImGui::GetTextLineHeight() * TextScale;
            const float textY = std::round(rows.timesY + (TimesHeight() - line) * 0.5f);
            float right = rows.track.Max.x;
            if (rows.track.GetWidth() > font * 30) {
                RightText(right, textY, Hint, Palette::TextFaint, false, TextScale);
                right -= TextWidth(Hint, false, TextScale) + font;
            }

            const auto* step = std::find_if(std::begin(Steps), std::end(Steps) - 1, [&](double seconds) { return scale.Pixels(seconds) >= font * 4.5f; });
            for (double at = std::ceil(clip.seenFrom / *step) * *step; at <= clip.seenTo; at += *step) {
                const std::string label = Duration(at);
                const float width = TextWidth(label, false, TextScale) + 2, x = std::round(scale.Place(at));
                if (x - width * 0.5f < rows.track.Min.x || x + width * 0.5f > right) continue;
                CenterText(x - width * 0.5f, width, textY, label, Palette::TextMuted, false, TextScale);
                draw->AddRectFilled({x, rows.track.Min.y}, {x + 1, rows.track.Max.y}, UiColor::ScaleAlpha(Palette::Text, alpha * 0.08f));
            }
        }

        // The section of the match around the clip, with a handle at each end of the clip and the moment shown. Between the
        // handles a drag moves the clip and beside them the match, a click shows that moment, and the wheel zooms.
        void RangeBar(const Snapshot& s, const Rows& rows) {
            auto* draw = ImGui::GetWindowDrawList();
            const auto& io = ImGui::GetIO();
            const float font = ImGui::GetFontSize(), alpha = ImGui::GetStyle().Alpha;
            const ImRect& track = rows.track;
            const Scale scale(track);
            GlideView();

            const float inset = std::round(font * 0.3f), hitTop = (std::min)(rows.rangeY, rows.timesY);
            ImGui::SetCursorScreenPos({track.Min.x - inset, hitTop});
            ImGui::InvisibleButton("##range", {track.GetWidth() + inset * 2, RangeHeight() + TimesHeight()});
            const bool hovered = ImGui::IsItemHovered(), active = ImGui::IsItemActive();
            if (hovered || active) {
                ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY);
                if (io.MouseWheel != 0) ZoomView(io.MouseWheel, scale.TimeAt(std::clamp(io.MousePos.x, track.Min.x, track.Max.x)));
            }

            // A short clip keeps room between its handles to be taken by.
            const float mouse = io.MousePos.x, startX = scale.Place(clip.from), endX = scale.Place(clip.to);
            const float outside = font * 0.7f, inside = (std::min)(outside, (endX - startX) * 0.25f);
            const bool overStart = Seen(clip.from) && mouse >= startX - outside && mouse <= startX + inside;
            const bool overEnd = !overStart && Seen(clip.to) && mouse >= endX - inside && mouse <= endX + outside;
            const bool overClip = !overStart && !overEnd && mouse > startX && mouse < endX;
            if (ImGui::IsItemActivated()) {
                clip.grab = overStart ? Grab::Start : overEnd ? Grab::End : overClip ? Grab::Both : Grab::View;
                clip.heldAside = scale.TimeAt(mouse) - (clip.grab == Grab::View ? 0 : clip.grab == Grab::End ? clip.to : clip.from);
            }

            constexpr float ClickSlop = 9.0f;
            const bool dragged = io.MouseDragMaxDistanceSqr[ImGuiMouseButton_Left] > ClickSlop;
            if (ImGui::IsItemDeactivated() && !dragged) fightClock = clip.grab == Grab::Start ? clip.from : clip.grab == Grab::End ? clip.to : std::clamp(scale.TimeAt(mouse), clip.seenFrom, clip.seenTo);
            if (active && dragged) DragRange(mouse, scale);
            // The page's bar is still there under the fullscreen view's, whose drag it has to leave alone.
            if (!ImGui::IsAnyItemActive()) clip.grab = Grab::None;

            if (hovered || active) ImGui::SetMouseCursor(clip.grab == Grab::Start || clip.grab == Grab::End || (!active && (overStart || overEnd)) ? ImGuiMouseCursor_ResizeEW : ImGuiMouseCursor_Hand);
            if (active && dragged && clip.grab != Grab::View)
                UiWidgets::Tooltip((clip.grab == Grab::Both ? Moment(clip.from) + " to " + Moment(clip.to) : Moment(fightClock)).c_str());
            else if (hovered && !active)
                UiWidgets::Tooltip(Moment(std::clamp(scale.TimeAt(mouse), clip.seenFrom, clip.seenTo)).c_str());

            draw->AddRectFilled(track.Min, track.Max, UiColor::ScaleAlpha(Palette::Fill, alpha), Metrics::ControlRounding);
            Times(rows, scale);
            const float bandFrom = scale.PlaceInside(clip.from), bandTo = scale.PlaceInside(clip.to);
            const ImDrawFlags corners = (bandFrom <= track.Min.x ? ImDrawFlags_RoundCornersLeft : 0) | (bandTo >= track.Max.x ? ImDrawFlags_RoundCornersRight : 0);
            if (bandTo > bandFrom) draw->AddRectFilled({bandFrom, track.Min.y}, {bandTo, track.Max.y}, UiColor::ScaleAlpha(Palette::Accent, alpha * 0.45f), Metrics::ControlRounding, corners ? corners : ImDrawFlags_RoundCornersNone);
            for (const FightEvent& event : clip.events) {
                const Player* killer = event.kind == FightEventKind::Kill && Seen(event.at) ? PlayerById(s, event.player) : nullptr;
                if (!killer) continue;
                const float x = std::round(scale.Place(event.at));
                draw->AddRectFilled({x - 1, track.Min.y + 3}, {x + 1, track.Max.y - 3}, UiColor::ScaleAlpha(TeamColor(s, *killer), alpha));
            }

            const float grip = (std::max)(2.0f, std::round(font * 0.16f)), over = std::round(font * 0.3f);
            for (const Grab end : {Grab::Start, Grab::End}) {
                const double time = end == Grab::Start ? clip.from : clip.to;
                if (!Seen(time)) continue;
                const float x = std::round(scale.Place(time));
                const bool lit = clip.grab == end || clip.grab == Grab::Both || (!active && hovered && (end == Grab::Start ? overStart : overEnd));
                draw->AddRectFilled({x - grip, track.Min.y - over}, {x + grip, track.Max.y + over}, UiColor::ScaleAlpha(lit ? Palette::AccentBright : Palette::Text, alpha), grip);
            }

            if (!Seen(fightClock)) return;
            const float shown = std::round(scale.Place(fightClock));
            draw->AddRectFilled({shown - 1, track.Min.y}, {shown + 1, track.Max.y}, UiColor::ScaleAlpha(Palette::Text, alpha));
        }

        // A switch with its label before it, which flips it too.
        bool LabelledSwitch(const char* id, const char* label, bool& value, ImVec2 at, float labelWidth, float height) {
            ImGui::PushID(id);
            ImGui::SetCursorScreenPos(at);
            bool changed = ImGui::InvisibleButton("##label", {labelWidth, height});
            if (changed) value = !value;
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            TextAt({at.x, std::round(at.y + (height - ImGui::GetTextLineHeight() * ControlText) * 0.5f)}, labelWidth, label, Palette::TextMuted, false, ControlText);
            ImGui::SetCursorScreenPos({at.x + labelWidth, at.y});
            changed |= UiWidgets::ToggleSwitch("##switch", &value);
            ImGui::PopID();
            return changed;
        }

        // Right-aligned, the primary one last. Returns the index pressed, or -1.
        int Buttons(std::initializer_list<std::pair<const char*, UiWidgets::ButtonKind>> buttons) {
            const float font = ImGui::GetFontSize(), frame = ImGui::GetFrameHeight(), gap = ImGui::GetStyle().ItemSpacing.x;
            float total = -gap;
            for (const auto& [label, kind] : buttons)
                total += (std::max)(std::round(font * 7.0f), UiWidgets::ButtonWidth(label, kind)) + gap;
            ImGui::Dummy({0, std::round(font * 0.4f)});
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - total);
            int pressed = -1;
            int index = 0;
            for (const auto& [label, kind] : buttons) {
                if (index > 0) ImGui::SameLine(0, gap);
                if (UiWidgets::Button(label, {(std::max)(std::round(font * 7.0f), UiWidgets::ButtonWidth(label, kind)), frame}, kind)) pressed = index;
                ++index;
            }
            return pressed;
        }

        // 16:9 and as wide as the column, up to a width that keeps the sheet inside the menu when its columns stack.
        ImVec2 PictureSize() {
            const float width = (std::min)(ImGui::GetContentRegionAvail().x, std::round(ImGui::GetFontSize() * 30));
            return {width, std::round(width * 9 / 16)};
        }

        std::string ViewText(const Snapshot& s) {
            const Player* watched = fightWatching ? PlayerById(s, fightWatching) : nullptr;
            return watched ? ChampionName(*watched) + " POV" : std::string("Free Camera View");
        }

        // How wide the settings' parts are. Where they don't fit beside the buttons, shorter names stand in, with one unit
        // after each bar instead of one in every choice.
        struct SettingsLayout {
            bool shorter = false;
            const char* interfaceName = nullptr;
            float gap = 0;
            float sizes = 0;
            float rates = 0;
            float ratesUnit = 0;
            float limits = 0;
            float limitsUnit = 0;
            float interfaceLabel = 0;
            float toggle = 0;

            float Width() const {
                return sizes + rates + ratesUnit + limits + limitsUnit + interfaceLabel + toggle + gap * 3;
            }
        };

        SettingsLayout LayOutSettings(bool shorter) {
            const float font = ImGui::GetFontSize(), space = std::round(font * 0.45f);
            const auto text = [](const char* name) { return TextWidth(name, false, ControlText) + 2; };
            SettingsLayout layout;
            layout.shorter = shorter;
            layout.interfaceName = shorter ? "Interface" : "Show Game Interface";
            layout.gap = std::round(font * (shorter ? 0.7f : 1.1f));
            layout.sizes = std::round(font * (shorter ? 11.6f : 13.4f));
            layout.rates = std::round(font * (shorter ? 6.2f : 11.0f));
            layout.ratesUnit = shorter ? space + text("fps") : 0;
            layout.limits = std::round(font * (shorter ? 8.6f : 17.0f));
            layout.limitsUnit = shorter ? space + text("MiB") : 0;
            layout.interfaceLabel = text(layout.interfaceName) + space;
            // As UiWidgets::ToggleSwitch draws it.
            layout.toggle = std::round(ImGui::GetFrameHeight() * 1.72f);
            return layout;
        }

        constexpr std::array<UiWidgets::Segment, 4> SizeNames{{{"720p"}, {"1080p"}, {"1440p"}, {"4K"}}};

        std::array<UiWidgets::Segment, 3> RateNames(const ClipSettings& settings, bool shorter) {
            const bool fastest = RateOf({.size = settings.size, .rate = 2}) == 2;
            return {{{shorter ? "30" : "30 fps"}, {shorter ? "60" : "60 fps"}, {shorter ? "120" : "120 fps", nullptr, fastest}}};
        }

        std::array<UiWidgets::Segment, 4> LimitNames(double seconds, bool shorter) {
            return {{
                {shorter ? "Any" : "Any size"},
                {shorter ? "10" : "10 MiB", nullptr, Fits(1, seconds), Fits(1, seconds) ? nullptr : "Too long for 10 MiB"},
                {shorter ? "50" : "50 MiB", nullptr, Fits(2, seconds), Fits(2, seconds) ? nullptr : "Too long for 50 MiB"},
                {shorter ? "500" : "500 MiB", nullptr, Fits(3, seconds), Fits(3, seconds) ? nullptr : "Too long for 500 MiB"},
            }};
        }

        bool SettingsControls(ClipSettings& settings, const SettingsLayout& layout, ImVec2 at) {
            const float height = ImGui::GetFrameHeight();
            const float textY = std::round(at.y + (height - ImGui::GetTextLineHeight() * ControlText) * 0.5f);
            float x = at.x;
            const auto unit = [&](float width, const char* name) {
                if (width > 0) RightText(x + width, textY, name, Palette::TextMuted, false, ControlText);
                x += width + layout.gap;
            };

            ImGui::SetCursorScreenPos(at);
            bool changed = UiWidgets::Segmented("clipSize", SizeNames.data(), 4, &settings.size, layout.sizes, height);
            x += layout.sizes + layout.gap;

            int rate = RateOf(settings);
            ImGui::SetCursorScreenPos({x, at.y});
            if (UiWidgets::Segmented("clipRate", RateNames(settings, layout.shorter).data(), 3, &rate, layout.rates, height)) {
                settings.rate = rate;
                changed = true;
            }
            x += layout.rates;
            unit(layout.ratesUnit, "fps");

            int limit = LimitOf(settings, Seconds());
            ImGui::SetCursorScreenPos({x, at.y});
            if (UiWidgets::Segmented("clipLimit", LimitNames(Seconds(), layout.shorter).data(), 4, &limit, layout.limits, height)) {
                settings.limit = limit;
                changed = true;
            }
            x += layout.limits;
            unit(layout.limitsUnit, "MiB");

            changed |= LabelledSwitch("clipHud", layout.interfaceName, settings.hud, {x, at.y}, layout.interfaceLabel, height);
            return changed;
        }

        void SettingsRow(const Snapshot& s, ImVec2 at, float width) {
            ClipSettings settings = ClipExportSettings();
            const double seconds = clip.to - clip.from;
            const Saved saved = SavedAs(settings, seconds);
            const float height = ImGui::GetFrameHeight();
            const float textY = std::round(at.y + (height - ImGui::GetTextLineHeight() * ControlText) * 0.5f);

            const std::string picture = std::to_string(saved.height) + "p, " + std::to_string(saved.framesPerSecond) + " fps", fileSize = "up to " + SizeText(MostBytes(saved, seconds));

            // The two that end it, at the right.
            const char* blocked = Unavailable(s);
            float right = at.x + width - UiWidgets::ButtonWidth("Export clip", UiWidgets::ButtonKind::Primary);
            ImGui::SetCursorScreenPos({right, at.y});
            ImGui::BeginDisabled(blocked != nullptr);
            const bool exported = UiWidgets::Button("Export clip", {0, height}, UiWidgets::ButtonKind::Primary);
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) UiWidgets::Tooltip(blocked ? blocked : (picture + ", " + fileSize + "\nSaved in Videos\\Wolper").c_str());
            right -= ImGui::GetStyle().ItemSpacing.x + UiWidgets::ButtonWidth("Cancel");
            ImGui::SetCursorScreenPos({right, at.y});
            const bool cancelled = UiWidgets::Button("Cancel", {0, height});

            // What comes of it, from the buttons leftwards as far as there is room: the file's size, the clip's length, what it
            // is seen through and where it is in the match. One made smaller than chosen says so in place of its view.
            struct Part {
                std::string text;
                const char* widest;
                ImU32 color;
                bool strong = false;
            };

            const Part parts[] = {
                {fileSize, "up to 88.8 GiB", saved.reduced ? Palette::Warning : Palette::TextMuted},
                {LengthText(seconds), "88:88 minutes", Palette::Text, true},
                {saved.reduced ? "Saved at " + picture : ViewText(s), nullptr, saved.reduced ? Palette::Warning : Palette::TextMuted},
                {Moment(clip.from) + " to " + Moment(clip.to), "88:88.8 to 88:88.8", Palette::TextMuted},
            };
            const auto widthOf = [](const Part& part) { return TextWidth(part.widest ? part.widest : part.text, part.strong, ControlText) + 2; };
            SettingsLayout layout = LayOutSettings(false);
            if (at.x + layout.Width() + widthOf(parts[0]) + widthOf(parts[1]) + layout.gap * 3 > right) layout = LayOutSettings(true);
            const float settingsEnd = at.x + layout.Width();
            right -= layout.gap;
            for (const Part& part : parts) {
                const float partWidth = widthOf(part);
                if (right - partWidth < settingsEnd + layout.gap) break;
                RightText(right, textY, part.text, part.color, part.strong, ControlText);
                right -= partWidth + layout.gap;
            }
            if (SettingsControls(settings, layout, at)) SetClipExportSettings(settings);

            if (cancelled) StopChoosing();
            if (exported) Start();
        }

        void AskingContent() {
            ClipSettings settings = ClipExportSettings();
            const double seconds = Seconds();
            UiWidgets::BeginSection();
            bool changed = UiWidgets::SegmentedRow("playSize", "Resolution", SizeNames.data(), 4, &settings.size);
            int rate = RateOf(settings);
            if (UiWidgets::SegmentedRow("playRate", "Frame rate", RateNames(settings, false).data(), 3, &rate)) {
                settings.rate = rate;
                changed = true;
            }

            int limit = LimitOf(settings, seconds);
            if (UiWidgets::SegmentedRow("playLimit", "File size", LimitNames(seconds, false).data(), 4, &limit)) {
                settings.limit = limit;
                changed = true;
            }

            changed |= UiWidgets::SwitchRow("Show Game Interface", &settings.hud);
            UiWidgets::EndSection();
            if (changed) SetClipExportSettings(settings);

            const Saved saved = SavedAs(settings, seconds);
            std::string outcome = "About " + std::to_string(std::lround(seconds)) + " seconds, " + SizeText(MostBytes(saved, seconds));
            if (saved.reduced) outcome += ", saved at " + std::to_string(saved.height) + "p, " + std::to_string(saved.framesPerSecond) + " fps";
            const ImVec2 at = ImGui::GetCursorScreenPos();
            TextAt(at, ImGui::GetContentRegionAvail().x, outcome, saved.reduced ? Palette::Warning : Palette::TextMuted, false, ControlText);
            ImGui::Dummy({0, ImGui::GetTextLineHeight() * ControlText});

            const char* blocked = Unavailable(*clip.match);
            if (blocked) UiWidgets::StatusLine(UiWidgets::Tone::Warning, blocked);
            const int pressed = Buttons({{"Cancel", UiWidgets::ButtonKind::Secondary}, {"Export", UiWidgets::ButtonKind::Primary}});
            if (!clip.sheetOpen) return;
            if (pressed == 0) clip.sheetOpen = false;
            if (pressed == 1 && !blocked) Start();
        }

        // The clip's newest picture, or what it waits for before its first.
        void ClipPicture(ImVec2 at, ImVec2 size) {
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            const ImVec2 end(at.x + size.x, at.y + size.y);
            draw->AddRectFilled(at, end, UiColor::ScaleAlpha(Palette::WindowBg, alpha), Metrics::ControlRounding);
            if (clip.next > 0 && gpu.frames)
                draw->AddImageRounded(D3D11Util::TextureIdOf(clip.stage == Stage::Done && gpu.middle ? gpu.middle : gpu.frames->Newest()), at, end, {0, 0}, {1, 1}, UiColor::ScaleAlpha(IM_COL32_WHITE, alpha), Metrics::ControlRounding);
            else
                CenterText(at.x, size.x, at.y + (size.y - ImGui::GetTextLineHeight()) * 0.5f, StatusText(), Palette::TextMuted);
            draw->AddRect(at, end, UiColor::ScaleAlpha(Palette::Rim, alpha), Metrics::ControlRounding);
            ImGui::SetCursorScreenPos(at);
            ImGui::Dummy(size);
        }

        std::string PictureText() {
            return std::to_string(clip.width) + " x " + std::to_string(clip.height) + ", " + std::to_string(clip.framesPerSecond) + " frames a second";
        }

        void WorkingContent() {
            const float font = ImGui::GetFontSize();
            UiWidgets::BeginColumns("clip", 2, font * 19);
            ClipPicture(ImGui::GetCursorScreenPos(), PictureSize());
            UiWidgets::NextColumn();
            UiWidgets::BeginSection();
            UiWidgets::StatusLine(clip.paused ? UiWidgets::Tone::Warning : UiWidgets::Tone::Accent, StatusText().c_str(), clip.paused ? "It goes on after the match." : nullptr, !clip.paused);
            UiWidgets::BeginBlock();
            const float width = ImGui::GetContentRegionAvail().x;
            ProgressBar(ImGui::GetCursorScreenPos(), width);
            ImGui::Dummy({width, (std::max)(3.0f, std::round(font * 0.32f))});
            UiWidgets::EndBlock();
            if (clip.play)
                UiWidgets::ValueRow("Play", clip.playTitle.c_str());
            else
                UiWidgets::ValueRow("Clip", (Moment(clip.from) + " to " + Moment(clip.to)).c_str());
            UiWidgets::ValueRow("Picture", PictureText().c_str());
            UiWidgets::EndSection();
            UiWidgets::EndColumns();

            const int pressed = Buttons({{"Cancel export", UiWidgets::ButtonKind::Danger}, {"Continue in background", UiWidgets::ButtonKind::Primary}});
            if (clip.stage == Stage::Cancelled) return;
            if (pressed == 0) {
                clip.writer.reset();
                clip.stage = Stage::Cancelled;
                clip.sheetOpen = false;
            }
            if (pressed == 1) clip.sheetOpen = false;
        }

        void DoneContent() {
            const float font = ImGui::GetFontSize();
            UiWidgets::BeginColumns("clip", 2, font * 19);
            ClipPicture(ImGui::GetCursorScreenPos(), PictureSize());
            UiWidgets::NextColumn();
            UiWidgets::BeginSection();
            const std::u8string name = clip.file.filename().u8string();
            UiWidgets::Caption(std::string(name.begin(), name.end()).c_str());
            UiWidgets::ValueRow("Folder", "Videos\\Wolper");
            UiWidgets::ValueRow("Length", LengthText(static_cast<double>(clip.frames) / clip.framesPerSecond).c_str());
            UiWidgets::ValueRow("Picture", PictureText().c_str());
            UiWidgets::ValueRow("File size", SizeText(static_cast<double>(clip.bytes)).c_str());
            UiWidgets::EndSection();
            UiWidgets::EndColumns();

            const int pressed = Buttons({{"Show in folder", UiWidgets::ButtonKind::Secondary}, {"Done", UiWidgets::ButtonKind::Primary}});
            if (pressed == 0) ShowInFolder(clip.file);
            if (pressed == 1) clip.sheetOpen = false;
        }

        void FailedContent() {
            UiWidgets::Notice(UiWidgets::Tone::Warning, clip.error.c_str(), "Nothing was saved.");
            if (Buttons({{"Close", UiWidgets::ButtonKind::Primary}}) == 0) clip.sheetOpen = false;
        }

        void ShowNotice() {
            constexpr float VisibleSeconds = 10;
            constexpr float FadeInSeconds = 0.4f;
            constexpr float FadeOutSeconds = 0.6f;
            if (!notice || !Runtime::GameWindowFocused()) return;
            if (notice->shown >= VisibleSeconds || SheetInView()) {
                notice.reset();
                return;
            }

            constexpr const char* Folder = "Show in folder";
            const float font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight(), appeared = UiColor::Clamp01(notice->shown / FadeInSeconds);
            const bool menuOpen = overlayState.menuOpen.load(std::memory_order_acquire), button = menuOpen && !notice->file.empty();
            const float textWidth = std::ceil((std::max)(TextWidth(notice->title, true), TextWidth(notice->text, false, ControlText))) + 2;
            const float buttonWidth = UiWidgets::ButtonWidth(Folder), gap = std::round(font * 1.4f);
            const ImVec2 padding(std::round(font * 1.1f), std::round(font * 0.8f)), display = ImGui::GetIO().DisplaySize;
            const ImVec2 size(padding.x * 2 + textWidth + (button ? gap + buttonWidth : 0), std::round(padding.y * 2 + line * (1 + ControlText)));
            const float lift = ReduceMotion() ? 0 : (1 - appeared) * 10;
            ImGui::SetNextWindowPos({std::floor((display.x - size.x) * 0.5f), std::round(display.y * 0.02f) - lift});
            ImGui::SetNextWindowSize(size);
            UiWidgets::PushHudStyle(nullptr, 0.96f, {0, 0});
            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * (std::min)(appeared, UiColor::Clamp01((VisibleSeconds - notice->shown) / FadeOutSeconds)));
            const ImGuiWindowFlags flags = (HudPanel & ~(ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs)) | (menuOpen ? ImGuiWindowFlags_None : ImGuiWindowFlags_NoInputs);
            bool pressed = false;
            if (ImGui::Begin("##WolperLedgerClipNotice", nullptr, flags)) {
                ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
                const ImVec2 at(ImGui::GetWindowPos().x + padding.x, ImGui::GetWindowPos().y + padding.y);
                TextAt(at, textWidth, notice->title, Palette::Text, true);
                TextAt({at.x, at.y + line}, textWidth, notice->text, Palette::TextMuted, false, ControlText);
                if (button) {
                    ImGui::SetCursorScreenPos({at.x + textWidth + gap, std::round(ImGui::GetWindowPos().y + (size.y - ImGui::GetFrameHeight()) * 0.5f)});
                    pressed = UiWidgets::Button(Folder, {buttonWidth, 0});
                }
            }

            // Not above: its first frame is all transparent, which ImGui leaves out.
            if (!ImGui::IsWindowHovered()) notice->shown += FrameDelta();
            ImGui::End();
            ImGui::PopStyleVar();
            UiWidgets::PopHudStyle();
            if (!pressed) return;
            ShowInFolder(notice->file);
            notice.reset();
        }

    } // namespace

    bool Offered() {
        return FightView::Supported();
    }

    const char* Unavailable(const Snapshot& s) {
        if (s.active || s.following) return "Clips can be saved once the match is over.";
        const auto& match = archived ? archived : liveMatch;
        if (match.get() != &s || !s.streams) return "This match's replay can't be saved as a clip.";
        // Drawing a clip takes the graphics card from the game.
        if (const auto live = Runtime::Read(); live && MatchBeingPlayed(*live)) return "Clips can be saved once your match is over.";
        return nullptr;
    }

    void Suggest(const Snapshot& s, double from, double to) {
        suggested = {KeyOf(s), from, to, 0, {}};
    }

    void SuggestEyes(int watching) {
        suggested.watching = watching;
        suggested.camera = fightCamera;
    }

    void Open(const Snapshot& s) {
        // Around the clock: mostly what was just watched.
        constexpr double Before = 10;
        constexpr double After = 5;
        constexpr double SuggestionSlack = 1;
        double from = fightClock - Before;
        double to = fightClock + After;
        int eyes = 0;
        if (suggested.match == KeyOf(s) && fightClock >= suggested.from - SuggestionSlack && fightClock <= suggested.to + SuggestionSlack) {
            from = suggested.from;
            to = suggested.to;
            if (suggested.camera == fightCamera) eyes = suggested.watching;
        }

        if (Open(s, from, to) && eyes && !fightWatching && !Flying()) fightWatching = eyes;
    }

    namespace {
        // A clip of this match, if none is in the way and it can be drawn.
        bool NewClip(const Snapshot& s) {
            // Left open on another match, the menu goes over to this one.
            if (clip.stage == Stage::Choosing) clip = {};
            if (clip.stage != Stage::Idle) {
                // One clip at a time: the one in the making shows, or what became of it.
                if (clip.stage != Stage::Cancelled) clip.sheetOpen = true;
                return false;
            }

            if (Unavailable(s)) return false;
            clip.match = archived ? archived : liveMatch;
            clip.fight = WholeMatch(s);
            fightPlaying = false;
            if (photoMode) LeavePhotoMode();
            clip.openedFullscreen = Flying();
            UiFeedback::Play(UiFeedback::Sound::Click);
            const auto [matchFrom, matchTo] = FightWindow(clip.fight);
            if (matchTo - matchFrom >= ShortestSeconds && FightHasHeight(s, clip.fight)) return true;
            Fail("This match's replay can't be shown in 3D, so there is no picture to save.");
            return false;
        }

    } // namespace

    void AskPlay(const Snapshot& s, const PlayOfTheGame::Play& play, const std::string& title) {
        if (!NewClip(s)) return;
        clip.play = std::make_unique<PlayShow>(play, title);
        clip.playTitle = title;
        clip.watching = play.player;
        clip.from = play.start;
        clip.stage = Stage::Asking;
        clip.sheetOpen = true;
    }

    bool Open(const Snapshot& s, double from, double to) {
        if (!NewClip(s)) return false;
        const auto [matchFrom, matchTo] = FightWindow(clip.fight);
        clip.events = FightEvents(s, clip.fight);
        clip.from = std::clamp(from, matchFrom, matchTo - ShortestSeconds);
        clip.to = std::clamp(to, clip.from + ShortestSeconds, matchTo);
        // Room either side to move the ends into.
        const double around = std::clamp(clip.to - clip.from, 10.0, 60.0);
        SeeAtOnce(clip.from - around, clip.to - clip.from + around * 2);
        if (fightClock < clip.from || fightClock > clip.to) fightClock = clip.from;
        clip.stage = Stage::Choosing;
        return true;
    }

    bool Choosing(const Snapshot& s) {
        return clip.stage == Stage::Choosing && Offered() && KeyOf(s) == KeyOf(*clip.match);
    }

    void StopChoosing() {
        if (clip.stage == Stage::Choosing) clip = {};
    }

    std::optional<Stretch> Chosen(const Snapshot& s) {
        if (!Choosing(s)) return std::nullopt;
        return Stretch{clip.from, clip.to, clip.seenFrom, clip.seenTo};
    }

    bool OpenedFullscreen() {
        return clip.stage == Stage::Choosing && clip.openedFullscreen;
    }

    void ZoomSection(float steps) {
        if (clip.stage == Stage::Choosing) ZoomView(steps, std::clamp((clip.from + clip.to) * 0.5, clip.seenFrom, clip.seenTo));
    }

    void MoveSectionEnd(bool start, double time) {
        if (clip.stage != Stage::Choosing) return;
        const auto [matchFrom, matchTo] = FightWindow(clip.fight);
        const double least = (std::min)(ShortestSeen, matchTo - matchFrom);
        if (start)
            clip.goalFrom = (std::max)(matchFrom, (std::min)({time, clip.goalTo - least, (std::max)(clip.from, clip.goalFrom)}));
        else
            clip.goalTo = (std::min)(matchTo, (std::max)({time, clip.goalFrom + least, (std::min)(clip.to, clip.goalTo)}));
        clip.seenFrom = clip.goalFrom;
        clip.seenTo = clip.goalTo;
    }

    bool PictureAlone(const Snapshot& s) {
        return Choosing(s) && !clipHud.load(std::memory_order_relaxed);
    }

    float ControlsHeight() {
        return RangeHeight() + TimesHeight() + RowGap() + ImGui::GetFrameHeight();
    }

    void Controls(const Snapshot& s, ImVec2 at, float width, TimelineSide timeline) {
        const Rows rows = RowsOf(at, width, timeline);
        clip.openedFullscreen &= Flying();
        ImGui::PushID("clipControls");
        RangeBar(s, rows);
        WholeMatchButton(rows, at.x + width);
        SettingsRow(s, {at.x, rows.settingsY}, width);
        ImGui::PopID();
    }

    void JoinTimeline(ImDrawList* draw, const Section& section, ImVec2 at, float width, TimelineSide timeline) {
        const ImRect track = RowsOf(at, width, timeline).track;
        const Scale scale(track);
        const float alpha = ImGui::GetStyle().Alpha, end = timeline == TimelineSide::Above ? track.Min.y : track.Max.y;
        // Straight out of the timeline, across, and straight into the bar.
        const auto fan = [&](float fromLeft, float fromRight, float toLeft, float toRight, ImU32 color, float filled, float lined) {
            constexpr int Bends = 32;
            std::array<ImVec2, Bends + 2> left{}, right{};
            left[0] = {fromLeft, section.edge};
            right[0] = {fromRight, section.edge};
            for (int bend = 0; bend <= Bends; ++bend) {
                const float t = static_cast<float>(bend) / Bends, across = t * t * (3 - 2 * t);
                const float y = section.bend + (end - section.bend) * (1.5f * t * (1 - t) + t * t * t);
                left[static_cast<std::size_t>(bend) + 1] = {fromLeft + (toLeft - fromLeft) * across, y};
                right[static_cast<std::size_t>(bend) + 1] = {fromRight + (toRight - fromRight) * across, y};
            }

            // The strips share their edges, where smoothing each would show as lines.
            const ImDrawListFlags flags = draw->Flags;
            draw->Flags &= ~ImDrawListFlags_AntiAliasedFill;
            for (std::size_t strip = 0; strip + 1 < left.size(); ++strip)
                draw->AddQuadFilled(left[strip], right[strip], right[strip + 1], left[strip + 1], UiColor::ScaleAlpha(color, alpha * filled));
            draw->Flags = flags;
            for (const auto& line : {left, right})
                draw->AddPolyline(line.data(), static_cast<int>(line.size()), UiColor::ScaleAlpha(color, alpha * lined), ImDrawFlags_None, 1.0f);
        };

        fan(section.left, section.right, track.Min.x, track.Max.x, Palette::Text, 0.05f, 0.3f);
        const float clipLeft = scale.PlaceInside(clip.from), clipRight = scale.PlaceInside(clip.to);
        if (clipRight > clipLeft) fan((std::max)(section.left, section.clipLeft), (std::min)(section.right, section.clipRight), clipLeft, clipRight, Palette::Accent, 0.2f, 0.6f);
    }

    void Sheet() {
        if (clip.stage == Stage::Idle || clip.stage == Stage::Choosing) return;
        const float width = clip.stage == Stage::Asking ? 50.0f : 58.0f;
        if (!SetupSheet::Begin("clipExport", clip.sheetOpen, Title(), std::round(ImGui::GetFontSize() * width))) {
            // Closed and faded out: nothing this frame draws the clip's picture any more.
            if (!clip.sheetOpen && !Working()) Reset();
            return;
        }

        clip.sheetFrame = ImGui::GetFrameCount();
        if (clip.sheetOpen && !ImGui::GetIO().WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) clip.sheetOpen = false;
        switch (clip.stage) {
            case Stage::Asking:
                AskingContent();
                break;
            case Stage::Done:
                DoneContent();
                break;
            case Stage::Failed:
                FailedContent();
                break;
            default:
                WorkingContent();
                break;
        }

        SetupSheet::End();
    }

    bool HasView() {
        return Rendering();
    }

    void Panel(ImVec2 at, ImVec2 size) {
        auto* draw = ImGui::GetWindowDrawList();
        const float alpha = ImGui::GetStyle().Alpha, font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight(), frame = ImGui::GetFrameHeight();
        draw->AddRectFilled(at, {at.x + size.x, at.y + size.y}, UiColor::ScaleAlpha(Palette::WindowBg, alpha), Metrics::ControlRounding);

        // The replay's picture is back once the clip's last one is drawn.
        const float barWidth = std::round((std::min)(size.x * 0.6f, font * 18)), gap = std::round(font * 0.7f);
        const float buttonWidth = UiWidgets::ButtonWidth("Show");
        float y = std::round(at.y + (size.y - (line * 2 + gap * 3 + frame)) * 0.5f);
        CenterText(at.x, size.x, y, "Exporting clip", Palette::Text, true);
        y += line + gap * 0.5f;
        CenterText(at.x, size.x, y, StatusText(), Palette::TextMuted);
        y += line + gap;
        ProgressBar({std::round(at.x + (size.x - barWidth) * 0.5f), y}, barWidth);
        y += gap * 1.5f;
        ImGui::SetCursorScreenPos({std::round(at.x + (size.x - buttonWidth) * 0.5f), y});
        if (UiWidgets::Button("Show", {buttonWidth, frame})) clip.sheetOpen = true;
        ImGui::SetCursorScreenPos(at);
        ImGui::Dummy(size);
    }

    bool Working() {
        return Rendering() || clip.stage == Stage::Finishing;
    }

    const char* WorkingLabel() {
        static char label[32];
        std::snprintf(label, sizeof(label), "Exporting %d%%", static_cast<int>(std::clamp(Progress(), 0.0f, 1.0f) * 100));
        return label;
    }

    bool WantsFrames() {
        return notice || (Working() && !ViewTaken());
    }

    void Step() {
        ShowNotice();
        Quality::SetDrawingClip(Rendering() && !ViewTaken());
        if (!Working() || ImGui::GetFrameCount() < clip.viewFrom) return;
        clip.paused = ViewTaken();
        if (clip.paused) {
            // The waits for what is still being read start over when it goes on.
            clip.settledAt = Clock::now();
            clip.holding = false;
            return;
        }

        if (clip.writer && clip.writer->CurrentState() == VideoFile::State::Failed) {
            WritingFailed();
            return;
        }

        const StreamerMode::UnseenByViewers unseen;
        const Snapshot& s = *clip.match;
        const Snapshot* const shown = std::exchange(shownMatch, &s);
        if (clip.stage == Stage::Staging) {
            StagePlay(s);
            shownMatch = shown;
            return;
        }

        gpu.frames->StartOver();
        gpu.issued.clear();
        HandOver();
        if (clip.stage == Stage::Preparing)
            Prepare(s);
        else if (clip.stage == Stage::Drawing)
            DrawPictures(s);
        else if (clip.stage == Stage::Finishing)
            Finish();
        shownMatch = shown;
    }

} // namespace MatchLedger::Ui::Detail::ClipExport
