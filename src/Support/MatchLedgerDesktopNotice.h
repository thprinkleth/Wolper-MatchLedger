#pragma once

#include <windows.h>

#include <functional>
#include <string>

// For a player who is in another window. Windows only.
namespace MatchLedger::DesktopNotice {

    // Has Windows show a notification under the game's icon, and the game's taskbar button flash until the player is
    // back. `clicked` is called on a thread of its own if the notification is.
    void Show(HWND game, std::wstring title, std::wstring text, std::function<void()> clicked);

} // namespace MatchLedger::DesktopNotice
