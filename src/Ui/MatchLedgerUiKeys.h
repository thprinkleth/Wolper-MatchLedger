#pragma once

#include <string>

// The keys that work the replay, which the player chooses on the Keybinds page.
namespace MatchLedger::Ui::Keys {
    enum Action : int {
        // The player bar's.
        PlayPause,
        PreviousMoment,
        NextMoment,
        Slower,
        Faster,
        PhotoMode,
        // The camera's.
        FlyForward,
        FlyBack,
        FlyLeft,
        FlyRight,
        FlyUp,
        FlyDown,
        FlyFaster,
        FlySlower,
        LeaveEyes,
        // The players of the left team and then of the right one, in the order their cards stand in.
        WatchFirst,
    };
    inline constexpr int WatchedPerTeam = 5;
    inline constexpr int Count = WatchFirst + WatchedPerTeam * 2;

    int& Binding(int action);
    void Reset();
    const char* SettingName(int action);

    // Menu thread. A key that was already down when the replay came up is held, but not pressed.
    bool Pressed(int action);
    bool Held(int action);

    // Any thread. Whether a virtual-key code from a window message is one of these actions' keys.
    bool Has(int first, int last, int key);

    // "Play (Space)", or the text alone while the action has no key.
    std::string Tip(const char* text, int action);
    // "P for photo mode", or nothing while the action has no key.
    std::string Hint(int action, const char* does);
    // "WASD, Q/E to fly".
    std::string FlyHint();
} // namespace MatchLedger::Ui::Keys
