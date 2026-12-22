#include "Ui/MatchLedgerUiClipExport.h"

#include <windows.h>
#include <d3d11.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "Assets/MatchLedgerChampionAssets.h"
#include "Assets/MatchLedgerGameFiles.h"
#include "FightView/MatchLedgerD3D11Util.h"
#include "FightView/MatchLedgerKillcamLayer.h"
#include "Product/MatchLedgerQuality.h"
#include "Product/MatchLedgerRuntime.h"
#include "Support/MatchLedgerVideoFile.h"
#include "Ui/MatchLedgerUiReplayHud.h"
#include "src/Overlay/SetupSheet.h"
#include "src/Overlay/UiFeedback.h"
#include "src/Runtime/ProductExtension.h"

namespace MatchLedger::Ui::Detail::ClipExport {

    namespace {
        using D3D11Util::ComPtr;
        using Clock = std::chrono::steady_clock;

        constexpr double ShortestSeconds = 1;
        constexpr double LongestSeconds = 300;
        constexpr double SameMoment = 0.05;
        // Pictures drawn and waiting to be read back from the graphics card, which answers a frame or two later.
        constexpr int ReadbackSlots = 3;

        enum class Stage {
            Idle,
            Choosing,
            // The map and everything the stretch shows are read before its first picture is kept.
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
            Both
        };

        using MatchKey = std::tuple<std::int64_t, std::uint64_t, std::uint32_t>;

        MatchKey KeyOf(const Snapshot& s) {
            return {s.finishedAt, s.session, s.matchId};
        }

        struct Clip {
            Stage stage = Stage::Idle;
            bool sheetOpen = false;
            std::shared_ptr<const Snapshot> match;
            Fight fight;
            std::vector<FightEvent> events;
            double from = 0;
            double to = 0;
            int watching = 0;
            FightView::Camera camera;
            FightPicture picture;
            BarFades fades;

            // The sheet's range bar: the stretch of the match it shows, the moment its picture shows, and what is dragged.
            double windowFrom = 0;
            double windowTo = 0;
            double previewAt = 0;
            Grab grab = Grab::None;
            double grabbedAt = 0;
            bool hadMarks = false;

            int width = 0;
            int height = 0;
            int framesPerSecond = 0;
            bool hud = true;
            int frames = 0;
            int next = 0; // The picture to draw next. It moves on once the one before is on its way to the file.
            std::unique_ptr<VideoFile::Writer> writer;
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
            ComPtr<ID3D11DeviceContext> context;
            ComPtr<ID3D11Texture2D> target;
            ComPtr<ID3D11RenderTargetView> targetOut;
            ComPtr<ID3D11ShaderResourceView> targetView;
            ComPtr<ID3D11Buffer> projection;
            std::array<ComPtr<ID3D11Texture2D>, ReadbackSlots> readback;
            // The picture each holds, or -1.
            std::array<int, ReadbackSlots> holds{-1, -1, -1};
            int width = 0;
            int height = 0;
            int issuedFrame = -1;
            int issuedSlot = -1;
            bool bound = false;
            ComPtr<ID3D11RenderTargetView> savedTarget;
            ComPtr<ID3D11DepthStencilView> savedDepth;
        };

        struct Suggestion {
            MatchKey match{};
            double from = 0;
            double to = -1;
            int watching = 0;
        };

        Clip clip;
        Gpu gpu;
        Suggestion suggested;
        MatchKey markedMatch{};
        Marks marks;

        bool Rendering() {
            return clip.stage == Stage::Preparing || clip.stage == Stage::Drawing;
        }

        bool MatchBeingPlayed(const Snapshot& live) {
            return live.active && !live.practice;
        }

        // A match being played, and its killcam and plays, have the 3D view and the graphics card's time.
        bool ViewTaken() {
            const auto live = Runtime::Read();
            return live && (MatchBeingPlayed(*live) || KillcamShows(*live) || PotgShows(*live));
        }

        bool ViewFree() {
            return ImGui::GetFrameCount() >= clip.viewFrom && !ViewTaken();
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

        std::string Moment(double seconds) {
            const int tenths = static_cast<int>(std::lround((std::max)(0.0, seconds) * 10));
            char buffer[32];
            std::snprintf(buffer, sizeof(buffer), "%d:%02d.%d", tenths / 600, tenths / 10 % 60, tenths % 10);
            return buffer;
        }

        std::string SizeText(double bytes) {
            const double megabytes = bytes / (1024.0 * 1024.0);
            char buffer[32];
            std::snprintf(buffer, sizeof(buffer), megabytes < 10 ? "%.1f MB" : "%.0f MB", megabytes);
            return buffer;
        }

        std::uint32_t BitsPerSecond(const ClipSettings& settings, double seconds) {
            constexpr std::uint32_t Usual[2][2] = {{5'000'000, 7'500'000}, {8'000'000, 12'000'000}};
            const std::uint32_t usual = Usual[settings.size == 0 ? 0 : 1][settings.rate == 0 ? 0 : 1];
            if (!settings.underLimit) return usual;
            // Short of the limit, since an encoder keeps to its rate only roughly.
            constexpr double SmallBits = 10.0 * 1024 * 1024 * 8 * 0.88;
            constexpr double Lowest = 300'000;
            return (std::min)(usual, static_cast<std::uint32_t>((std::max)(Lowest, SmallBits / (std::max)(seconds, ShortestSeconds))));
        }

        // Below this the picture breaks up in fast fights.
        bool TooLongToKeepSmall(const ClipSettings& settings, double seconds) {
            constexpr std::uint32_t Fair[2] = {1'500'000, 2'500'000};
            return settings.underLimit && BitsPerSecond(settings, seconds) < Fair[settings.size == 0 ? 0 : 1];
        }

        std::string FileStem(const Snapshot& s, int watching, double from) {
            const Player* seen = watching ? PlayerById(s, watching) : LocalPlayer(s);
            std::time_t day = s.finishedAt > 0 ? static_cast<std::time_t>(s.finishedAt) : std::time(nullptr);
            std::tm local{};
            char date[16] = "";
            if (localtime_s(&local, &day) == 0) std::strftime(date, sizeof(date), "%Y-%m-%d", &local);
            const int second = static_cast<int>(from);
            char at[24];
            std::snprintf(at, sizeof(at), "%dm%02ds", second / 60, second % 60);
            std::string stem = MapName(s);
            if (seen && !seen->champion.empty()) stem += " - " + seen->champion;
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
        std::filesystem::path NewFile(const Snapshot& s, int watching, double from) {
            PWSTR videos = nullptr;
            std::filesystem::path folder;
            if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Videos, KF_FLAG_CREATE, nullptr, &videos))) folder = std::filesystem::path(videos) / L"Wolper";
            CoTaskMemFree(videos);
            std::error_code failed;
            if (folder.empty() || (std::filesystem::create_directories(folder, failed), failed)) return {};
            RemoveUnfinished(folder);

            const std::string stem = FileStem(s, watching, from);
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

            D3D11_TEXTURE2D_DESC description{};
            description.Width = static_cast<UINT>(width);
            description.Height = static_cast<UINT>(height);
            description.MipLevels = 1;
            description.ArraySize = 1;
            // The order the encoder's conversion reads.
            description.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            description.SampleDesc.Count = 1;
            description.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(device->CreateTexture2D(&description, nullptr, &gpu.target)) || FAILED(device->CreateRenderTargetView(gpu.target.Get(), nullptr, &gpu.targetOut)) || FAILED(device->CreateShaderResourceView(gpu.target.Get(), nullptr, &gpu.targetView))) return false;

            description.Usage = D3D11_USAGE_STAGING;
            description.BindFlags = 0;
            description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            for (auto& readback : gpu.readback)
                if (FAILED(device->CreateTexture2D(&description, nullptr, &readback))) return false;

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
        void BeginTarget(const ImDrawList*, const ImDrawCmd*) {
            if (!gpu.targetOut || gpu.issuedFrame < 0) return;
            gpu.context->OMGetRenderTargets(1, gpu.savedTarget.ReleaseAndGetAddressOf(), gpu.savedDepth.ReleaseAndGetAddressOf());
            gpu.context->OMSetRenderTargets(1, gpu.targetOut.GetAddressOf(), nullptr);
            const D3D11_VIEWPORT viewport{0, 0, static_cast<float>(gpu.width), static_cast<float>(gpu.height), 0, 1};
            gpu.context->RSSetViewports(1, &viewport);
            gpu.context->VSSetConstantBuffers(0, 1, gpu.projection.GetAddressOf());
            gpu.bound = true;
        }

        void EndTarget(const ImDrawList*, const ImDrawCmd*) {
            if (!std::exchange(gpu.bound, false)) return;
            gpu.context->OMSetRenderTargets(1, gpu.savedTarget.GetAddressOf(), gpu.savedDepth.Get());
            gpu.savedTarget.Reset();
            gpu.savedDepth.Reset();
            gpu.context->CopyResource(gpu.readback[static_cast<std::size_t>(gpu.issuedSlot)].Get(), gpu.target.Get());
            gpu.holds[static_cast<std::size_t>(gpu.issuedSlot)] = gpu.issuedFrame;
            // Only now: a frame the interface built but never drew leaves the picture to be drawn again.
            clip.next = gpu.issuedFrame + 1;
            gpu.issuedFrame = gpu.issuedSlot = -1;
        }

        int FreeSlot() {
            const auto slot = std::find(gpu.holds.begin(), gpu.holds.end(), -1);
            return slot == gpu.holds.end() ? -1 : static_cast<int>(slot - gpu.holds.begin());
        }

        int OldestSlot() {
            int oldest = -1;
            for (int slot = 0; slot < ReadbackSlots; ++slot) {
                const int held = gpu.holds[static_cast<std::size_t>(slot)];
                if (held >= 0 && (oldest < 0 || held < gpu.holds[static_cast<std::size_t>(oldest)])) oldest = slot;
            }
            return oldest;
        }

        void Fail(std::string why) {
            clip.writer.reset();
            clip.error = std::move(why);
            clip.stage = Stage::Failed;
            clip.sheetOpen = true;
        }

        // Hands the pictures the graphics card has finished to the writer, oldest first. It waits for one only when
        // none is free for the next picture, or nothing is left to draw.
        void ReadBack() {
            while (clip.writer && clip.writer->HasRoom()) {
                const int slot = OldestSlot();
                if (slot < 0) return;
                const bool wait = FreeSlot() < 0 || clip.stage == Stage::Finishing;
                ID3D11Texture2D* texture = gpu.readback[static_cast<std::size_t>(slot)].Get();
                D3D11_MAPPED_SUBRESOURCE mapped{};
                const HRESULT result = gpu.context->Map(texture, 0, D3D11_MAP_READ, wait ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
                if (result == DXGI_ERROR_WAS_STILL_DRAWING) return;
                if (FAILED(result)) {
                    Fail("The graphics card stopped answering.");
                    return;
                }

                std::vector<std::uint8_t> picture = clip.writer->TakeBuffer();
                const std::size_t row = static_cast<std::size_t>(gpu.width) * 4;
                for (int y = 0; y < gpu.height; ++y)
                    std::memcpy(picture.data() + row * static_cast<std::size_t>(y), static_cast<const std::uint8_t*>(mapped.pData) + static_cast<std::size_t>(mapped.RowPitch) * static_cast<std::size_t>(y), row);
                gpu.context->Unmap(texture, 0);
                clip.writer->Add(std::move(picture));
                gpu.holds[static_cast<std::size_t>(slot)] = -1;
            }
        }

        bool AssetsPending() {
            const auto backlog = GameFiles::ToolBacklog();
            const auto champions = ChampionAssets::Count();
            return backlog.finished != backlog.posted || champions.done != champions.asked;
        }

        void TakeClipPicture(const Snapshot& s, double clock, BarFades& fades, bool hud) {
            clip.picture = TakePicture(s, clip.fight, clip.events, fades, clip.camera, clock, clip.watching, true);
            if (!hud) clip.picture.camera.outlines = clip.picture.camera.rings = false;
        }

        // The picture as Replay's fullscreen view shows it, or alone.
        void PictureWithHud(const Snapshot& s, ImTextureID texture, ImVec2 rendered, ImVec2 at, ImVec2 size, float rounding, bool hud) {
            if (!hud) {
                PlainPicture(texture, rendered, at, size, rounding);
                return;
            }

            // What is sized by the interface's text keeps its share of the picture, whatever the picture's size.
            const float share = std::clamp(size.y / (std::max)(1.0f, ImGui::GetIO().DisplaySize.y), 0.15f, 2.0f);
            ImGui::PushFont(nullptr, ImGui::GetFontSize() * share);
            {
                // A foot, however thin, tells ShowFightPicture the top bar is up, so the damage numbers keep clear of it.
                constexpr float Foot = 1;
                const InPlaceOfPagePicture shown(clip.picture);
                ShowFightPicture(s, MarkedEvents(clip.fight, clip.events, fightPicture.clock), texture, rendered, at, size, rounding, false, Foot);
                const ImRect area(at, {at.x + size.x, at.y + size.y});
                TopOver(s, fightPicture, area, false);
                KillFeedOver(s, fightPicture, area);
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
            const int percent = std::clamp(Quality::EffectiveLevels().renderScalePercent, 1, 100);
            const long wanted = std::lround(static_cast<double>(clip.width) * percent / 100.0);
            return std::abs(static_cast<long>(description.Width) - wanted) <= 2;
        }

        // Builds the clip's picture into the interface's frame, between callbacks that point the renderer at the clip's
        // target for it.
        void Composite(const Snapshot& s, const FightView::Frame& frame, int slot) {
            const ImVec2 scale = ImGui::GetIO().DisplayFramebufferScale;
            const ImVec2 size(static_cast<float>(clip.width) / scale.x, static_cast<float>(clip.height) / scale.y);
            ImGui::SetNextWindowPos({0, 0});
            ImGui::SetNextWindowSize(size);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
            constexpr ImGuiWindowFlags Flags = (HudPanel & ~ImGuiWindowFlags_AlwaysAutoResize) | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoBringToFrontOnFocus;
            if (ImGui::Begin("##WolperLedgerClipFrame", nullptr, Flags)) {
                ImGuiWindow* window = ImGui::GetCurrentWindow();
                ImGui::BringWindowToDisplayBack(window);
                ImDrawList* draw = window->DrawList;
                // The clip may be larger than the screen, which a window is otherwise clipped to.
                const ImRect whole({0, 0}, size);
                window->ClipRect = whole;
                draw->PushClipRect(whole.Min, whole.Max, false);
                gpu.issuedFrame = clip.next;
                gpu.issuedSlot = slot;
                draw->AddCallback(BeginTarget, nullptr);
                draw->AddRectFilled(whole.Min, whole.Max, Palette::WindowBg | IM_COL32_A_MASK);
                PictureWithHud(s, frame.texture, ClipPixels(), whole.Min, size, 0, clip.hud);
                draw->AddCallback(EndTarget, nullptr);
                draw->AddCallback(ImDrawCallback_ResetRenderState, nullptr);
                draw->PopClipRect();
            }

            ImGui::End();
            ImGui::PopStyleVar(3);
        }

        int SampleCount() {
            constexpr double Apart = 0.5;
            constexpr int Most = 120;
            return std::clamp(static_cast<int>(std::ceil((clip.to - clip.from) / Apart)) + 1, 2, Most);
        }

        // Draws the stretch at moments along it, each until nothing it asked for is still being read, so that the clip's
        // own pictures find everything there.
        void Prepare(const Snapshot& s) {
            constexpr int DrawsPerSample = 3;
            constexpr auto LongestLoad = std::chrono::seconds(120);
            constexpr auto LongestResize = std::chrono::seconds(5);
            const int samples = SampleCount();
            const double clock = clip.from + (clip.to - clip.from) * clip.sample / (samples - 1);
            TakeClipPicture(s, clock, clip.fades, clip.hud);
            KillcamLayer::Hide();
            const auto frame = DrawFightView(s, clip.picture, ClipPixels());
            clip.loading = frame.loading;
            if (frame.status == FightView::Status::Failed) {
                Fail(frame.error.empty() ? "The replay could not be drawn." : frame.error);
                return;
            }

            PreloadMatch(s, clip.fight, FightView::EyeOf(clip.picture.camera), clock, true);
            const bool loading = frame.status != FightView::Status::Ready || (frame.loadedOpacity > 0 && frame.loaded < 1) || AssetsPending();
            const auto now = Clock::now();
            if (!loading && DrawnAtClipSize(frame.texture)) {
                clip.settledAt = now;
            } else if (now - clip.settledAt < (loading ? LongestLoad : LongestResize)) {
                clip.sampleDraws = 0;
                return;
            } else if (loading) {
                Fail("The replay took too long to load.");
                return;
            }

            if (++clip.sampleDraws < DrawsPerSample) return;
            clip.sampleDraws = 0;
            if (++clip.sample < samples) return;
            clip.fades = {};
            clip.stage = Stage::Drawing;
        }

        void DrawNext(const Snapshot& s) {
            // A read a picture sets off is waited for this long, then the clip goes on without it.
            constexpr auto LongestHold = std::chrono::seconds(3);
            if (clip.next >= clip.frames) {
                clip.stage = Stage::Finishing;
                return;
            }

            const int slot = FreeSlot();
            if (slot < 0 || !clip.writer->HasRoom()) return;
            const double step = 1.0 / clip.framesPerSecond;
            const auto now = Clock::now();
            // The health bars fade by the time since the picture before, which for a clip is one frame of it.
            BarFades fades = clip.fades;
            fades.at = now - std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(step));
            TakeClipPicture(s, clip.from + clip.next * step, fades, clip.hud);
            KillcamLayer::Hide();
            const auto frame = DrawFightView(s, clip.picture, ClipPixels());
            if (frame.status != FightView::Status::Ready) {
                Fail(frame.error.empty() ? "The replay could not be drawn." : frame.error);
                return;
            }

            if (!AssetsPending()) {
                clip.holding = clip.holdSpent = false;
            } else if (!clip.holdSpent) {
                if (!std::exchange(clip.holding, true)) clip.heldSince = now;
                if (now - clip.heldSince < LongestHold) return;
                clip.holdSpent = true;
            }

            clip.fades = std::move(fades);
            Composite(s, frame, slot);
        }

        void Finish() {
            if (OldestSlot() >= 0) return;
            if (!std::exchange(clip.finishAsked, true)) clip.writer->Finish();
            const VideoFile::State state = clip.writer->CurrentState();
            if (state == VideoFile::State::Writing) return;
            if (state != VideoFile::State::Done) {
                Fail("Windows could not write the video file.");
                return;
            }

            std::error_code failed;
            clip.bytes = std::filesystem::file_size(clip.file, failed);
            clip.writer.reset();
            clip.stage = Stage::Done;
            clip.sheetOpen = true;
            UiFeedback::Play(UiFeedback::Sound::Confirm);
        }

        void Start() {
            const Snapshot& s = *clip.match;
            const ClipSettings settings = ClipExportSettings();
            clip.height = settings.size == 0 ? 720 : 1080;
            clip.width = clip.height * 16 / 9;
            clip.framesPerSecond = settings.rate == 0 ? 30 : 60;
            clip.hud = settings.hud;
            clip.frames = (std::max)(1, static_cast<int>(std::lround((clip.to - clip.from) * clip.framesPerSecond)));
            clip.next = 0;
            clip.fades = {};
            clip.settledAt = Clock::now();
            clip.viewFrom = ImGui::GetFrameCount() + 1;
            clip.grab = Grab::None;
            marks = {};
            clip.file = NewFile(s, clip.watching, clip.from);
            if (clip.file.empty()) {
                Fail("Windows has no Videos folder to save the clip in.");
                return;
            }

            if (!MakeGpu(clip.width, clip.height)) {
                Fail("The graphics card has no room for the clip's picture.");
                return;
            }

            clip.writer = VideoFile::Writer::Start(clip.file, {clip.width, clip.height, clip.framesPerSecond, BitsPerSecond(settings, clip.to - clip.from)});
            if (!clip.writer) {
                Fail("The video file could not be started.");
                return;
            }

            clip.stage = Stage::Preparing;
        }

        void Reset() {
            clip = {};
            ReleaseGpu();
        }

        float Progress() {
            constexpr float PreparingShare = 0.1f;
            if (clip.stage == Stage::Done) return 1;
            if (clip.stage == Stage::Preparing) return PreparingShare * static_cast<float>(clip.sample) / static_cast<float>(SampleCount());
            const int written = clip.writer ? clip.writer->FramesWritten() : 0;
            return PreparingShare + (1 - PreparingShare) * static_cast<float>(written) / static_cast<float>((std::max)(1, clip.frames));
        }

        std::string StatusText() {
            if (clip.paused) return "Paused while you play";
            if (clip.stage == Stage::Preparing) return *clip.loading ? clip.loading : "Loading the replay";
            if (clip.stage == Stage::Finishing) return "Finishing the file";
            const int written = clip.writer ? clip.writer->FramesWritten() : 0;
            return Tenths(static_cast<double>(written) / (std::max)(1, clip.framesPerSecond)) + " of " + Tenths(clip.to - clip.from) + " seconds";
        }

        void ProgressBar(ImVec2 at, float width) {
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            const float height = (std::max)(3.0f, std::round(ImGui::GetFontSize() * 0.32f));
            draw->AddRectFilled(at, {at.x + width, at.y + height}, UiColor::ScaleAlpha(Palette::Fill, alpha), height * 0.5f);
            const float done = width * std::clamp(Progress(), 0.0f, 1.0f);
            if (done >= height) draw->AddRectFilled(at, {at.x + done, at.y + height}, UiColor::ScaleAlpha(Palette::Accent, alpha), height * 0.5f);
        }

        std::string ViewText(const Snapshot& s) {
            const Player* watched = clip.watching ? PlayerById(s, clip.watching) : nullptr;
            return watched ? ChampionName(*watched) + "'s eyes" : std::string("Free camera");
        }

        // The sheet's picture: the moment under the handle last moved, as the clip will show it.
        void Preview(const Snapshot& s, bool hud, ImVec2 at, ImVec2 size) {
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            const ImVec2 end(at.x + size.x, at.y + size.y);
            draw->AddRectFilled(at, end, UiColor::ScaleAlpha(Palette::WindowBg, alpha), Metrics::ControlRounding);
            if (!ViewFree()) {
                draw->AddRect(at, end, UiColor::ScaleAlpha(Palette::Rim, alpha), Metrics::ControlRounding);
                return;
            }

            const ImVec2 scale = ImGui::GetIO().DisplayFramebufferScale;
            const ImVec2 pixels(std::floor(size.x * scale.x), std::floor(size.y * scale.y));
            TakeClipPicture(s, clip.previewAt, clip.fades, hud);
            KillcamLayer::Hide();
            auto frame = DrawFightView(s, clip.picture, pixels);
            if (frame.status == FightView::Status::Ready || frame.loadedOpacity > 0) PreloadMatch(s, clip.fight, FightView::EyeOf(clip.picture.camera), clip.previewAt, true);
            frame.loaded = EasedLoaded(frame.loaded);
            if (frame.status == FightView::Status::Failed) {
                CenterText(at.x, size.x, at.y + (size.y - ImGui::GetTextLineHeight()) * 0.5f, frame.error, Palette::TextMuted);
            } else if (frame.status != FightView::Status::Ready) {
                LoadingWithNoPicture(at, size, frame);
            } else {
                draw->PushClipRect(at, end, true);
                PictureWithHud(s, frame.texture, pixels, at, size, Metrics::ControlRounding, hud);
                LoadingOverPicture(at, size, frame);
                draw->PopClipRect();
            }

            draw->AddRect(at, end, UiColor::ScaleAlpha(Palette::Rim, alpha), Metrics::ControlRounding);
        }

        // The stretch of the match around the clip, with a handle at each end of it. Dragging between them moves both, and
        // dragging past an end of the bar brings more of the match into it.
        void RangeBar(const Snapshot& s, float width) {
            auto* draw = ImGui::GetWindowDrawList();
            const auto& io = ImGui::GetIO();
            const float font = ImGui::GetFontSize(), alpha = ImGui::GetStyle().Alpha;
            const float height = std::round(font * 2.0f), inset = std::round(font * 0.5f);
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const float left = at.x + inset, right = at.x + width - inset, trackWidth = (std::max)(1.0f, right - left);
            const auto [matchFrom, matchTo] = FightWindow(clip.fight);
            const auto place = [&](double time) { return left + trackWidth * static_cast<float>((time - clip.windowFrom) / (std::max)(0.01, clip.windowTo - clip.windowFrom)); };
            const auto timeAt = [&](float x) { return clip.windowFrom + (clip.windowTo - clip.windowFrom) * static_cast<double>((x - left) / trackWidth); };

            ImGui::InvisibleButton("##range", {width, height});
            const bool hovered = ImGui::IsItemHovered(), active = ImGui::IsItemActive();
            const float mouse = io.MousePos.x, reach = font * 0.7f;
            const float startX = place(clip.from), endX = place(clip.to);
            const bool nearStart = std::abs(mouse - startX) <= reach && std::abs(mouse - startX) <= std::abs(mouse - endX);
            const bool nearEnd = !nearStart && std::abs(mouse - endX) <= reach;
            if (ImGui::IsItemActivated()) {
                const bool between = mouse > startX && mouse < endX;
                clip.grab = nearStart ? Grab::Start : nearEnd ? Grab::End : between ? Grab::Both : mouse < startX ? Grab::Start : Grab::End;
                clip.grabbedAt = timeAt(mouse) - clip.from;
            }
            if (!active) clip.grab = Grab::None;

            if (active) {
                const double time = timeAt(mouse), length = clip.to - clip.from;
                if (clip.grab == Grab::Start) {
                    clip.from = std::clamp(time, (std::max)(matchFrom, clip.to - LongestSeconds), clip.to - ShortestSeconds);
                } else if (clip.grab == Grab::End) {
                    clip.to = std::clamp(time, clip.from + ShortestSeconds, (std::min)(matchTo, clip.from + LongestSeconds));
                } else {
                    clip.from = std::clamp(time - clip.grabbedAt, matchFrom, (std::max)(matchFrom, matchTo - length));
                    clip.to = clip.from + length;
                }

                clip.previewAt = clip.grab == Grab::End ? clip.to : clip.from;
                constexpr double WidenedASecond = 0.6;
                const double widen = (clip.windowTo - clip.windowFrom) * WidenedASecond * io.DeltaTime;
                if (mouse < left) clip.windowFrom = (std::max)(matchFrom, clip.windowFrom - widen);
                if (mouse > right) clip.windowTo = (std::min)(matchTo, clip.windowTo + widen);
            }
            if (hovered || active) ImGui::SetMouseCursor(active ? (clip.grab == Grab::Both ? ImGuiMouseCursor_Hand : ImGuiMouseCursor_ResizeEW) : (nearStart || nearEnd) ? ImGuiMouseCursor_ResizeEW : ImGuiMouseCursor_Hand);
            if (active)
                UiWidgets::Tooltip(Moment(clip.previewAt).c_str());
            else if (hovered)
                UiWidgets::Tooltip(Moment(std::clamp(timeAt(mouse), clip.windowFrom, clip.windowTo)).c_str());

            const float middleY = std::round(at.y + height * 0.5f), half = std::round(font * 0.45f);
            const float top = middleY - half, bottom = middleY + half;
            draw->AddRectFilled({left, top}, {right, bottom}, UiColor::ScaleAlpha(Palette::Fill, alpha), Metrics::ControlRounding);
            const float bandFrom = place(clip.from), bandTo = place(clip.to);
            draw->AddRectFilled({bandFrom, top}, {bandTo, bottom}, UiColor::ScaleAlpha(Palette::Accent, alpha * 0.45f));
            draw->PushClipRect({left, top}, {right, bottom}, true);
            for (const FightEvent& event : clip.events) {
                if (event.kind != FightEventKind::Kill || event.at < clip.windowFrom || event.at > clip.windowTo) continue;
                const Player* killer = PlayerById(s, event.player);
                if (!killer) continue;
                const float x = std::round(place(event.at));
                draw->AddRectFilled({x - 1, top + 3}, {x + 1, bottom - 3}, UiColor::ScaleAlpha(TeamColor(s, *killer), alpha));
            }

            draw->PopClipRect();
            const float grip = (std::max)(2.0f, std::round(font * 0.16f)), over = std::round(font * 0.3f);
            for (const Grab end : {Grab::Start, Grab::End}) {
                const float x = std::round(end == Grab::Start ? bandFrom : bandTo);
                const bool lit = clip.grab == end || clip.grab == Grab::Both || (!active && hovered && (end == Grab::Start ? nearStart : nearEnd));
                draw->AddRectFilled({x - grip, top - over}, {x + grip, bottom + over}, UiColor::ScaleAlpha(lit ? Palette::AccentBright : Palette::Text, alpha), grip);
            }
        }

        void RangeText(float width) {
            constexpr float Scale = 0.89f;
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const std::string length = Tenths(clip.to - clip.from) + " seconds";
            const float lengthWidth = TextWidth(length, true, Scale) + 2;
            TextAt(at, width - lengthWidth - ImGui::GetFontSize(), Moment(clip.from) + " to " + Moment(clip.to), Palette::TextMuted, false, Scale);
            RightText(at.x + width, at.y, length, Palette::Text, true, Scale);
            ImGui::Dummy({width, ImGui::GetTextLineHeight() * Scale});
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

        void CancelChoosing() {
            // What was marked on the timeline follows the handles, so a second look starts where this one ended.
            if (clip.hadMarks) marks = {clip.from, clip.to};
            clip.sheetOpen = false;
        }

        void ChoosingContent() {
            const Snapshot& s = *clip.match;
            ClipSettings settings = ClipExportSettings();
            const float font = ImGui::GetFontSize();
            UiWidgets::BeginColumns("clip", 2, font * 19);
            const ImVec2 at = ImGui::GetCursorScreenPos(), size = PictureSize();
            Preview(s, settings.hud, at, size);
            ImGui::SetCursorScreenPos(at);
            ImGui::Dummy(size);
            RangeBar(s, size.x);
            RangeText(size.x);
            UiWidgets::NextColumn();

            const double seconds = clip.to - clip.from;
            UiWidgets::BeginSection();
            static constexpr const char* Sizes[] = {"720p", "1080p"};
            static constexpr const char* Rates[] = {"30", "60"};
            bool changed = UiWidgets::SegmentedRow("clipSize", "Size", Sizes, 2, &settings.size);
            changed |= UiWidgets::SegmentedRow("clipRate", "Frames a second", Rates, 2, &settings.rate);
            changed |= UiWidgets::SwitchRow("Game interface", &settings.hud, "Health bars, the kill feed and the ability row, as in the game. Off saves the picture alone.");
            changed |= UiWidgets::SwitchRow("Keep under 10 MB", &settings.underLimit, "Lowers the picture quality as far as the clip's length needs, for places that take no larger file.");
            const bool blurry = TooLongToKeepSmall(settings, seconds);
            UiWidgets::ValueRow("File size", ("About " + SizeText(BitsPerSecond(settings, seconds) / 8.0 * seconds)).c_str(), blurry ? "Too long to look good under 10 MB. A shorter clip or 720p looks better." : nullptr, blurry ? Palette::Warning : 0);
            UiWidgets::ValueRow("View", ViewText(s).c_str(), "Pick a player or move the camera on Replay before you export.");
            UiWidgets::ValueRow("Sound", "None", "Clips are saved without sound.");
            UiWidgets::EndSection();
            if (changed) SetClipExportSettings(settings);
            UiWidgets::EndColumns();

            const int pressed = Buttons({{"Cancel", UiWidgets::ButtonKind::Secondary}, {"Export clip", UiWidgets::ButtonKind::Primary}});
            if (pressed == 0) CancelChoosing();
            if (pressed == 1) Start();
        }

        // The clip's newest picture, or what it waits for before its first.
        void ClipPicture(ImVec2 at, ImVec2 size) {
            auto* draw = ImGui::GetWindowDrawList();
            const float alpha = ImGui::GetStyle().Alpha;
            const ImVec2 end(at.x + size.x, at.y + size.y);
            draw->AddRectFilled(at, end, UiColor::ScaleAlpha(Palette::WindowBg, alpha), Metrics::ControlRounding);
            if (clip.next > 0 && gpu.targetView)
                draw->AddImageRounded(D3D11Util::TextureIdOf(gpu.targetView.Get()), at, end, {0, 0}, {1, 1}, UiColor::ScaleAlpha(IM_COL32_WHITE, alpha), Metrics::ControlRounding);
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
            UiWidgets::ValueRow("Clip", (Moment(clip.from) + " to " + Moment(clip.to)).c_str());
            UiWidgets::ValueRow("Picture", PictureText().c_str());
            UiWidgets::EndSection();
            UiWidgets::EndColumns();

            const int pressed = Buttons({{"Cancel export", UiWidgets::ButtonKind::Danger}, {"Hide", UiWidgets::ButtonKind::Secondary}});
            if (clip.stage == Stage::Cancelled) return;
            if (pressed == 0) {
                clip.writer.reset();
                clip.stage = Stage::Cancelled;
                clip.sheetOpen = false;
            }
            if (pressed == 1) clip.sheetOpen = false;
        }

        void ShowInFolder() {
            const std::wstring select = L"/select,\"" + clip.file.wstring() + L"\"";
            ShellExecuteW(nullptr, L"open", L"explorer.exe", select.c_str(), nullptr, SW_SHOWNORMAL);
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
            UiWidgets::ValueRow("Length", (Tenths(static_cast<double>(clip.frames) / (std::max)(1, clip.framesPerSecond)) + " seconds").c_str());
            UiWidgets::ValueRow("Picture", PictureText().c_str());
            UiWidgets::ValueRow("File size", SizeText(static_cast<double>(clip.bytes)).c_str());
            UiWidgets::EndSection();
            UiWidgets::EndColumns();

            const int pressed = Buttons({{"Show in folder", UiWidgets::ButtonKind::Secondary}, {"Done", UiWidgets::ButtonKind::Primary}});
            if (pressed == 0) ShowInFolder();
            if (pressed == 1) clip.sheetOpen = false;
        }

        void FailedContent() {
            UiWidgets::Notice(UiWidgets::Tone::Warning, clip.error.c_str(), "Nothing was saved.");
            if (Buttons({{"Close", UiWidgets::ButtonKind::Primary}}) == 0) clip.sheetOpen = false;
        }

        const char* Title() {
            switch (clip.stage) {
                case Stage::Done:
                    return "Clip saved";
                case Stage::Failed:
                    return "Clip not saved";
                case Stage::Choosing:
                    return "Export clip";
                default:
                    return "Exporting clip";
            }
        }

        void Dismiss() {
            if (clip.stage == Stage::Choosing)
                CancelChoosing();
            else
                clip.sheetOpen = false;
        }

    } // namespace

    bool Offered() {
        return clipExport.load(std::memory_order_relaxed) && FightView::Supported();
    }

    const char* Unavailable(const Snapshot& s) {
        if (s.active || s.following) return "Clips can be saved once the match is over.";
        const auto& match = archived ? archived : liveMatch;
        if (match.get() != &s || !s.streams) return "This match's replay can't be saved as a clip.";
        // Drawing a clip takes the graphics card from the game.
        if (const auto live = Runtime::Read(); live && MatchBeingPlayed(*live)) return "Clips can be saved once your match is over.";
        return nullptr;
    }

    Marks Marked(const Snapshot& s) {
        return clipExport.load(std::memory_order_relaxed) && markedMatch == KeyOf(s) ? marks : Marks{};
    }

    void MarkStart(const Snapshot& s, double clock) {
        if (markedMatch != KeyOf(s)) marks = {};
        markedMatch = KeyOf(s);
        // Marked again where it is, a mark goes.
        if (marks.start && std::abs(*marks.start - clock) < SameMoment)
            marks.start.reset();
        else
            marks.start = clock;
        if (marks.start && marks.end && *marks.end <= clock) marks.end.reset();
        UiFeedback::Play(UiFeedback::Sound::Click);
    }

    void MarkEnd(const Snapshot& s, double clock) {
        if (markedMatch != KeyOf(s)) marks = {};
        markedMatch = KeyOf(s);
        if (marks.end && std::abs(*marks.end - clock) < SameMoment)
            marks.end.reset();
        else
            marks.end = clock;
        if (marks.start && marks.end && *marks.start >= clock) marks.start.reset();
        UiFeedback::Play(UiFeedback::Sound::Click);
    }

    void Suggest(const Snapshot& s, double from, double to, int watching) {
        if (clipExport.load(std::memory_order_relaxed)) suggested = {KeyOf(s), from, to, watching};
    }

    void Open(const Snapshot& s) {
        // Around the clock: mostly what was just watched.
        constexpr double Before = 10;
        constexpr double After = 5;
        constexpr double FromOneMark = 15;
        constexpr double SuggestionSlack = 1;
        const Marks marked = Marked(s);
        double from = fightClock - Before;
        double to = fightClock + After;
        int watching = fightWatching;
        if (marked.start && marked.end) {
            from = *marked.start;
            to = *marked.end;
        } else if (marked.start) {
            from = *marked.start;
            to = fightClock >= from + ShortestSeconds ? fightClock : from + FromOneMark;
        } else if (marked.end) {
            to = *marked.end;
            from = fightClock <= to - ShortestSeconds ? fightClock : to - FromOneMark;
        } else if (suggested.match == KeyOf(s) && fightClock >= suggested.from - SuggestionSlack && fightClock <= suggested.to + SuggestionSlack) {
            from = suggested.from;
            to = suggested.to;
            watching = suggested.watching;
        }

        Open(s, from, to, watching);
        if (clip.stage == Stage::Choosing) clip.hadMarks = marked.start || marked.end;
    }

    void Open(const Snapshot& s, double from, double to, int watching) {
        if (clip.stage != Stage::Idle) {
            // One clip at a time: the one in the making shows, or what became of it.
            if (clip.stage != Stage::Cancelled) clip.sheetOpen = true;
            return;
        }

        if (Unavailable(s)) return;
        clip.match = archived ? archived : liveMatch;
        clip.fight = WholeMatch(s);
        clip.sheetOpen = true;
        fightPlaying = false;
        LeaveFullscreen();
        UiFeedback::Play(UiFeedback::Sound::Click);
        const auto [matchFrom, matchTo] = FightWindow(clip.fight);
        if (matchTo - matchFrom < ShortestSeconds || !FightHasHeight(s, clip.fight)) {
            Fail("This match's replay can't be shown in 3D, so there is no picture to save.");
            return;
        }

        clip.events = FightEvents(s, clip.fight);
        clip.from = std::clamp(from, matchFrom, matchTo - ShortestSeconds);
        clip.to = std::clamp(to, clip.from + ShortestSeconds, (std::min)(matchTo, clip.from + LongestSeconds));
        clip.watching = PlayerById(s, watching) ? watching : 0;
        clip.camera = fightCamera;
        clip.camera.fieldOfView = FreeFieldOfView();
        // Room either side to move the ends into.
        const double around = std::clamp(clip.to - clip.from, 10.0, 60.0);
        clip.windowFrom = (std::max)(matchFrom, clip.from - around);
        clip.windowTo = (std::min)(matchTo, clip.to + around);
        clip.previewAt = clip.from;
        clip.viewFrom = ImGui::GetFrameCount() + 1;
        clip.stage = Stage::Choosing;
    }

    void Sheet() {
        if (clip.stage == Stage::Idle) return;
        if (!SetupSheet::Begin("clipExport", clip.sheetOpen, Title(), std::round(ImGui::GetFontSize() * 58.0f))) {
            // Closed and faded out: nothing this frame draws the clip's picture any more.
            if (!clip.sheetOpen && !Working()) Reset();
            return;
        }

        if (clip.sheetOpen && !ImGui::GetIO().WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) Dismiss();
        switch (clip.stage) {
            case Stage::Choosing:
                ChoosingContent();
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
        return clip.stage == Stage::Choosing || Rendering();
    }

    void Panel(ImVec2 at, ImVec2 size) {
        auto* draw = ImGui::GetWindowDrawList();
        const float alpha = ImGui::GetStyle().Alpha, font = ImGui::GetFontSize(), line = ImGui::GetTextLineHeight(), frame = ImGui::GetFrameHeight();
        draw->AddRectFilled(at, {at.x + size.x, at.y + size.y}, UiColor::ScaleAlpha(Palette::WindowBg, alpha), Metrics::ControlRounding);
        ImGui::SetCursorScreenPos(at);
        ImGui::Dummy(size);
        if (!Rendering()) return;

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
        return Working() && !ViewTaken();
    }

    void Step() {
        if (!Working() || ImGui::GetFrameCount() < clip.viewFrom) return;
        clip.paused = ViewTaken();
        if (clip.paused) return;
        if (clip.writer->CurrentState() == VideoFile::State::Failed) {
            Fail("Windows could not write the video file.");
            return;
        }

        const Snapshot& s = *clip.match;
        const Snapshot* const shown = std::exchange(shownMatch, &s);
        ReadBack();
        if (clip.stage == Stage::Preparing)
            Prepare(s);
        else if (clip.stage == Stage::Drawing)
            DrawNext(s);
        else if (clip.stage == Stage::Finishing)
            Finish();
        shownMatch = shown;
    }

} // namespace MatchLedger::Ui::Detail::ClipExport
