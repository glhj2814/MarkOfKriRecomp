// Controls for the Mark of Kri PC port: see include/runtime/mok_controls.h.

#include "runtime/mok_controls.h"
#include "runtime/mok_addons.h"
#include "runtime/mok_glyphs.h"
#include "runtime/mok_modern_camera.h"
#include "runtime/mok_pad_direct.h"

#include "raylib.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

namespace mokctl
{
namespace
{
    using Clock = std::chrono::steady_clock;

    // ---------------------------------------------------------------------------------------
    // Keyboard keys: raylib code, pc_settings.ini name, name shown in the menu (the game's menu
    // font has capitals, digits and a little punctuation, so symbols are spelled out).
    // ---------------------------------------------------------------------------------------
    struct KeyName
    {
        int code;
        const char *ini;
        const char *shown;
    };
    const KeyName kKeyNames[] = {
        {KEY_A, "A", "A"}, {KEY_B, "B", "B"}, {KEY_C, "C", "C"}, {KEY_D, "D", "D"}, {KEY_E, "E", "E"},
        {KEY_F, "F", "F"}, {KEY_G, "G", "G"}, {KEY_H, "H", "H"}, {KEY_I, "I", "I"}, {KEY_J, "J", "J"},
        {KEY_K, "K", "K"}, {KEY_L, "L", "L"}, {KEY_M, "M", "M"}, {KEY_N, "N", "N"}, {KEY_O, "O", "O"},
        {KEY_P, "P", "P"}, {KEY_Q, "Q", "Q"}, {KEY_R, "R", "R"}, {KEY_S, "S", "S"}, {KEY_T, "T", "T"},
        {KEY_U, "U", "U"}, {KEY_V, "V", "V"}, {KEY_W, "W", "W"}, {KEY_X, "X", "X"}, {KEY_Y, "Y", "Y"},
        {KEY_Z, "Z", "Z"},
        {KEY_ZERO, "0", "0"}, {KEY_ONE, "1", "1"}, {KEY_TWO, "2", "2"}, {KEY_THREE, "3", "3"}, {KEY_FOUR, "4", "4"},
        {KEY_FIVE, "5", "5"}, {KEY_SIX, "6", "6"}, {KEY_SEVEN, "7", "7"}, {KEY_EIGHT, "8", "8"}, {KEY_NINE, "9", "9"},
        {KEY_SPACE, "SPACE", "SPACE"},
        {KEY_ESCAPE, "ESCAPE", "ESC"},
        {KEY_ENTER, "ENTER", "ENTER"},
        {KEY_TAB, "TAB", "TAB"},
        {KEY_BACKSPACE, "BACKSPACE", "BACKSPACE"},
        {KEY_INSERT, "INSERT", "INSERT"},
        {KEY_DELETE, "DELETE", "DELETE"},
        {KEY_RIGHT, "RIGHT", "RIGHT"},
        {KEY_LEFT, "LEFT", "LEFT"},
        {KEY_DOWN, "DOWN", "DOWN"},
        {KEY_UP, "UP", "UP"},
        {KEY_PAGE_UP, "PAGE_UP", "PAGE UP"},
        {KEY_PAGE_DOWN, "PAGE_DOWN", "PAGE DOWN"},
        {KEY_HOME, "HOME", "HOME"},
        {KEY_END, "END", "END"},
        {KEY_CAPS_LOCK, "CAPS_LOCK", "CAPS LOCK"},
        {KEY_SCROLL_LOCK, "SCROLL_LOCK", "SCROLL LK"},
        {KEY_NUM_LOCK, "NUM_LOCK", "NUM LOCK"},
        {KEY_PAUSE, "PAUSE", "PAUSE"},
        {KEY_F1, "F1", "F1"}, {KEY_F2, "F2", "F2"}, {KEY_F3, "F3", "F3"}, {KEY_F4, "F4", "F4"},
        {KEY_F5, "F5", "F5"}, {KEY_F6, "F6", "F6"}, {KEY_F7, "F7", "F7"}, {KEY_F8, "F8", "F8"},
        {KEY_F9, "F9", "F9"}, {KEY_F10, "F10", "F10"}, {KEY_F11, "F11", "F11"}, {KEY_F12, "F12", "F12"},
        {KEY_LEFT_SHIFT, "LEFT_SHIFT", "L SHIFT"},
        {KEY_LEFT_CONTROL, "LEFT_CONTROL", "L CTRL"},
        {KEY_LEFT_ALT, "LEFT_ALT", "L ALT"},
        {KEY_RIGHT_SHIFT, "RIGHT_SHIFT", "R SHIFT"},
        {KEY_RIGHT_CONTROL, "RIGHT_CONTROL", "R CTRL"},
        {KEY_RIGHT_ALT, "RIGHT_ALT", "R ALT"},
        {KEY_KB_MENU, "MENU", "MENU KEY"},
        {KEY_KP_0, "KP_0", "NUM 0"}, {KEY_KP_1, "KP_1", "NUM 1"}, {KEY_KP_2, "KP_2", "NUM 2"},
        {KEY_KP_3, "KP_3", "NUM 3"}, {KEY_KP_4, "KP_4", "NUM 4"}, {KEY_KP_5, "KP_5", "NUM 5"},
        {KEY_KP_6, "KP_6", "NUM 6"}, {KEY_KP_7, "KP_7", "NUM 7"}, {KEY_KP_8, "KP_8", "NUM 8"},
        {KEY_KP_9, "KP_9", "NUM 9"},
        {KEY_KP_DECIMAL, "KP_DECIMAL", "NUM ."},
        {KEY_KP_DIVIDE, "KP_DIVIDE", "NUM DIV"},
        {KEY_KP_MULTIPLY, "KP_MULTIPLY", "NUM MUL"},
        {KEY_KP_SUBTRACT, "KP_SUBTRACT", "NUM -"},
        {KEY_KP_ADD, "KP_ADD", "NUM PLUS"},
        {KEY_KP_ENTER, "KP_ENTER", "NUM ENTER"},
        {KEY_KP_EQUAL, "KP_EQUAL", "NUM EQUAL"},
        {KEY_APOSTROPHE, "APOSTROPHE", "QUOTE"},
        {KEY_COMMA, "COMMA", "COMMA"},
        {KEY_MINUS, "MINUS", "MINUS"},
        {KEY_PERIOD, "PERIOD", "PERIOD"},
        {KEY_SLASH, "SLASH", "SLASH"},
        {KEY_SEMICOLON, "SEMICOLON", "SEMICOLON"},
        {KEY_EQUAL, "EQUAL", "EQUALS"},
        {KEY_LEFT_BRACKET, "LEFT_BRACKET", "L BRACKET"},
        {KEY_BACKSLASH, "BACKSLASH", "BACKSLASH"},
        {KEY_RIGHT_BRACKET, "RIGHT_BRACKET", "R BRACKET"},
        {KEY_GRAVE, "GRAVE", "GRAVE"},
        // Not offered: KEY_LEFT_SUPER/RIGHT_SUPER (Windows key opens the Start menu) and
        // KEY_PRINT_SCREEN (Windows takes it). F1 opens the debug panel in debug-UI builds.
    };

    const KeyName *findKey(int code)
    {
        for (const KeyName &k : kKeyNames)
            if (k.code == code)
                return &k;
        return nullptr;
    }

    std::string upper(std::string s)
    {
        for (char &c : s)
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        return s;
    }

    std::string trim(const std::string &s)
    {
        const size_t a = s.find_first_not_of(" \t\r\n");
        if (a == std::string::npos)
            return std::string();
        const size_t b = s.find_last_not_of(" \t\r\n");
        return s.substr(a, b - a + 1);
    }

    // ---------------------------------------------------------------------------------------
    // Controller inputs (raylib positions: A = bottom face button on every controller).
    // ---------------------------------------------------------------------------------------
    enum PadInput
    {
        kPadNone,
        kPadA,
        kPadB,
        kPadX,
        kPadY,
        kPadLB,
        kPadRB,
        kPadLT,
        kPadRT,
        kPadBack,
        kPadStart,
        kPadGuide,
        kPadLS,
        kPadRS,
        kPadDUp,
        kPadDDown,
        kPadDLeft,
        kPadDRight,
        kPadInputCount
    };
    // mok_pad_direct.h numbers its bits the same way.
    static_assert(int(kPadInputCount) == int(mokpad::kBitCount) && int(kPadA) == int(mokpad::kA) && int(kPadLT) == int(mokpad::kLT) &&
                  int(kPadStart) == int(mokpad::kStart) && int(kPadLS) == int(mokpad::kLS) && int(kPadDUp) == int(mokpad::kDUp) &&
                  int(kPadDRight) == int(mokpad::kDRight));
    struct PadName
    {
        int button; // raylib GamepadButton (LT/RT are read from the trigger axes instead)
        const char *ini;
        const char *xbox;
        const char *ps;
    };
    const PadName kPadNames[kPadInputCount] = {
        {GAMEPAD_BUTTON_UNKNOWN, "NONE", "NONE", "NONE"},
        {GAMEPAD_BUTTON_RIGHT_FACE_DOWN, "A", "A", "CROSS"},
        {GAMEPAD_BUTTON_RIGHT_FACE_RIGHT, "B", "B", "CIRCLE"},
        {GAMEPAD_BUTTON_RIGHT_FACE_LEFT, "X", "X", "SQUARE"},
        {GAMEPAD_BUTTON_RIGHT_FACE_UP, "Y", "Y", "TRIANGLE"},
        {GAMEPAD_BUTTON_LEFT_TRIGGER_1, "LB", "LB", "L1"},
        {GAMEPAD_BUTTON_RIGHT_TRIGGER_1, "RB", "RB", "R1"},
        {GAMEPAD_BUTTON_LEFT_TRIGGER_2, "LT", "LT", "L2"},
        {GAMEPAD_BUTTON_RIGHT_TRIGGER_2, "RT", "RT", "R2"},
        {GAMEPAD_BUTTON_MIDDLE_LEFT, "BACK", "VIEW", "SHARE"},
        {GAMEPAD_BUTTON_MIDDLE_RIGHT, "START", "MENU", "OPTIONS"},
        {GAMEPAD_BUTTON_MIDDLE, "GUIDE", "GUIDE", "PS BUTTON"},
        {GAMEPAD_BUTTON_LEFT_THUMB, "LS", "L STICK", "L3"},
        {GAMEPAD_BUTTON_RIGHT_THUMB, "RS", "R STICK", "R3"},
        {GAMEPAD_BUTTON_LEFT_FACE_UP, "DPAD_UP", "D-PAD UP", "D-PAD UP"},
        {GAMEPAD_BUTTON_LEFT_FACE_DOWN, "DPAD_DOWN", "D-PAD DOWN", "D-PAD DOWN"},
        {GAMEPAD_BUTTON_LEFT_FACE_LEFT, "DPAD_LEFT", "D-PAD LEFT", "D-PAD LEFT"},
        {GAMEPAD_BUTTON_LEFT_FACE_RIGHT, "DPAD_RIGHT", "D-PAD RIGHT", "D-PAD RIGHT"},
    };

    int padFromIniName(const std::string &name)
    {
        const std::string n = upper(trim(name));
        for (int i = 0; i < kPadInputCount; ++i)
            if (n == kPadNames[i].ini)
                return i;
        return -1;
    }

    // ---------------------------------------------------------------------------------------
    // PS2 inputs: ini name, menu label, default keys, default controller input, and whether the
    // game's menus (or the PC SETTINGS pages) need it, so it may not be left without a key.
    // ---------------------------------------------------------------------------------------
    struct ActionDef
    {
        const char *ini;
        const char *label;
        int key0;
        int key1;
        int pad;
        bool menuNeeded;
        uint16_t mask; // PS2 button bit (active low), 0 for stick directions and WALK
    };
    // Keyboard defaults. The game moves the player with the D-pad or the left stick (PadManager::getAngle: D-pad
    // first), but walking, stealth steps and combat side steps read the left stick's tilt only, so W/A/S/D are the
    // left stick. The game's menus take the left stick as the D-pad too (getKeyDown(int)). The right stick turns the
    // target beam (PlayerLockBeam), R3 lets the targets go; the camera follows by itself.
    const ActionDef kActions[kActionCount] = {
        {"up", "D-PAD UP", KEY_UP, 0, kPadDUp, true, 0x0010u},
        {"down", "D-PAD DOWN", KEY_DOWN, 0, kPadDDown, true, 0x0040u},
        {"left", "D-PAD LEFT", KEY_LEFT, 0, kPadDLeft, true, 0x0080u},
        {"right", "D-PAD RIGHT", KEY_RIGHT, 0, kPadDRight, true, 0x0020u},
        {"cross", "CROSS", KEY_X, KEY_SPACE, kPadA, true, 0x4000u},
        {"circle", "CIRCLE", KEY_C, KEY_ESCAPE, kPadB, true, 0x2000u},
        {"square", "SQUARE", KEY_Z, KEY_KP_0, kPadX, false, 0x8000u},
        {"triangle", "TRIANGLE", KEY_V, KEY_KP_1, kPadY, true, 0x1000u},
        {"l1", "L1", KEY_Q, 0, kPadLB, false, 0x0400u},
        {"r1", "R1", KEY_E, 0, kPadRB, false, 0x0800u},
        {"l2", "L2", KEY_LEFT_SHIFT, 0, kPadLT, false, 0x0100u},
        {"r2", "R2", KEY_RIGHT_SHIFT, 0, kPadRT, false, 0x0200u},
        {"l3", "L3", KEY_F, 0, kPadLS, false, 0x0002u},
        {"r3", "R3", KEY_R, 0, kPadRS, false, 0x0004u},
        {"start", "START", KEY_ENTER, 0, kPadStart, true, 0x0008u},
        {"select", "SELECT", KEY_TAB, 0, kPadBack, false, 0x0001u},
        {"ls_up", "LEFT STICK UP", KEY_W, 0, kPadNone, false, 0},
        {"ls_down", "LEFT STICK DOWN", KEY_S, 0, kPadNone, false, 0},
        {"ls_left", "LEFT STICK LEFT", KEY_A, 0, kPadNone, false, 0},
        {"ls_right", "LEFT STICK RIGHT", KEY_D, 0, kPadNone, false, 0},
        {"rs_up", "RIGHT STICK UP", KEY_I, 0, kPadNone, false, 0},
        {"rs_down", "RIGHT STICK DOWN", KEY_K, 0, kPadNone, false, 0},
        {"rs_left", "RIGHT STICK LEFT", KEY_J, 0, kPadNone, false, 0},
        {"rs_right", "RIGHT STICK RIGHT", KEY_L, 0, kPadNone, false, 0},
        {"walk", "WALK", KEY_LEFT_CONTROL, 0, kPadNone, false, 0},
    };

    // ---------------------------------------------------------------------------------------
    // Options (stored as their value, not an index, so the ini reads naturally).
    // ---------------------------------------------------------------------------------------
    enum Option
    {
        kOptGamepad,
        kOptPadLabels,
        kOptButtonIcons,
        kOptDeadzone,
        kOptSensitivity,
        kOptInvertLeft,
        kOptInvertRight,
        kOptSwapSticks,
        kOptTrigger,
        kOptWalkTilt,
        kOptBackground,
        kOptRumble,
        kOptModernCamera,
        kOptCameraSpeedX,
        kOptCameraSpeedY,
        kOptCameraInvert,
        kOptMouseSensitivity,
        kOptMouseLeft, // the five buttons in the order of mokcam::mouseButtons()
        kOptMouseRight,
        kOptMouseMiddle,
        kOptMouseBack,
        kOptMouseForward,
        kOptCount
    };
    const int kGamepadValues[] = {-1, 0, 1, 2, 3};
    const int kPadLabelValues[] = {0, 1, 2};
    const int kButtonIconValues[] = {0, 1, 2, 3}; // auto, Xbox, PlayStation, keyboard
    const int kDeadzoneValues[] = {0, 5, 10, 15, 20, 25, 30, 35, 40, 45, 50};
    const int kSensitivityValues[] = {50, 60, 70, 80, 90, 100, 110, 120, 130, 140, 150, 175, 200};
    const int kInvertValues[] = {0, 1, 2, 3};
    const int kOnOffValues[] = {0, 1};
    const int kTriggerValues[] = {25, 40, 55, 70, 85};
    const int kWalkValues[] = {20, 30, 40, 50, 60, 70, 80};
    const int kMouseValues[] = {10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 120, 140, 160, 180, 200, 250, 300, 400};
    // What a mouse button can do: the option's value is the index here. The numbers are in players' files; add at the end.
    const int kMouseActions[] = {-1, kActCross, kActCircle, kActSquare, kActTriangle, kActL1, kActR1, kActL2, kActR2,
                                 kActL3, kActR3, kActStart, kActSelect, kActUp, kActDown, kActLeft, kActRight, kActWalk};
    const int kMouseActionValues[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17};
    static_assert(sizeof(kMouseActions) == sizeof(kMouseActionValues));
    static_assert(int(kOptMouseForward) - int(kOptMouseLeft) + 1 == mokcam::kMouseButtons);
    struct OptionDef
    {
        const char *ini;
        const char *label;
        const int *values;
        int count;
        int def;
        const char *hint0;
        const char *hint1;
    };
#define MOKCTL_N(a) static_cast<int>(sizeof(a) / sizeof(a[0]))
    const OptionDef kOptions[kOptCount] = {
        {"gamepad", "CONTROLLER", kGamepadValues, MOKCTL_N(kGamepadValues), -1, nullptr, nullptr},
        {"pad_labels", "BUTTON NAMES", kPadLabelValues, MOKCTL_N(kPadLabelValues), 0, "NAMES SHOWN ON THE", "CONTROLLER PAGE"},
        {"button_icons", "BUTTON ICONS", kButtonIconValues, MOKCTL_N(kButtonIconValues), 0, "AUTO SHOWS THE BUTTONS OF", "WHAT YOU PLAY WITH"},
        {"deadzone", "STICK DEADZONE", kDeadzoneValues, MOKCTL_N(kDeadzoneValues), 10, "PERCENT OF STICK TRAVEL", "IGNORED; RAISE IF IT DRIFTS"},
        {"sensitivity", "STICK SENSITIVITY", kSensitivityValues, MOKCTL_N(kSensitivityValues), 100, "ABOVE 1.0X THE STICKS REACH", "FULL TILT SOONER"},
        {"invert_left", "INVERT LEFT STICK", kInvertValues, MOKCTL_N(kInvertValues), 0, "FLIPS THE PS2 LEFT STICK", "(MOVEMENT)"},
        {"invert_right", "INVERT RIGHT STICK", kInvertValues, MOKCTL_N(kInvertValues), 0, "FLIPS THE PS2 RIGHT STICK", "(TARGETING)"},
        {"swap_sticks", "SWAP STICKS", kOnOffValues, MOKCTL_N(kOnOffValues), 0, "MOVE WITH THE RIGHT STICK,", "TARGET WITH THE LEFT"},
        {"trigger_threshold", "L2 R2 PRESS POINT", kTriggerValues, MOKCTL_N(kTriggerValues), 55, "HOW FAR A TRIGGER GOES DOWN", "BEFORE IT COUNTS (PERCENT)"},
        {"walk_tilt", "WALK TILT", kWalkValues, MOKCTL_N(kWalkValues), 50, "STICK TILT FROM KEYS WHILE", "WALK IS HELD (PERCENT)"},
        {"background_input", "BACKGROUND INPUT", kOnOffValues, MOKCTL_N(kOnOffValues), 1, "READ THE CONTROLLER WHEN THE", "GAME WINDOW IS NOT IN FRONT"},
        {"rumble", "RUMBLE", kOnOffValues, MOKCTL_N(kOnOffValues), 1, "XBOX TYPE CONTROLLERS. NEEDS", "VIBRATION ON IN GAME OPTIONS"},
        {"modern_camera", "MODERN CAMERA", kOnOffValues, MOKCTL_N(kOnOffValues), 0, "STICK OR MOUSE TURNS CAMERA", "HOLD L1 WITH IT TO TARGET"},
        {"camera_speed_x", "CAMERA SPEED X", kSensitivityValues, MOKCTL_N(kSensitivityValues), 100, "MODERN CAMERA, LEFT AND RIGHT", nullptr},
        {"camera_speed_y", "CAMERA SPEED Y", kSensitivityValues, MOKCTL_N(kSensitivityValues), 100, "MODERN CAMERA, UP AND DOWN", nullptr},
        {"camera_invert", "INVERT CAMERA", kInvertValues, MOKCTL_N(kInvertValues), 0, "MODERN CAMERA ONLY,", "RIGHT STICK AND MOUSE"},
        {"mouse_sensitivity", "MOUSE SENSITIVITY", kMouseValues, MOKCTL_N(kMouseValues), 100, "MODERN CAMERA ONLY", nullptr},
        {"mouse_left", "MOUSE LEFT", kMouseActionValues, MOKCTL_N(kMouseActionValues), 1, "WORKS WHILE YOU PLAY WITH", "THE MODERN CAMERA ON"},
        {"mouse_right", "MOUSE RIGHT", kMouseActionValues, MOKCTL_N(kMouseActionValues), 5, "WORKS WHILE YOU PLAY WITH", "THE MODERN CAMERA ON"},
        {"mouse_middle", "MOUSE MIDDLE", kMouseActionValues, MOKCTL_N(kMouseActionValues), 6, "WORKS WHILE YOU PLAY WITH", "THE MODERN CAMERA ON"},
        {"mouse_back", "MOUSE BACK", kMouseActionValues, MOKCTL_N(kMouseActionValues), 3, "WORKS WHILE YOU PLAY WITH", "THE MODERN CAMERA ON"},
        {"mouse_forward", "MOUSE FORWARD", kMouseActionValues, MOKCTL_N(kMouseActionValues), 2, "WORKS WHILE YOU PLAY WITH", "THE MODERN CAMERA ON"},
    };
#undef MOKCTL_N

    int optionIndex(int opt, int value)
    {
        // Nearest allowed value (the ini may hold anything).
        const OptionDef &d = kOptions[opt];
        int best = 0;
        for (int i = 1; i < d.count; ++i)
            if (std::abs(d.values[i] - value) < std::abs(d.values[best] - value))
                best = i;
        return best;
    }

    // ---------------------------------------------------------------------------------------
    // State
    // ---------------------------------------------------------------------------------------
    struct State
    {
        std::array<std::array<int, 2>, kActionCount> keys{}; // 0 = empty; slot 0 filled first
        std::array<int, kActionCount> pad{};
        std::array<int, kOptCount> opt{};
    };

    struct CaptureInfo
    {
        bool active = false;
        Page page = Page::Keyboard;
        int action = -1;
        bool released = false; // every key/button let go since the capture began
        Clock::time_point start{};
    };

    struct Message
    {
        Page page = Page::Controls;
        int action = -1;
        std::string line0;
        std::string line1;
        Clock::time_point at{};
    };

    std::mutex g_mutex;
    State g_state;
    bool g_loaded = false;
    CaptureInfo g_capture;
    bool g_suppress = false; // all inputs released until nothing is held (after a capture)
    Message g_msg;
    int g_exitKey = -1;      // what SetExitKey was last given (-1 = not yet)

    void setDefaultsKeys(State &s)
    {
        for (int a = 0; a < kActionCount; ++a)
            s.keys[a] = {kActions[a].key0, kActions[a].key1};
    }
    void setDefaultsPad(State &s)
    {
        for (int a = 0; a < kActionCount; ++a)
            s.pad[a] = kActions[a].pad;
    }
    void setDefaultsOptions(State &s)
    {
        for (int o = 0; o < kOptCount; ++o)
            s.opt[o] = kOptions[o].def;
    }

    // Add-ons that are not ticked (mok_addons.h): the options that belong to them have the original game's value, and
    // the player's own value waits here for the file.
    mokaddon::State g_addons;
    std::array<int, kOptCount> g_storedOpt{};
    std::string optionKey(int o) { return std::string("controls.") + kOptions[o].ini; }
    void applyAddons(State &s)
    {
        g_storedOpt = s.opt;
        for (int o = 0; o < kOptCount; ++o)
            s.opt[o] = g_addons.value(optionKey(o).c_str(), s.opt[o]);
    }

    void compact(std::array<int, 2> &k)
    {
        if (k[0] == 0 || k[0] == k[1])
        {
            k[0] = k[1];
            k[1] = 0;
        }
    }

    bool envOn(const char *name)
    {
        const char *v = std::getenv(name);
        return v && v[0] == '1';
    }

    // A key bound to two inputs keeps the first; so does a controller input.
    void dedupe(State &s)
    {
        for (int a = 0; a < kActionCount; ++a)
        {
            for (int slot = 0; slot < 2; ++slot)
            {
                const int k = s.keys[a][slot];
                if (!k)
                    continue;
                for (int b = a + 1; b < kActionCount; ++b)
                    for (int &kb : s.keys[b])
                        if (kb == k)
                        {
                            std::fprintf(stderr, "[controls] key %s is bound twice; kept on %s\n", findKey(k) ? findKey(k)->ini : "?",
                                         kActions[a].ini);
                            kb = 0;
                        }
            }
            if (s.pad[a] != kPadNone)
                for (int b = a + 1; b < kActionCount; ++b)
                    if (s.pad[b] == s.pad[a])
                        s.pad[b] = kPadNone;
        }
        for (auto &k : s.keys)
            compact(k);
    }

    // controls.version: 1 had W/A/S/D as second keys of the D-pad and no keys on the sticks, L3, R3 and WALK.
    constexpr int kControlsVersion = 2;

    std::array<int, 2> version1Keys(int a)
    {
        switch (a)
        {
        case kActUp:
            return {KEY_UP, KEY_W};
        case kActDown:
            return {KEY_DOWN, KEY_S};
        case kActLeft:
            return {KEY_LEFT, KEY_A};
        case kActRight:
            return {KEY_RIGHT, KEY_D};
        case kActL3:
        case kActR3:
        case kActWalk:
            return {0, 0};
        default:
            if (a >= kActLsUp && a <= kActRsRight)
                return {0, 0};
            return {kActions[a].key0, kActions[a].key1};
        }
    }

    // Brings the keys of a version 1 file to today's defaults without touching a key the player chose:
    //   W/A/S/D move to the left stick only if all four D-pad rows are the old defaults and the left stick has no keys;
    //   the right stick, L3, R3 and WALK get their keys only where they have none and the key is free.
    void migrateKeys(State &s)
    {
        const auto used = [&](int key) {
            for (const auto &k : s.keys)
                if (k[0] == key || k[1] == key)
                    return true;
            return false;
        };
        const auto empty = [&](int a) { return s.keys[a][0] == 0 && s.keys[a][1] == 0; };
        bool dpadUntouched = true;
        for (int i = 0; i < 4; ++i)
            dpadUntouched = dpadUntouched && s.keys[kActUp + i] == version1Keys(kActUp + i) && empty(kActLsUp + i);
        if (dpadUntouched)
            for (int i = 0; i < 4; ++i)
            {
                s.keys[kActUp + i] = {kActions[kActUp + i].key0, 0};
                s.keys[kActLsUp + i] = {kActions[kActLsUp + i].key0, 0};
            }
        bool rightFree = true;
        for (int a = kActRsUp; a <= kActRsRight; ++a)
            rightFree = rightFree && empty(a) && !used(kActions[a].key0);
        for (int a = kActRsUp; a <= kActRsRight && rightFree; ++a)
            s.keys[a] = {kActions[a].key0, 0};
        for (int a : {int(kActL3), int(kActR3), int(kActWalk)})
            if (empty(a) && !used(kActions[a].key0))
                s.keys[a] = {kActions[a].key0, 0};
    }

    void loadLocked()
    {
        State s;
        setDefaultsKeys(s);
        setDefaultsPad(s);
        setDefaultsOptions(s);
        // The version decides what a missing line means, so it is looked for first (none = 1).
        std::vector<std::string> file;
        int version = 1;
        {
            std::ifstream in(iniPath());
            std::string l;
            while (std::getline(in, l))
            {
                file.push_back(trim(l));
                const size_t eq = l.find('=');
                if (eq != std::string::npos && trim(l.substr(0, eq)) == "controls.version")
                    version = std::atoi(l.c_str() + eq + 1);
            }
        }
        const bool old = version < 2;
        if (old)
            for (int a = 0; a < kActionCount; ++a)
                s.keys[a] = version1Keys(a);
        int lines = 0;
        g_addons = mokaddon::State();
        for (const std::string &line : file)
        {
            const size_t eq = line.find('=');
            if (line.empty() || line[0] == '#' || eq == std::string::npos)
                continue;
            const std::string key = trim(line.substr(0, eq));
            const std::string val = trim(line.substr(eq + 1));
            g_addons.readLine(key, val);
            if (key.compare(0, 9, "controls.") != 0)
                continue;
            ++lines;
            const std::string k = key.substr(9);
            if (k.compare(0, 4, "key.") == 0 || k.compare(0, 4, "pad.") == 0)
            {
                const std::string act = k.substr(4);
                int a = -1;
                for (int i = 0; i < kActionCount; ++i)
                    if (act == kActions[i].ini)
                        a = i;
                if (a < 0)
                {
                    std::fprintf(stderr, "[controls] unknown input in %s\n", key.c_str());
                    continue;
                }
                if (k[0] == 'k')
                {
                    std::array<int, 2> keys{0, 0};
                    int n = 0;
                    std::stringstream ss(val);
                    std::string item;
                    while (std::getline(ss, item, ','))
                    {
                        item = upper(trim(item));
                        if (item.empty() || item == "NONE")
                            continue;
                        const int code = keyFromIniName(item);
                        if (code <= 0)
                        {
                            std::fprintf(stderr, "[controls] unknown key '%s' in %s\n", item.c_str(), key.c_str());
                            continue;
                        }
                        if (n < 2 && (n == 0 || keys[0] != code))
                            keys[n++] = code;
                    }
                    s.keys[a] = keys;
                }
                else
                {
                    const int p = padFromIniName(val.empty() ? std::string("NONE") : val);
                    if (p < 0)
                        std::fprintf(stderr, "[controls] unknown controller input '%s' in %s\n", val.c_str(), key.c_str());
                    else
                        s.pad[a] = p;
                }
                continue;
            }
            bool known = (k == "version");
            for (int o = 0; o < kOptCount; ++o)
                if (k == kOptions[o].ini)
                {
                    s.opt[o] = kOptions[o].values[optionIndex(o, std::atoi(val.c_str()))];
                    known = true;
                }
            if (!known)
                std::fprintf(stderr, "[controls] unknown setting %s\n", key.c_str());
        }
        dedupe(s);
        if (old)
            migrateKeys(s);
        applyAddons(s);
        g_state = s;
        g_loaded = true;
        std::fprintf(stderr, "[controls] %d controls lines read from %s\n", lines, iniPath().string().c_str());
    }

    void ensureLoadedLocked()
    {
        if (!g_loaded)
            loadLocked();
    }

    std::string iniText(const State &s)
    {
        std::ostringstream o;
        o << "controls.version=" << kControlsVersion << "\n";
        for (int a = 0; a < kActionCount; ++a)
        {
            o << "controls.key." << kActions[a].ini << "=";
            bool any = false;
            for (int k : s.keys[a])
                if (const KeyName *kn = k ? findKey(k) : nullptr)
                {
                    o << (any ? "," : "") << kn->ini;
                    any = true;
                }
            o << (any ? "" : "NONE") << "\n";
        }
        for (int a = 0; a < kActionCount; ++a)
            o << "controls.pad." << kActions[a].ini << "=" << kPadNames[std::clamp(s.pad[a], 0, kPadInputCount - 1)].ini << "\n";
        for (int i = 0; i < kOptCount; ++i)
            o << "controls." << kOptions[i].ini << "=" << (g_addons.shows(optionKey(i).c_str()) ? s.opt[i] : g_storedOpt[i]) << "\n";
        return o.str();
    }

    // Writes the controls lines (without g_mutex held), keeping every other line of the file.
    bool writeIni(const std::string &text)
    {
        std::lock_guard<std::mutex> lock(iniFileMutex());
        const std::filesystem::path path = iniPath();
        std::vector<std::string> keep;
        {
            std::ifstream in(path);
            std::string line;
            while (std::getline(in, line))
            {
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                const std::string t = trim(line);
                if (t.compare(0, 9, "controls.") == 0)
                    continue;
                keep.push_back(line);
            }
        }
        if (keep.empty())
            keep.push_back("# Mark of Kri PC port settings (changed from PC SETTINGS in the game's Options menu)");
        std::filesystem::path tmp = path;
        tmp += ".tmp";
        {
            std::ofstream out(tmp, std::ios::trunc);
            if (!out)
            {
                std::fprintf(stderr, "[controls] cannot write %s\n", tmp.string().c_str());
                return false;
            }
            for (const std::string &l : keep)
                out << l << "\n";
            out << text;
        }
        std::error_code ec;
        std::filesystem::rename(tmp, path, ec);
        if (ec)
        {
            std::fprintf(stderr, "[controls] cannot replace %s (%s)\n", path.string().c_str(), ec.message().c_str());
            std::filesystem::remove(tmp, ec);
            return false;
        }
        return true;
    }

    // ESC quits the window only while no PS2 input uses it (raylib's default exit key) and never
    // while a binding is being captured (ESC cancels the capture).
    void applyExitKeyLocked()
    {
        bool escBound = false;
        for (const auto &k : g_state.keys)
            escBound = escBound || k[0] == KEY_ESCAPE || k[1] == KEY_ESCAPE;
        const int wanted = (escBound || g_capture.active) ? KEY_NULL : KEY_ESCAPE;
        if (wanted != g_exitKey && IsWindowReady())
        {
            SetExitKey(wanted);
            g_exitKey = wanted;
        }
    }

    int activeGamepad(const State &s, bool forMenu)
    {
        static const bool noGamepad = envOn("PS2X_PAD_NO_GAMEPAD"); // test drivers: keyboard only
        static const bool background = envOn("PS2X_PAD_BACKGROUND");
        if (noGamepad || !IsWindowReady())
            return -1;
        if (!forMenu && !background && s.opt[kOptBackground] == 0 && !IsWindowFocused())
            return -1;
        const int pref = s.opt[kOptGamepad];
        if (pref >= 0)
            return IsGamepadAvailable(pref) ? pref : -1;
        static std::mutex mutex;
        static PadFollower follower;
        PadFollower::Pad pads[PadFollower::kPads];
        int count = 0;
        for (int i = 0; i < PadFollower::kPads; ++i)
            count += pads[i].there = IsGamepadAvailable(i);
        for (int i = 0; i < PadFollower::kPads && count > 1; ++i)
        {
            if (!pads[i].there)
                continue;
            for (int b = GAMEPAD_BUTTON_LEFT_FACE_UP; b <= GAMEPAD_BUTTON_RIGHT_THUMB; ++b)
                pads[i].down |= IsGamepadButtonDown(i, b) ? 1u << b : 0u;
            for (int axis = GAMEPAD_AXIS_LEFT_X; axis <= GAMEPAD_AXIS_RIGHT_Y; ++axis)
                pads[i].down |= std::fabs(GetGamepadAxisMovement(i, axis)) > 0.6f ? 1u << (24 + axis) : 0u;
        }
        std::lock_guard<std::mutex> lock(mutex);
        return follower.follow(pads);
    }

    // Trigger travel 0..1 (raylib reports -1 at rest, 1 fully pressed).
    float triggerTravel(int gp, int axis)
    {
        return std::clamp((GetGamepadAxisMovement(gp, axis) + 1.0f) * 0.5f, 0.0f, 1.0f);
    }

    bool padInputDown(int gp, int input, int triggerPct)
    {
        if (gp < 0 || input <= kPadNone || input >= kPadInputCount)
            return false;
        if (input == kPadLT)
            return triggerTravel(gp, GAMEPAD_AXIS_LEFT_TRIGGER) * 100.0f >= static_cast<float>(triggerPct);
        if (input == kPadRT)
            return triggerTravel(gp, GAMEPAD_AXIS_RIGHT_TRIGGER) * 100.0f >= static_cast<float>(triggerPct);
        return IsGamepadButtonDown(gp, kPadNames[input].button);
    }

    // True when raylib's controller `gp` is the only XInput one raylib knows. Together with mok_pad_direct.cpp's
    // rule (exactly one XInput slot answers) that settles which slot it is; with two or more it is not certain, and
    // raylib's state is used. The names are the ones GLFW gives XInput controllers.
    bool onlyXInputPad(int gp)
    {
        int found = -1;
        for (int i = 0; i < 4; ++i)
        {
            const char *n = IsGamepadAvailable(i) ? GetGamepadName(i) : nullptr;
            if (!n)
                continue;
            if (std::strcmp(n, "Unknown XInput Device") == 0) // GLFW has no button mapping for it
                return false;
            if (std::strcmp(n, "Xbox Controller") != 0 && std::strcmp(n, "Wireless Xbox Controller") != 0 &&
                std::strncmp(n, "XInput ", 7) != 0)
                continue;
            if (found >= 0)
                return false;
            found = i;
        }
        return found >= 0 && found == gp;
    }

    // Keyboard and controller at one moment: read directly where that is certain, from raylib otherwise.
    struct HostInput
    {
        int gp = -1;
        int triggerPct = 55;
        std::array<int, kActionCount * 2> codes{};
        std::array<bool, kActionCount * 2> raylibDown{};
        mokpad::Request rq;
        mokpad::Result now;
        HostInput() = default;
        HostInput(const HostInput &) = delete; // rq points into this object
        HostInput &operator=(const HostInput &) = delete;
    };
    static_assert(kActionCount * 2 <= mokpad::kMaxKeys);

    // gameRead: this read goes to the game and uses up the presses remembered since the last one.
    void readHost(const State &s, int gp, bool gameRead, HostInput &h)
    {
        h.gp = gp;
        h.triggerPct = s.opt[kOptTrigger];
        for (int a = 0; a < kActionCount; ++a)
            for (int slot = 0; slot < 2; ++slot)
            {
                h.codes[a * 2 + slot] = s.keys[a][slot];
                h.raylibDown[a * 2 + slot] = s.keys[a][slot] && IsKeyDown(s.keys[a][slot]);
            }
        h.rq.window = IsWindowReady() ? GetWindowHandle() : nullptr;
        h.rq.wantPad = gp >= 0 && onlyXInputPad(gp);
        h.rq.triggerPercent = h.triggerPct;
        h.rq.rumble = s.opt[kOptRumble] != 0;
        h.rq.keys = h.codes.data();
        h.rq.raylibDown = h.raylibDown.data();
        h.rq.keyCount = static_cast<int>(h.codes.size());
        if (gameRead)
            mokpad::read(h.rq, h.now);
        else
            mokpad::peek(h.rq, h.now);
    }

    bool hostPadDown(const HostInput &h, int input)
    {
        if (h.now.pad)
            return input > kPadNone && input < kPadInputCount && ((h.now.padDown >> input) & 1u) != 0;
        return padInputDown(h.gp, input, h.triggerPct);
    }

    float hostAxis(const HostInput &h, int axis)
    {
        return h.now.pad ? h.now.axis[axis] : GetGamepadAxisMovement(h.gp, axis);
    }

    bool hostActionKeyDown(const HostInput &h, int action)
    {
        return h.now.keyDown[action * 2] || h.now.keyDown[action * 2 + 1];
    }

    // Anything held, by raylib's state or the direct one. raylib can be a frame behind, so "nothing held" needs both.
    bool anyInputDown(const HostInput &h)
    {
        for (const KeyName &k : kKeyNames)
            if (IsKeyDown(k.code))
                return true;
        for (int i = 0; i < h.rq.keyCount; ++i)
            if (h.now.keyDown[i])
                return true;
        for (int i = kPadNone + 1; i < kPadInputCount; ++i)
            if (padInputDown(h.gp, i, h.triggerPct) || hostPadDown(h, i))
                return true;
        return false;
    }

    // The game reads both controller ports in one go; reads this close together get the same answer, so that a
    // remembered press is not used up by the first port.
    constexpr auto kSameRead = std::chrono::milliseconds(4);
    std::mutex g_readMutex;
    Clock::time_point g_lastReadAt{};
    std::array<uint8_t, 32> g_lastRead{};

    uint8_t axisToByte(float v)
    {
        v = std::clamp(v, -1.0f, 1.0f);
        return static_cast<uint8_t>(std::lround((v + 1.0f) * 127.5f));
    }

    // Radial deadzone with the rest of the travel rescaled to start at zero, then sensitivity.
    void shapeStick(float &x, float &y, int deadzonePct, int sensitivityPct)
    {
        const float m = std::sqrt(x * x + y * y);
        const float dz = static_cast<float>(deadzonePct) / 100.0f;
        if (m <= dz || m < 1e-6f)
        {
            x = y = 0.0f;
            return;
        }
        const float out = (m - dz) / (1.0f - dz) * (static_cast<float>(sensitivityPct) / 100.0f);
        const float s = out / m;
        x = std::clamp(x * s, -1.0f, 1.0f);
        y = std::clamp(y * s, -1.0f, 1.0f);
    }

    // A PlayStation controller by its name. Behind DS4Windows, Steam Input and the like it is an Xbox one to us.
    bool sonyPad(int gp)
    {
        const char *n = gp >= 0 ? GetGamepadName(gp) : nullptr;
        if (!n)
            return false;
        const std::string name = upper(n);
        for (const char *tag : {"PLAYSTATION", "PS3", "PS4", "PS5", "DUALSHOCK", "DUALSENSE", "SONY", "WIRELESS CONTROLLER"})
            if (name.find(tag) != std::string::npos)
                return true;
        return false;
    }

    bool psLabels(const State &s)
    {
        if (s.opt[kOptPadLabels] != 0)
            return s.opt[kOptPadLabels] == 2;
        return sonyPad(activeGamepad(s, true));
    }

    // ---------------------------------------------------------------------------------------
    // The device being played with, for the button icons (mok_glyphs.cpp).
    // ---------------------------------------------------------------------------------------
    std::atomic<uint32_t> g_mouseTravel{0}; // pixels
    std::atomic<uint32_t> g_mouseClicks{0};

    struct DeviceTracker // guarded by g_readMutex
    {
        bool any = false;      // something was used
        bool keyboard = false; // it was the keyboard or mouse
        bool mouse = false;    // and of the two, the mouse
        uint32_t padBits = 0;
        uint64_t keyBits = 0;
        int stickReads = 0;
        uint32_t clicks = 0, travel = 0;
        Clock::time_point since{};
        int sonyIndex = -2; // controller `sony` is about
        char sonyName[64] = {};
        bool sony = false;
        uint32_t mouseBits = 0, mouseTravel = 0; // the mouse as a game controller (modern camera)
    };
    DeviceTracker g_device;

    // A new press decides; a stick has to be held well over for a few reads (drift and a bumped pad do not count), and
    // the mouse only matters where it does something: in PC SETTINGS. At most four changes a second.
    void trackDevice(const State &s, const HostInput &h, uint32_t mouseBits)
    {
        DeviceTracker &d = g_device;
        uint32_t padBits = 0;
        for (int i = kPadNone + 1; i < kPadInputCount; ++i)
            if (hostPadDown(h, i))
                padBits |= 1u << i;
        uint64_t keyBits = 0;
        static_assert(kActionCount * 2 <= 64);
        for (int i = 0; i < kActionCount * 2; ++i)
            if (h.now.keyDown[i])
                keyBits |= uint64_t{1} << i;
        bool stick = false;
        if (h.gp >= 0)
            for (int axis : {GAMEPAD_AXIS_LEFT_X, GAMEPAD_AXIS_LEFT_Y, GAMEPAD_AXIS_RIGHT_X, GAMEPAD_AXIS_RIGHT_Y})
                stick = stick || std::fabs(hostAxis(h, axis)) > 0.6f;
        d.stickReads = stick ? std::min(d.stickReads + 1, 100) : 0;
        const bool keyPress = (keyBits & ~d.keyBits) != 0;
        const bool padPress = (padBits & ~d.padBits) != 0 || d.stickReads == 3;
        d.padBits = padBits;
        d.keyBits = keyBits;

        const uint32_t clicks = g_mouseClicks.load(std::memory_order_relaxed), travel = g_mouseTravel.load(std::memory_order_relaxed);
        if (!mokglyph::settingsOpen())
            d.travel = travel;
        const bool mouseUse = mokglyph::settingsOpen() && (clicks != d.clicks || travel - d.travel > 60u);
        d.clicks = clicks;
        // Playing with it: a button, or a movement no shaken desk makes.
        const uint32_t moved = mokcam::mouseTravel();
        const bool mousePlay = (mouseBits & ~d.mouseBits) != 0 || moved - d.mouseTravel >= 12u;
        d.mouseBits = mouseBits;
        d.mouseTravel = moved;

        if (keyPress || padPress || mouseUse || mousePlay)
        {
            const Clock::time_point now = Clock::now();
            const bool keyboard = keyPress || mouseUse || mousePlay;
            d.travel = travel;
            if (!d.any || keyboard == d.keyboard || now - d.since > std::chrono::milliseconds(250))
            {
                if (keyboard != d.keyboard)
                    d.since = now;
                d.any = true;
                d.keyboard = keyboard;
                d.mouse = mouseUse && !keyPress;
            }
        }

        const int gp = activeGamepad(s, true); // also while the window is in the background
        const char *name = gp >= 0 ? GetGamepadName(gp) : nullptr;
        if (gp != d.sonyIndex || (name && std::strncmp(name, d.sonyName, sizeof(d.sonyName) - 1) != 0))
        {
            d.sonyIndex = gp;
            std::snprintf(d.sonyName, sizeof(d.sonyName), "%s", name ? name : "");
            d.sony = sonyPad(gp);
        }

        mokglyph::ButtonMap map;
        const bool keyboard = gp < 0 || (d.any && d.keyboard);
        switch (s.opt[kOptButtonIcons])
        {
        case 1:
            map.set = mokglyph::Set::Xbox;
            break;
        case 2:
            map.set = mokglyph::Set::PlayStation;
            break;
        case 3:
            map.set = mokglyph::Set::Keyboard;
            break;
        default:
            map.set = keyboard ? mokglyph::Set::Keyboard : d.sony ? mokglyph::Set::PlayStation : mokglyph::Set::Xbox;
            break;
        }
        map.mouse = map.set == mokglyph::Set::Keyboard && d.mouse;
        static_assert(int(mokglyph::kButtons) == int(kActSelect) + 1);
        for (int a = 0; a < mokglyph::kButtons; ++a)
        {
            map.pad[a] = static_cast<uint8_t>(s.pad[a]);
            map.key[a] = static_cast<int16_t>(s.keys[a][0]);
        }
        if (s.opt[kOptModernCamera] && mokcam::mouseCaptured()) // in menus the keys are what works
            for (int b = 0; b < mokcam::kMouseButtons; ++b)
                if (const int a = kMouseActions[s.opt[kOptMouseLeft + b]]; a >= 0 && a < mokglyph::kButtons && !map.mouseButton[a])
                    map.mouseButton[a] = static_cast<uint8_t>(b + 1);
        mokglyph::publish(map);
    }

    const char *padShown(int input, bool ps)
    {
        const PadName &p = kPadNames[std::clamp(input, 0, kPadInputCount - 1)];
        return ps ? p.ps : p.xbox;
    }

    std::string keysShown(const std::array<int, 2> &k)
    {
        std::string t;
        for (int code : k)
            if (const KeyName *kn = code ? findKey(code) : nullptr)
                t += (t.empty() ? "" : ", ") + std::string(kn->shown);
        return t.empty() ? "NONE" : t;
    }

    // Menu font safe text of at most `max` characters.
    std::string menuSafe(const std::string &s, size_t max)
    {
        std::string t;
        for (char c : upper(s))
        {
            const bool ok = (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ' || c == '-' || c == '.' || c == ',' ||
                            c == '(' || c == ')';
            t.push_back(ok ? c : ' ');
            if (t.size() >= max)
                break;
        }
        return trim(t);
    }

    std::string optionText(const State &s, int o)
    {
        const int v = s.opt[o];
        char buf[32];
        switch (o)
        {
        case kOptGamepad:
            return v < 0 ? "AUTO" : "CONTROLLER " + std::to_string(v + 1);
        case kOptPadLabels:
            return v == 1 ? "XBOX" : v == 2 ? "PLAYSTATION" : "AUTO";
        case kOptButtonIcons:
            return v == 1 ? "XBOX" : v == 2 ? "PLAYSTATION" : v == 3 ? "KEYBOARD" : "AUTO";
        case kOptDeadzone:
            return v == 0 ? "OFF" : std::to_string(v);
        case kOptSensitivity:
        case kOptCameraSpeedX:
        case kOptCameraSpeedY:
        case kOptMouseSensitivity:
            if (v % 10 == 0)
                std::snprintf(buf, sizeof(buf), "%d.%dX", v / 100, (v / 10) % 10);
            else
                std::snprintf(buf, sizeof(buf), "%d.%02dX", v / 100, v % 100);
            return buf;
        case kOptInvertLeft:
        case kOptInvertRight:
        case kOptCameraInvert:
            return v == 1 ? "X AXIS" : v == 2 ? "Y AXIS" : v == 3 ? "BOTH" : "OFF";
        case kOptSwapSticks:
        case kOptBackground:
        case kOptRumble:
        case kOptModernCamera:
            return v ? "ON" : "OFF";
        case kOptMouseLeft:
        case kOptMouseRight:
        case kOptMouseMiddle:
        case kOptMouseBack:
        case kOptMouseForward:
            return kMouseActions[v] < 0 ? "NONE" : kActions[kMouseActions[v]].label;
        default:
            return std::to_string(v);
        }
    }

    void setMessage(Page page, int action, const std::string &l0, const std::string &l1)
    {
        g_msg.page = page;
        g_msg.action = action;
        g_msg.line0 = l0;
        g_msg.line1 = l1;
        g_msg.at = Clock::now();
    }

    // Keyboard: the new key goes first and the newest two are kept. A key taken from another
    // input moves; if that input is one the menus need and it would be left without a key, it
    // gets the key this input gives up instead (or the change is refused).
    void assignKeyLocked(int a, int code)
    {
        State &s = g_state;
        const KeyName *kn = findKey(code);
        const std::string name = kn ? kn->shown : "KEY";
        auto &mine = s.keys[a];
        if (mine[0] == code)
        {
            setMessage(Page::Keyboard, a, name + " IS ALREADY SET", "");
            return;
        }
        if (mine[1] == code)
        {
            std::swap(mine[0], mine[1]);
            setMessage(Page::Keyboard, a, name + " IS NOW THE FIRST KEY", "");
            return;
        }
        int from = -1;
        for (int b = 0; b < kActionCount; ++b)
            if (b != a && (s.keys[b][0] == code || s.keys[b][1] == code))
                from = b;
        if (from >= 0)
        {
            auto &theirs = s.keys[from];
            const std::array<int, 2> saved = theirs;
            for (int &k : theirs)
                if (k == code)
                    k = 0;
            compact(theirs);
            if (theirs[0] == 0 && kActions[from].menuNeeded)
            {
                const int giveBack = mine[1] ? mine[1] : mine[0];
                if (!giveBack)
                {
                    theirs = saved;
                    setMessage(Page::Keyboard, a, name + " IS THE ONLY KEY FOR", kActions[from].label);
                    return;
                }
                theirs = {giveBack, 0};
                mine = (giveBack == mine[0]) ? std::array<int, 2>{code, 0} : std::array<int, 2>{code, mine[0]};
                setMessage(Page::Keyboard, a, name + " SWAPPED WITH", kActions[from].label);
                return;
            }
            setMessage(Page::Keyboard, a, name + " MOVED FROM", kActions[from].label);
        }
        else
        {
            setMessage(Page::Keyboard, a, name + " SET", "");
        }
        mine = {code, mine[0]};
    }

    // Controller: one input per PS2 input; taking one that is in use swaps the two. Refused when
    // it would leave an input the menus need without a controller input.
    void assignPadLocked(int a, int input, bool ps)
    {
        State &s = g_state;
        const std::string name = padShown(input, ps);
        if (s.pad[a] == input)
        {
            setMessage(Page::Controller, a, name + " IS ALREADY SET", "");
            return;
        }
        int from = -1;
        if (input != kPadNone)
            for (int b = 0; b < kActionCount; ++b)
                if (b != a && s.pad[b] == input)
                    from = b;
        if (from >= 0)
        {
            if (s.pad[a] == kPadNone && kActions[from].menuNeeded)
            {
                setMessage(Page::Controller, a, name + " IS NEEDED BY", kActions[from].label);
                return;
            }
            s.pad[from] = s.pad[a];
            setMessage(Page::Controller, a, name + (s.pad[from] == kPadNone ? " MOVED FROM" : " SWAPPED WITH"), kActions[from].label);
        }
        else
        {
            setMessage(Page::Controller, a, input == kPadNone ? "CLEARED" : name + " SET", "");
        }
        s.pad[a] = input;
    }

    void finishCaptureLocked()
    {
        g_capture.active = false;
        g_suppress = true;
        applyExitKeyLocked();
    }

    void saveState()
    {
        std::string text;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            ensureLoadedLocked();
            text = iniText(g_state);
        }
        writeIni(text);
    }
} // namespace

// ---------------------------------------------------------------------------------------------
// Public
// ---------------------------------------------------------------------------------------------
std::filesystem::path iniPath()
{
    std::error_code ec;
    std::filesystem::path dir = std::filesystem::current_path(ec);
    if (ec)
        dir = ".";
    return dir / "pc_settings.ini";
}

std::mutex &iniFileMutex()
{
    static std::mutex m;
    return m;
}

void load()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    loadLocked();
}

void save()
{
    saveState();
}

bool resetAll()
{
    std::string text;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        ensureLoadedLocked(); // for the add-ons
        setDefaultsKeys(g_state);
        setDefaultsPad(g_state);
        setDefaultsOptions(g_state);
        applyAddons(g_state);
        g_loaded = true;
        g_msg = Message{};
        text = iniText(g_state);
    }
    return writeIni(text);
}

const char *actionIniName(int action)
{
    return action >= 0 && action < kActionCount ? kActions[action].ini : nullptr;
}

const char *keyIniName(int raylibKey)
{
    const KeyName *k = findKey(raylibKey);
    return k ? k->ini : nullptr;
}

int keyFromIniName(const std::string &name)
{
    const std::string n = upper(trim(name));
    for (const KeyName &k : kKeyNames)
        if (n == k.ini)
            return k.code;
    return -1;
}

void readPad(uint8_t *data)
{
    std::lock_guard<std::mutex> readLock(g_readMutex);
    std::memset(data, 0, 32);
    data[0] = 0x01;
    data[1] = 0x73;
    data[2] = data[3] = 0xFF;
    data[4] = data[5] = data[6] = data[7] = 0x80;

    State s;
    bool suppress;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        ensureLoadedLocked();
        applyExitKeyLocked();
        s = g_state;
        suppress = g_capture.active || g_suppress;
    }
    const Clock::time_point readAt = Clock::now();
    const bool sameRead = readAt - g_lastReadAt < kSameRead;
    if (sameRead && !suppress && mokpad::direct())
    {
        std::memcpy(data, g_lastRead.data(), g_lastRead.size());
        return;
    }
    const int gp = activeGamepad(s, false);
    HostInput host;
    readHost(s, gp, true, host);
    if (suppress)
    {
        if (!anyInputDown(host))
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (!g_capture.active)
                g_suppress = false;
        }
        return;
    }
    const uint32_t mouse = s.opt[kOptModernCamera] ? mokcam::mouseButtons() : 0u;
    if (!sameRead)
        trackDevice(s, host, mouse);

    bool down[kActionCount];
    for (int a = 0; a < kActionCount; ++a)
        down[a] = hostActionKeyDown(host, a) || hostPadDown(host, s.pad[a]);
    for (int b = 0; b < mokcam::kMouseButtons; ++b)
        if (const int a = kMouseActions[s.opt[kOptMouseLeft + b]]; a >= 0 && ((mouse >> b) & 1u))
            down[a] = true;

    uint16_t btns = 0xFFFFu;
    for (int a = 0; a < kActionCount; ++a)
        if (down[a] && kActions[a].mask)
            btns = static_cast<uint16_t>(btns & ~kActions[a].mask);

    float lx = 0.0f, ly = 0.0f, rx = 0.0f, ry = 0.0f;
    float cx = 0.0f, cy = 0.0f; // the right stick for the modern camera, which has its own invert option
    if (gp >= 0)
    {
        float plx = hostAxis(host, GAMEPAD_AXIS_LEFT_X);
        float ply = hostAxis(host, GAMEPAD_AXIS_LEFT_Y);
        float prx = hostAxis(host, GAMEPAD_AXIS_RIGHT_X);
        float pry = hostAxis(host, GAMEPAD_AXIS_RIGHT_Y);
        if (s.opt[kOptSwapSticks])
        {
            std::swap(plx, prx);
            std::swap(ply, pry);
        }
        shapeStick(plx, ply, s.opt[kOptDeadzone], s.opt[kOptSensitivity]);
        shapeStick(prx, pry, s.opt[kOptDeadzone], s.opt[kOptSensitivity]);
        const int il = s.opt[kOptInvertLeft], ir = s.opt[kOptInvertRight];
        lx = (il & 1) ? -plx : plx;
        ly = (il & 2) ? -ply : ply;
        rx = (ir & 1) ? -prx : prx;
        ry = (ir & 2) ? -pry : pry;
        cx = prx;
        cy = pry;
    }
    // Stick directions from keys and controller buttons; the larger deflection wins per axis. While WALK is held a
    // diagonal tilts as far as a straight direction, so that it does not reach the game's running speed.
    const bool walk = down[kActWalk];
    const float walkTilt = static_cast<float>(s.opt[kOptWalkTilt]) / 100.0f;
    auto merge = [](float analog, float dig) { return std::fabs(dig) > std::fabs(analog) ? dig : analog; };
    auto addKeys = [&](float &x, float &y, int up) { // up, down, left, right follow each other in Action
        float dx = (down[up + 3] ? 1.0f : 0.0f) - (down[up + 2] ? 1.0f : 0.0f);
        float dy = (down[up + 1] ? 1.0f : 0.0f) - (down[up] ? 1.0f : 0.0f);
        if (walk)
        {
            const float t = (dx != 0.0f && dy != 0.0f) ? walkTilt * 0.70710678f : walkTilt;
            dx *= t;
            dy *= t;
        }
        x = merge(x, dx);
        y = merge(y, dy);
    };
    addKeys(lx, ly, kActLsUp);
    addKeys(rx, ry, kActRsUp);
    addKeys(cx, cy, kActRsUp);

    mokcam::Options camera;
    camera.enabled = s.opt[kOptModernCamera] != 0;
    camera.speedX = static_cast<float>(s.opt[kOptCameraSpeedX]) / 100.0f;
    camera.speedY = static_cast<float>(s.opt[kOptCameraSpeedY]) / 100.0f;
    camera.invertX = (s.opt[kOptCameraInvert] & 1) != 0;
    camera.invertY = (s.opt[kOptCameraInvert] & 2) != 0;
    camera.mouse = static_cast<float>(s.opt[kOptMouseSensitivity]) / 100.0f;
    mokcam::filterPad(btns, rx, ry, cx, cy, camera);

    data[2] = static_cast<uint8_t>(btns & 0xFFu);
    data[3] = static_cast<uint8_t>(btns >> 8);
    data[4] = axisToByte(rx);
    data[5] = axisToByte(ry);
    data[6] = axisToByte(lx);
    data[7] = axisToByte(ly);

    if (mokpad::logging() && !sameRead)
    {
        uint32_t bits = 0;
        for (int i = kPadNone + 1; i < kPadInputCount; ++i)
            if (hostPadDown(host, i))
                bits |= 1u << i;
        mokpad::logGameRead(host.now.pad, bits, host.rq, host.now.keyDown);
    }
    std::memcpy(g_lastRead.data(), data, g_lastRead.size());
    if (!sameRead)
        g_lastReadAt = readAt;
}

void noteMouse(float travel, bool click)
{
    if (travel > 0.0f)
        g_mouseTravel.fetch_add(static_cast<uint32_t>(std::min(travel, 10000.0f) + 0.5f), std::memory_order_relaxed);
    if (click)
        g_mouseClicks.fetch_add(1u, std::memory_order_relaxed);
}

void windowFrame()
{
    static bool hidden = false;
    const bool hide = mokcam::windowFrame(GetWindowHandle());
    if (hide && !IsCursorHidden())
        HideCursor();
    else if (!hide && hidden)
        raylib_ShowCursor();
    hidden = hide;
}

const char *pageTitle(Page page)
{
    switch (page)
    {
    case Page::Keyboard:
        return "CONTROLS - KEYBOARD";
    case Page::Controller:
        return "CONTROLS - CONTROLLER";
    default:
        return "PC SETTINGS - CONTROLS";
    }
}

std::vector<MenuRow> menuRows(Page page)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    ensureLoadedLocked();
    const State &s = g_state;
    std::vector<MenuRow> rows;
    const bool msgFresh = Clock::now() - g_msg.at < std::chrono::seconds(8);

    if (page == Page::Controls)
    {
        {
            MenuRow r;
            r.kind = RowKind::Link;
            r.label = "KEYBOARD";
            r.link = static_cast<int>(Page::Keyboard);
            r.hint0 = "CHOOSE THE KEYS FOR EVERY";
            r.hint1 = "PS2 BUTTON AND STICK";
            rows.push_back(r);
        }
        {
            MenuRow r;
            r.kind = RowKind::Link;
            r.label = "CONTROLLER BUTTONS";
            r.link = static_cast<int>(Page::Controller);
            r.hint0 = "CHOOSE THE CONTROLLER BUTTON";
            r.hint1 = "FOR EVERY PS2 BUTTON";
            rows.push_back(r);
        }
        for (int o = 0; o < kOptCount; ++o)
        {
            if (!g_addons.shows(optionKey(o).c_str()))
                continue;
            MenuRow r;
            r.kind = RowKind::Choice;
            r.label = kOptions[o].label;
            r.id = o;
            r.choices = kOptions[o].count;
            r.value = optionText(s, o);
            if (o == kOptGamepad)
            {
                const int gp = activeGamepad(s, true);
                r.hint0 = s.opt[o] < 0 ? "AUTO USES THE FIRST ONE FOUND" : "THE CONTROLLER THAT PLAYS";
                const char *n = gp >= 0 ? GetGamepadName(gp) : nullptr;
                r.hint1 = gp < 0 ? std::string("NONE CONNECTED") : menuSafe(n ? n : "CONNECTED", 30);
            }
            else
            {
                r.hint0 = kOptions[o].hint0 ? kOptions[o].hint0 : "";
                r.hint1 = kOptions[o].hint1 ? kOptions[o].hint1 : "";
            }
            rows.push_back(r);
        }
        MenuRow reset;
        reset.kind = RowKind::Action;
        reset.label = "RESET TO DEFAULTS";
        reset.hint0 = "PUT EVERY STICK AND CONTROLLER";
        reset.hint1 = "OPTION BACK TO ITS DEFAULT";
        rows.push_back(reset);
        return rows;
    }

    const bool keyboard = page == Page::Keyboard;
    const bool ps = psLabels(s);
    for (int a = 0; a < kActionCount; ++a)
    {
        MenuRow r;
        r.kind = RowKind::Binding;
        r.label = kActions[a].label;
        r.id = a;
        const bool capturingThis = g_capture.active && g_capture.page == page && g_capture.action == a;
        if (capturingThis)
        {
            r.value = keyboard ? "PRESS A KEY" : "PRESS A BUTTON";
            r.hint0 = keyboard ? "PRESS THE NEW KEY" : "PRESS THE NEW BUTTON";
            r.hint1 = "ESC CANCELS";
        }
        else
        {
            r.value = keyboard ? keysShown(s.keys[a]) : padShown(s.pad[a], ps);
            if (msgFresh && g_msg.page == page && g_msg.action == a)
            {
                r.hint0 = g_msg.line0;
                r.hint1 = g_msg.line1;
            }
            else if (keyboard)
            {
                r.hint0 = "~EX~ ADD A KEY  ~SQ~ CLEAR";
                r.hint1 = a == kActWalk                ? "STICK KEYS TILT PART WAY"
                          : kActions[a].mask == 0      ? "TILTS THE STICK ALL THE WAY"
                          : kActions[a].menuNeeded     ? "THE MENUS NEED THIS ONE"
                                                       : "THE NEWEST TWO KEYS ARE KEPT";
            }
            else
            {
                r.hint0 = "~EX~ CHOOSE  ~SQ~ DEFAULT";
                r.hint1 = "A BUTTON IN USE IS SWAPPED";
            }
        }
        rows.push_back(r);
    }
    MenuRow reset;
    reset.kind = RowKind::Action;
    reset.label = "RESET TO DEFAULTS";
    reset.hint0 = keyboard ? "PUT EVERY KEY BACK" : "PUT EVERY CONTROLLER BUTTON";
    reset.hint1 = keyboard ? "TO ITS DEFAULT" : "BACK TO ITS DEFAULT";
    rows.push_back(reset);
    return rows;
}

std::vector<std::string> menuValueTexts(Page page)
{
    std::vector<std::string> v;
    if (page == Page::Keyboard)
    {
        std::string longest;
        for (const KeyName &k : kKeyNames)
            if (std::strlen(k.shown) > longest.size())
                longest = k.shown;
        v.push_back("PRESS A KEY");
        v.push_back("NONE");
        v.push_back(longest + ", " + longest);
        return v;
    }
    if (page == Page::Controller)
    {
        v.push_back("PRESS A BUTTON");
        for (const PadName &p : kPadNames)
        {
            v.push_back(p.xbox);
            v.push_back(p.ps);
        }
        return v;
    }
    State s;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        ensureLoadedLocked();
        s = g_state;
    }
    for (int o = 0; o < kOptCount; ++o)
        for (int i = 0; i < kOptions[o].count; ++i)
        {
            s.opt[o] = kOptions[o].values[i];
            v.push_back(optionText(s, o));
        }
    return v;
}

void changeChoice(int optionId, int dir)
{
    if (optionId < 0 || optionId >= kOptCount)
        return;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        ensureLoadedLocked();
        const OptionDef &d = kOptions[optionId];
        const int cur = optionIndex(optionId, g_state.opt[optionId]);
        const int next = ((cur + dir) % d.count + d.count) % d.count;
        g_state.opt[optionId] = d.values[next];
    }
    saveState();
}

void resetPage(Page page)
{
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        ensureLoadedLocked();
        if (page == Page::Keyboard)
            setDefaultsKeys(g_state);
        else if (page == Page::Controller)
            setDefaultsPad(g_state);
        else
        {
            setDefaultsOptions(g_state);
            applyAddons(g_state);
        }
        g_msg = Message{};
        applyExitKeyLocked();
    }
    saveState();
}

void beginCapture(Page page, int action)
{
    if (page == Page::Controls || action < 0 || action >= kActionCount)
        return;
    std::lock_guard<std::mutex> lock(g_mutex);
    ensureLoadedLocked();
    g_capture = CaptureInfo{};
    g_capture.active = true;
    g_capture.page = page;
    g_capture.action = action;
    g_capture.start = Clock::now();
    g_msg = Message{};
    applyExitKeyLocked();
}

bool capturing()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_capture.active;
}

Capture updateCapture()
{
    Capture result = Capture::Waiting;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_capture.active)
            return Capture::Idle;
        const State &s = g_state;
        // The press that opened the capture may have been read directly, before raylib knows of it, so the capture
        // looks at the direct state too. New keys (and ESC) come from raylib alone: were ESC taken earlier, the
        // window's exit key would be back on by the time raylib handles the same press.
        HostInput host;
        readHost(s, activeGamepad(s, true), false, host);
        const bool timedOut = Clock::now() - g_capture.start > std::chrono::seconds(6);
        if (!g_capture.released)
        {
            // Wait until the press that started the capture (and anything else) is let go.
            if (!anyInputDown(host))
                g_capture.released = true;
            else if (timedOut)
                result = Capture::Cancelled;
        }
        else if (timedOut || IsKeyDown(KEY_ESCAPE))
        {
            result = Capture::Cancelled;
        }
        else if (g_capture.page == Page::Keyboard)
        {
            for (const KeyName &k : kKeyNames)
                if (k.code != KEY_ESCAPE && IsKeyDown(k.code))
                {
                    assignKeyLocked(g_capture.action, k.code);
                    result = Capture::Bound;
                    break;
                }
        }
        else
        {
            for (int i = kPadNone + 1; i < kPadInputCount; ++i)
                if (hostPadDown(host, i))
                {
                    assignPadLocked(g_capture.action, i, psLabels(s));
                    result = Capture::Bound;
                    break;
                }
        }
        if (result == Capture::Waiting)
            return result;
        if (result == Capture::Cancelled)
            setMessage(g_capture.page, g_capture.action, "NOT CHANGED", "");
        finishCaptureLocked();
    }
    if (result == Capture::Bound)
        saveState();
    return result;
}

void clearBinding(Page page, int action)
{
    if (action < 0 || action >= kActionCount || page == Page::Controls)
        return;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        ensureLoadedLocked();
        if (page == Page::Keyboard)
        {
            if (kActions[action].menuNeeded)
            {
                setMessage(page, action, std::string(kActions[action].label) + " NEEDS A KEY:", "SET ANOTHER ONE INSTEAD");
                return;
            }
            g_state.keys[action] = {0, 0};
            setMessage(page, action, "KEYS CLEARED", "");
        }
        else
        {
            assignPadLocked(action, kActions[action].pad, psLabels(g_state));
            if (g_msg.action == action && g_msg.line1.empty())
                g_msg.line0 = "DEFAULT PUT BACK";
        }
        applyExitKeyLocked();
    }
    saveState();
}
} // namespace mokctl
