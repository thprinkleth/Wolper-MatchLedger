#include "Support/MatchLedgerDesktopNotice.h"

#include <shellapi.h>

#include <utility>

#include "Support/MatchLedgerWorker.h"

namespace MatchLedger::DesktopNotice {

    namespace {
        constexpr UINT IconMessage = WM_APP;

        // Ends its thread's message loop once the notification is gone, with 1 if it was clicked.
        LRESULT CALLBACK OnMessage(HWND window, UINT message, WPARAM first, LPARAM second) {
            if (message == IconMessage && (second == NIN_BALLOONUSERCLICK || second == NIN_BALLOONTIMEOUT || second == NIN_BALLOONHIDE)) PostQuitMessage(second == NIN_BALLOONUSERCLICK);
            if (message == WM_TIMER) PostQuitMessage(0);
            return DefWindowProcW(window, message, first, second);
        }

        // Shows the notification until it goes by itself or is clicked. Taking its icon away takes it away as well.
        bool Clicked(HICON icon, const std::wstring& title, const std::wstring& text) {
            constexpr UINT LongestMilliseconds = 60'000;
            const HWND window = CreateWindowExW(0, L"STATIC", nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
            if (!window) return false;
            SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&OnMessage));

            NOTIFYICONDATAW shown{.cbSize = sizeof(shown), .hWnd = window, .uFlags = NIF_MESSAGE | NIF_ICON | NIF_INFO, .uCallbackMessage = IconMessage, .hIcon = icon};
            wcsncpy_s(shown.szInfoTitle, title.c_str(), _TRUNCATE);
            wcsncpy_s(shown.szInfo, text.c_str(), _TRUNCATE);
            shown.dwInfoFlags = NIIF_USER | NIIF_LARGE_ICON;
            shown.hBalloonIcon = icon;
            MSG message{};
            if (Shell_NotifyIconW(NIM_ADD, &shown)) {
                SetTimer(window, 1, LongestMilliseconds, nullptr);
                while (GetMessageW(&message, nullptr, 0, 0) > 0)
                    DispatchMessageW(&message);
                Shell_NotifyIconW(NIM_DELETE, &shown);
            }
            DestroyWindow(window);
            return message.wParam == 1;
        }
    } // namespace

    void Show(HWND game, std::wstring title, std::wstring text, std::function<void()> clicked) {
        FLASHWINFO flash{sizeof(flash), game, FLASHW_TRAY | FLASHW_TIMERNOFG, 0, 0};
        FlashWindowEx(&flash);

        auto* const icon = reinterpret_cast<HICON>(GetClassLongPtrW(game, GCLP_HICON));
        bool running = false;
        LaunchPinnedWorker(
            running,
            [icon, title = std::move(title), text = std::move(text), clicked = std::move(clicked)] {
                if (Clicked(icon, title, text)) clicked();
            },
            NormalPriority);
    }

} // namespace MatchLedger::DesktopNotice
