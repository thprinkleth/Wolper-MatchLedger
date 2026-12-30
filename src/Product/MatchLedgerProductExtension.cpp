#include <array>
#include <atomic>
#include <cstdint>

#include "Audio/MatchLedgerSoundPlayer.h"
#include "FightView/MatchLedgerFightView.h"
#include "FightView/MatchLedgerKillcamLayer.h"
#include "Product/MatchLedgerRuntime.h"
#include "Support/MatchLedgerFightProbe.h"
#include "Ui/MatchLedgerUi.h"
#include "Ui/MatchLedgerUiKeys.h"
#include "src/Game/GameContext.h"
#include "src/Overlay/UiWidgets.h"
#include "src/Runtime/BuildConfig.h"
#include "src/Runtime/ProductExtension.h"
#include "src/Runtime/ProductUiSupport.h"
#include "src/Settings/Settings.h"
#include "src/State/OverlayState.h"

namespace {
    namespace Keys = MatchLedger::Ui::Keys;

    std::atomic<HWND> hostWindow{nullptr};

    bool HandleWndProc(UINT message, WPARAM wParam, LPARAM lParam) {
        return MatchLedger::Ui::ConsumeFlyingInput(message, wParam, lParam, hostWindow.load(std::memory_order_relaxed));
    }

    void OnFrameUpdate(const ProductFrameUpdate* frame) {
        hostWindow.store(frame->hostWindow, std::memory_order_relaxed);
        ProductRuntimeContext::Update update;
        if (!ProductRuntimeContext::BeginUpdate(*frame, &update)) return;

        MatchLedger::KillcamLayer::OnGameFrame();
        if (ProductRuntimeContext::ConsumeMenuClosed()) SaveSettings();
        MatchLedger::Runtime::Update(update, frame->hostWindow);
    }

    bool FirstTickThisFrame() noexcept {
        if (!GameContext::FrameCounterAddr) return true;
        static std::atomic<std::uint64_t> lastFrame{~0ull};
        const std::uint64_t frame = *reinterpret_cast<const volatile std::uint64_t*>(GameContext::FrameCounterAddr);
        if (frame == lastFrame.load(std::memory_order_relaxed)) return false;
        lastFrame.store(frame, std::memory_order_relaxed);
        return true;
    }

    void OnGameTick() {
        if (!FirstTickThisFrame()) return;
        MatchLedger::Runtime::Tick();
        MatchLedger::SoundPlayer::OnGameTick();
    }

    std::uint32_t Render(ImGuiContext* context, int accent, ImGuiMemAllocFunc allocate, ImGuiMemFreeFunc free, void* data) {
        if (!context) return 0;
        ProductUiSupport::ImGuiHostContext host(context, accent, allocate, free, data);
        MatchLedger::FightProbe::Timed fightProbePage(MatchLedger::FightProbe::Current().page);

        ImGui::PushID("MatchLedger");
        const bool closeMenu = MatchLedger::Ui::Render();
        ImGui::PopID();
        return ProductExtension::Rendered | ProductExtension::WidePage | (closeMenu ? ProductExtension::CloseMenu : 0);
    }

    std::uint32_t RenderKeybinds(ImGuiContext* context, int accent, ImGuiMemAllocFunc allocate, ImGuiMemFreeFunc free, void* data) {
        if (!context) return 0;
        ProductUiSupport::ImGuiHostContext host(context, accent, allocate, free, data);
        ImGui::PushID("MatchLedgerBinds");
        const auto row = [](const char* label, int action, const char* help = nullptr) { UiWidgets::KeybindRow(label, Keys::SettingName(action), Keys::Binding(action), help, UiWidgets::HotkeyKind::Page); };
        UiWidgets::BeginSection("Replay");
        row("Play or pause", Keys::PlayPause);
        row("Jump back", Keys::PreviousMoment, "To the kill, fight or round before this moment.");
        row("Jump ahead", Keys::NextMoment, "To the next kill, fight or round.");
        row("Slow down", Keys::Slower, "One step slower with each press, down to 0.25x.");
        row("Fast forward", Keys::Faster, "One step faster with each press, up to 4x.");
        row("Photo mode", Keys::PhotoMode, "Pauses and clears the screen for a picture. Press it again to leave.");
        UiWidgets::EndSection();
        UiWidgets::BeginSection("Replay camera");
        row("Fly forward", Keys::FlyForward);
        row("Fly back", Keys::FlyBack);
        row("Fly left", Keys::FlyLeft);
        row("Fly right", Keys::FlyRight);
        row("Fly up", Keys::FlyUp);
        row("Fly down", Keys::FlyDown);
        row("Fly faster while held", Keys::FlyFaster);
        row("Fly slower while held", Keys::FlySlower);
        UiWidgets::EndSection();
        UiWidgets::BeginSection("Watch a player", "Shows the replay in full screen through a player's eyes. Their keys are on the cards at the top of the replay.");
        const auto team = [](const char* label, const std::array<const char*, Keys::WatchedPerTeam>& players, int first) {
            std::array<UiWidgets::KeySlot, Keys::WatchedPerTeam> slots{};
            for (std::size_t place = 0; place < slots.size(); ++place)
                slots[place] = {players[place], &Keys::Binding(first + static_cast<int>(place))};
            UiWidgets::KeybindsRow(label, Keys::SettingName(first), slots.data(), static_cast<int>(slots.size()), UiWidgets::HotkeyKind::Page);
        };
        team("Left team", {"Watch left player 1", "Watch left player 2", "Watch left player 3", "Watch left player 4", "Watch left player 5"}, Keys::WatchFirst);
        team("Right team", {"Watch right player 1", "Watch right player 2", "Watch right player 3", "Watch right player 4", "Watch right player 5"}, Keys::WatchFirst + Keys::WatchedPerTeam);
        row("Back to the free camera", Keys::LeaveEyes);
        UiWidgets::EndSection();
        ImGui::PopID();
        return ProductUiSupport::RebindResult();
    }

    void RenderOverlay(ImGuiContext* context, ImGuiMemAllocFunc allocate, ImGuiMemFreeFunc free, void* data, bool) {
        if (!context) return;
        ProductUiSupport::ImGuiHostContext host(context, allocate, free, data);
        MatchLedger::Ui::RenderOverlays();
        ProductExtension::SetWorldViewReplaced(BuildConfig::ProductFlag, MatchLedger::Ui::ReplacesWorldView());
    }

    void OnPresent(const ProductPresentFrame* frame) {
        const bool killcam = MatchLedger::Ui::ShowKillcam();
        MatchLedger::KillcamLayer::OnPresent(*frame, killcam || MatchLedger::Ui::ShowPlayOfTheRound() || MatchLedger::Ui::ShowPlayOfTheGame(), killcam);
        MatchLedger::Ui::KeepKillcamReady();
        ProductExtension::SetWorldViewReplaced(BuildConfig::ProductFlag, MatchLedger::Ui::ReplacesWorldView());
        MatchLedger::FightView::OnPresent();
        MatchLedger::SoundPlayer::OnPresent();
        MatchLedger::Ui::RefreshCursorWhenHidingChanges(hostWindow.load(std::memory_order_relaxed));
        if constexpr (MatchLedger::FightProbe::Enabled) {
            MatchLedger::FightProbe::EndFrame(hostWindow.load(std::memory_order_relaxed), overlayState.menuOpen.load(std::memory_order_acquire), MatchLedger::Ui::FlyingCaptureInput());
        }
    }

    void Glyph(ImDrawList* draw, ImVec2 center, float size, ImU32 color) {
        if (!draw) return;
        for (int i = 0; i < 3; ++i) {
            const float x = center.x + (i - 1) * size * 0.55f;
            draw->AddLine({x, center.y + size * 0.65f}, {x, center.y + size * (0.1f - 0.35f * i)}, color, 2.0f);
        }
    }

    const ProductExtensionApi api{
        .structSize = sizeof(ProductExtensionApi),
        .apiVersion = ProductExtension::ApiVersion,
        .productFlag = BuildConfig::ProductFlag,
        .tabId = BuildConfig::ProductTab,
        .tabLabel = "Match Ledger",
        .drawRailGlyph = Glyph,
        .isReady = ProductRuntimeContext::IsReady,
        .onFrameUpdate = OnFrameUpdate,
        .onGameTick = OnGameTick,
        .onPresent = OnPresent,
        .onResize = MatchLedger::KillcamLayer::OnResize,
        .handleWndProc = HandleWndProc,
        .shouldRenderOverlay = MatchLedger::Ui::OverlaysWanted,
        .shouldCaptureInput = MatchLedger::Ui::FlyingCaptureInput,
        .renderOverlay = RenderOverlay,
        .renderTab = Render,
        .renderKeybinds = RenderKeybinds,
    };

} // namespace

namespace MatchLedger {

    void RegisterSettings();

    void RegisterExtension() {
        RegisterSettings();
        ProductExtension::RegisterBuiltIn(&api);
    }

} // namespace MatchLedger
