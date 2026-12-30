#include "Ui/MatchLedgerUiKeys.h"

#include <initializer_list>

#include "Product/MatchLedgerRuntime.h"
#include "ext/imgui/imgui.h"
#include "src/Input/InputBinding.h"

namespace MatchLedger::Ui::Keys {
    namespace {
        struct Key {
            const char* setting;
            int standard;
        };

        constexpr std::array<Key, Count> keys{{
            {"matchLedgerPlayPause", VK_SPACE}, {"matchLedgerPreviousMoment", VK_LEFT}, {"matchLedgerNextMoment", VK_RIGHT},  {"matchLedgerSlower", VK_OEM_MINUS}, {"matchLedgerFaster", VK_OEM_PLUS}, {"matchLedgerPhotoMode", 'P'},  {"matchLedgerFlyForward", 'W'}, {"matchLedgerFlyBack", 'S'},    {"matchLedgerFlyLeft", 'A'},    {"matchLedgerFlyRight", 'D'},    {"matchLedgerFlyUp", 'E'},
            {"matchLedgerFlyDown", 'Q'},        {"matchLedgerFlyFaster", VK_SHIFT},     {"matchLedgerFlySlower", VK_CONTROL}, {"matchLedgerLeaveEyes", 'F'},       {"matchLedgerWatchLeft1", '1'},     {"matchLedgerWatchLeft2", '2'}, {"matchLedgerWatchLeft3", '3'}, {"matchLedgerWatchLeft4", '4'}, {"matchLedgerWatchLeft5", '5'}, {"matchLedgerWatchRight1", '6'}, {"matchLedgerWatchRight2", '7'},
            {"matchLedgerWatchRight3", '8'},    {"matchLedgerWatchRight4", '9'},        {"matchLedgerWatchRight5", '0'},
        }};

        std::array<int, Count> StandardBindings() {
            std::array<int, Count> standard{};
            for (std::size_t action = 0; action < keys.size(); ++action)
                standard[action] = keys[action].standard;
            return standard;
        }

        std::array<int, Count> bindings = StandardBindings();

        struct KeyState {
            int frame = -2;
            std::array<bool, Count> down{};
            std::array<bool, Count> before{};
        };

        const KeyState& State() {
            static KeyState state;
            const int frame = ImGui::GetFrameCount();
            if (state.frame == frame) return state;
            const bool goesOn = state.frame == frame - 1;
            state.frame = frame;
            state.before = state.down;
            const bool focused = Runtime::GameWindowFocused();
            for (std::size_t action = 0; action < bindings.size(); ++action)
                state.down[action] = focused && InputBinding::IsDown(bindings[action]);
            if (!goesOn) state.before = state.down;
            return state;
        }

        std::string Names(std::initializer_list<int> actions, const char* between) {
            std::string names;
            for (const int action : actions) {
                const int binding = Binding(action);
                if (binding == InputBinding::Unbound) continue;
                if (!names.empty()) names += between;
                names += InputBinding::Name(binding);
            }
            return names;
        }
    } // namespace

    int& Binding(int action) {
        return bindings[static_cast<std::size_t>(action)];
    }

    void Reset() {
        bindings = StandardBindings();
    }

    const char* SettingName(int action) {
        return keys[static_cast<std::size_t>(action)].setting;
    }

    bool Pressed(int action) {
        const KeyState& state = State();
        return state.down[static_cast<std::size_t>(action)] && !state.before[static_cast<std::size_t>(action)];
    }

    bool Held(int action) {
        return State().down[static_cast<std::size_t>(action)];
    }

    bool Has(int first, int last, int key) {
        const int modifier = InputBinding::ModifierOf(key);
        for (int action = first; action <= last; ++action) {
            const int binding = Binding(action), bound = InputBinding::KeyOf(binding), with = InputBinding::ModifiersOf(binding);
            // Messages name Shift, Ctrl and Alt without their side.
            if (modifier ? InputBinding::ModifierOf(bound) != modifier : bound != key) continue;
            if (!with || (InputBinding::HeldModifiers() & with) == with) return true;
        }
        return false;
    }

    std::string Tip(const char* text, int action) {
        return InputBinding::WithKey(text, Binding(action));
    }

    std::string Hint(int action, const char* does) {
        const std::string name = Names({action}, "");
        return name.empty() ? name : name + does;
    }

    std::string FlyHint() {
        static constexpr std::initializer_list<int> Level{FlyForward, FlyLeft, FlyBack, FlyRight};
        std::string along = Names(Level, "");
        // Only single letters can be read without anything between them.
        if (along.size() != Level.size()) along = Names(Level, "/");
        const std::string height = Names({FlyDown, FlyUp}, "/");
        if (along.empty() && height.empty()) return {};
        return along + (along.empty() || height.empty() ? "" : ", ") + height + " to fly";
    }
} // namespace MatchLedger::Ui::Keys
