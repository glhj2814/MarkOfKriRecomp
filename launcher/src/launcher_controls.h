// Mark of Kri launcher: the controls.* lines of pc_settings.ini (keyboard and controller bindings,
// stick and controller options). A copy of the model in ps2xRuntime/src/lib/mok_controls.cpp
// (controls.patch, design in controls_design.md): same ini names, value lists, defaults, load rules
// (case-insensitive names, nearest allowed value, duplicates kept on the first input) and the same
// conflict rules when a key or button is bound. The text written is byte-identical to
// mokctl::save()'s, so the game and the launcher can both edit the file.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace mokl
{
class IniFile;

namespace ctl
{
// PS2 pad inputs that can be bound (mokctl::Action, same order).
enum Action
{
    kActUp,
    kActDown,
    kActLeft,
    kActRight,
    kActCross,
    kActCircle,
    kActSquare,
    kActTriangle,
    kActL1,
    kActR1,
    kActL2,
    kActR2,
    kActL3,
    kActR3,
    kActStart,
    kActSelect,
    kActLsUp,
    kActLsDown,
    kActLsLeft,
    kActLsRight,
    kActRsUp,
    kActRsDown,
    kActRsLeft,
    kActRsRight,
    kActWalk,
    kActionCount
};

// Controller inputs, positional Xbox names (A = bottom face button on every pad).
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

// Stick and controller options (mokctl Option, same order). Stored as their value, not an index.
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
    kOptMouseLeft, // what each mouse button does: kMouseActions in launcher_controls.cpp
    kOptMouseRight,
    kOptMouseMiddle,
    kOptMouseBack,
    kOptMouseForward,
    kOptCount
};

struct KeyName
{
    int code;          // raylib / GLFW key code (what the game reads)
    const char *ini;   // pc_settings.ini name
    const char *shown; // name the game's menu shows
};
struct PadName
{
    const char *ini;
    const char *xbox;
    const char *ps;
};
struct ActionDef
{
    const char *ini;
    const char *label;
    int key0, key1; // default keys (raylib codes, 0 = none)
    int pad;        // default PadInput
    bool menuNeeded; // the menus need it: it may not be left without a key
    uint16_t mask;   // PS2 button bit, 0 for stick directions and WALK
};
struct OptionDef
{
    const char *ini;   // after "controls."
    const char *label; // as the game's menu
    std::vector<int> values;
    int def;
    const char *help;
};

const std::vector<KeyName> &keyNames();
const KeyName *findKey(int code);
int keyFromIniName(const std::string &name); // -1 when unknown
const PadName &padName(int input);
int padFromIniName(const std::string &name); // -1 when unknown
const ActionDef &action(int a);
const OptionDef &option(int o);
int optionIndex(int o, int value);          // index of the nearest allowed value
std::string optionText(int o, int value);   // value as the game's menu shows it

// GLFW's Win32 scancode table (bits 16..24 of WM_KEYDOWN's lParam, 0x1xx = extended), so a key
// pressed in the launcher binds the same key code the game (GLFW, layout positional) reads.
int keyFromScancode(int scancode); // 0 when the game cannot bind that key
int scancodeFromKey(int code);     // 0 when unknown
// The scancode GLFW derives from WM_KEYDOWN's lParam (vkScancode = MapVirtualKey fallback).
int scancodeFromMessage(uint32_t lParam, int vkScancode);

// XInput state -> controller input, in kPadNames order (the first one held wins, as the game's
// capture scans). Triggers count once past `triggerPct` percent of their travel. wButtons may
// include 0x0400 (GUIDE, from XInputGetStateEx). Returns kPadNone when nothing is held.
int padFromXInput(uint16_t wButtons, uint8_t leftTrigger, uint8_t rightTrigger, int triggerPct);
uint16_t xinputMask(int input); // XINPUT_GAMEPAD_* bit of a controller input (0 for none/LT/RT)

struct State
{
    std::array<std::array<int, 2>, kActionCount> keys{}; // 0 = empty; slot 0 is the newest
    std::array<int, kActionCount> pad{};
    std::array<int, kOptCount> opt{};

    State(); // defaults
    void defaultsKeys();
    void defaultsPad();
    void defaultsOptions();
};

// Result of a change, for the launcher to show (same cases as the game's hint lines).
struct Message
{
    int action = -1;
    bool keyboard = true;
    bool changed = false;
    std::string text;
};

// Reads the controls.* lines (missing lines take defaults; unknown names are skipped and noted in
// `warnings`); duplicates keep the first input, as the game does. Files older than controls.version=2 get
// today's default keys where the player has not chosen others, by the game's rules.
State loadControls(const IniFile &ini, std::vector<std::string> *warnings = nullptr);
State parseControlsText(const std::string &text, std::vector<std::string> *warnings = nullptr);
// The block mokctl::save writes (controls.version=2, 25 key lines, 25 pad lines, then the options).
std::string controlsIniText(const State &s);
// Removes every controls.* line and appends controlsIniText (as mokctl::save does).
void storeControls(IniFile &ini, const State &s);

// Conflict rules of mokctl (assignKeyLocked / assignPadLocked / clearBinding).
Message assignKey(State &s, int a, int code);
Message assignPad(State &s, int a, int input, bool psNames);
Message clearBinding(State &s, int a, bool keyboard, bool psNames);
std::string keysShown(const std::array<int, 2> &k); // "X, SPACE" or "NONE"
const char *padShown(int input, bool psNames);
} // namespace ctl
} // namespace mokl
