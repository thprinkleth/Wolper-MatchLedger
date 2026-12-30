#include "Product/MatchLedgerRuntime.h"

#include <emscripten/html5.h>

#include <cmath>

#include "src/Game/UpkTool.h"

// The browser viewer's side of Runtime: no game runs here, so nothing is live or recorded, and the canvas stands in
// for the game's window.
namespace MatchLedger::Runtime {
    namespace {
        constexpr const char* Canvas = "#canvas";

        // Mouse movement while the pointer is locked to the canvas, since the last ReturnCursor.
        int movedX = 0;
        int movedY = 0;

        EM_BOOL OnMouseMove(int, const EmscriptenMouseEvent* event, void*) {
            movedX += event->movementX;
            movedY += event->movementY;
            return EM_FALSE;
        }

        EM_BOOL OnMouseUp(int, const EmscriptenMouseEvent* event, void*) {
            if (event->buttons == 0) emscripten_exit_pointerlock();
            return EM_FALSE;
        }
    } // namespace

    std::shared_ptr<const Snapshot> Read() {
        return nullptr;
    }

    std::shared_ptr<const Snapshot> Upcoming() {
        return nullptr;
    }

    void SetRecording(bool) {}

    bool Recording() {
        return false;
    }

    int GameHealFeedMode() {
        return 0;
    }

    std::filesystem::path CookedFolder() {
        return UpkTool::CookedFolder();
    }

    bool GameWindowFocused() {
        return true;
    }

    // The pointer is locked to the canvas while a button is held, so movement never meets the screen's edges.
    void HoldCursorHere() {
        static const bool listening = [] {
            emscripten_set_mousemove_callback(EMSCRIPTEN_EVENT_TARGET_DOCUMENT, nullptr, EM_FALSE, OnMouseMove);
            emscripten_set_mouseup_callback(EMSCRIPTEN_EVENT_TARGET_DOCUMENT, nullptr, EM_FALSE, OnMouseUp);
            return true;
        }();
        (void)listening;
        movedX = 0;
        movedY = 0;
        emscripten_request_pointerlock(Canvas, EM_TRUE);
    }

    std::pair<int, int> ReturnCursor() {
        EmscriptenPointerlockChangeEvent lock{};
        if (emscripten_get_pointerlock_status(&lock) != EMSCRIPTEN_RESULT_SUCCESS || !lock.isActive) return {0, 0};
        const std::pair<int, int> moved{movedX, movedY};
        movedX = 0;
        movedY = 0;
        return moved;
    }

    std::pair<int, int> GameWindowSize() {
        double width = 0, height = 0;
        emscripten_get_element_css_size(Canvas, &width, &height);
        const double ratio = emscripten_get_device_pixel_ratio();
        return {static_cast<int>(std::lround(width * ratio)), static_cast<int>(std::lround(height * ratio))};
    }
} // namespace MatchLedger::Runtime
