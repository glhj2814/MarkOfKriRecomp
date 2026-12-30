// Mark of Kri launcher: controls.* lines of pc_settings.ini. See launcher_controls.h.
#include "launcher_controls.h"
#include "launcher_core.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <sstream>

namespace mokl
{
namespace ctl
{
namespace
{
// raylib.h KeyboardKey values (= GLFW key codes).
enum : int
{
    K_SPACE = 32, K_APOSTROPHE = 39, K_COMMA = 44, K_MINUS = 45, K_PERIOD = 46, K_SLASH = 47,
    K_0 = 48, K_SEMICOLON = 59, K_EQUAL = 61, K_A = 65,
    K_LEFT_BRACKET = 91, K_BACKSLASH = 92, K_RIGHT_BRACKET = 93, K_GRAVE = 96,
    K_ESCAPE = 256, K_ENTER = 257, K_TAB = 258, K_BACKSPACE = 259, K_INSERT = 260, K_DELETE = 261,
    K_RIGHT = 262, K_LEFT = 263, K_DOWN = 264, K_UP = 265, K_PAGE_UP = 266, K_PAGE_DOWN = 267,
    K_HOME = 268, K_END = 269, K_CAPS_LOCK = 280, K_SCROLL_LOCK = 281, K_NUM_LOCK = 282,
    K_PAUSE = 284, K_F1 = 290,
    K_KP_0 = 320, K_KP_DECIMAL = 330, K_KP_DIVIDE = 331, K_KP_MULTIPLY = 332, K_KP_SUBTRACT = 333,
    K_KP_ADD = 334, K_KP_ENTER = 335, K_KP_EQUAL = 336,
    K_LEFT_SHIFT = 340, K_LEFT_CONTROL = 341, K_LEFT_ALT = 342, K_RIGHT_SHIFT = 344,
    K_RIGHT_CONTROL = 345, K_RIGHT_ALT = 346, K_KB_MENU = 348,
};

std::vector<KeyName> buildKeyNames()
{
    // Same entries and order as kKeyNames in mok_controls.cpp.
    static const char *letters[26][2] = {{"A", "A"}, {"B", "B"}, {"C", "C"}, {"D", "D"}, {"E", "E"}, {"F", "F"}, {"G", "G"},
                                         {"H", "H"}, {"I", "I"}, {"J", "J"}, {"K", "K"}, {"L", "L"}, {"M", "M"}, {"N", "N"},
                                         {"O", "O"}, {"P", "P"}, {"Q", "Q"}, {"R", "R"}, {"S", "S"}, {"T", "T"}, {"U", "U"},
                                         {"V", "V"}, {"W", "W"}, {"X", "X"}, {"Y", "Y"}, {"Z", "Z"}};
    static const char *digits[10] = {"0", "1", "2", "3", "4", "5", "6", "7", "8", "9"};
    static const char *fkeys[12] = {"F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "F9", "F10", "F11", "F12"};
    static const char *kpIni[10] = {"KP_0", "KP_1", "KP_2", "KP_3", "KP_4", "KP_5", "KP_6", "KP_7", "KP_8", "KP_9"};
    static const char *kpShown[10] = {"NUM 0", "NUM 1", "NUM 2", "NUM 3", "NUM 4", "NUM 5", "NUM 6", "NUM 7", "NUM 8", "NUM 9"};
    std::vector<KeyName> v;
    for (int i = 0; i < 26; ++i)
        v.push_back({K_A + i, letters[i][0], letters[i][1]});
    for (int i = 0; i < 10; ++i)
        v.push_back({K_0 + i, digits[i], digits[i]});
    const KeyName mid[] = {
        {K_SPACE, "SPACE", "SPACE"},
        {K_ESCAPE, "ESCAPE", "ESC"},
        {K_ENTER, "ENTER", "ENTER"},
        {K_TAB, "TAB", "TAB"},
        {K_BACKSPACE, "BACKSPACE", "BACKSPACE"},
        {K_INSERT, "INSERT", "INSERT"},
        {K_DELETE, "DELETE", "DELETE"},
        {K_RIGHT, "RIGHT", "RIGHT"},
        {K_LEFT, "LEFT", "LEFT"},
        {K_DOWN, "DOWN", "DOWN"},
        {K_UP, "UP", "UP"},
        {K_PAGE_UP, "PAGE_UP", "PAGE UP"},
        {K_PAGE_DOWN, "PAGE_DOWN", "PAGE DOWN"},
        {K_HOME, "HOME", "HOME"},
        {K_END, "END", "END"},
        {K_CAPS_LOCK, "CAPS_LOCK", "CAPS LOCK"},
        {K_SCROLL_LOCK, "SCROLL_LOCK", "SCROLL LK"},
        {K_NUM_LOCK, "NUM_LOCK", "NUM LOCK"},
        {K_PAUSE, "PAUSE", "PAUSE"},
    };
    v.insert(v.end(), std::begin(mid), std::end(mid));
    for (int i = 0; i < 12; ++i)
        v.push_back({K_F1 + i, fkeys[i], fkeys[i]});
    const KeyName mods[] = {
        {K_LEFT_SHIFT, "LEFT_SHIFT", "L SHIFT"},       {K_LEFT_CONTROL, "LEFT_CONTROL", "L CTRL"},
        {K_LEFT_ALT, "LEFT_ALT", "L ALT"},             {K_RIGHT_SHIFT, "RIGHT_SHIFT", "R SHIFT"},
        {K_RIGHT_CONTROL, "RIGHT_CONTROL", "R CTRL"}, {K_RIGHT_ALT, "RIGHT_ALT", "R ALT"},
        {K_KB_MENU, "MENU", "MENU KEY"},
    };
    v.insert(v.end(), std::begin(mods), std::end(mods));
    for (int i = 0; i < 10; ++i)
        v.push_back({K_KP_0 + i, kpIni[i], kpShown[i]});
    const KeyName rest[] = {
        {K_KP_DECIMAL, "KP_DECIMAL", "NUM ."},
        {K_KP_DIVIDE, "KP_DIVIDE", "NUM DIV"},
        {K_KP_MULTIPLY, "KP_MULTIPLY", "NUM MUL"},
        {K_KP_SUBTRACT, "KP_SUBTRACT", "NUM -"},
        {K_KP_ADD, "KP_ADD", "NUM PLUS"},
        {K_KP_ENTER, "KP_ENTER", "NUM ENTER"},
        {K_KP_EQUAL, "KP_EQUAL", "NUM EQUAL"},
        {K_APOSTROPHE, "APOSTROPHE", "QUOTE"},
        {K_COMMA, "COMMA", "COMMA"},
        {K_MINUS, "MINUS", "MINUS"},
        {K_PERIOD, "PERIOD", "PERIOD"},
        {K_SLASH, "SLASH", "SLASH"},
        {K_SEMICOLON, "SEMICOLON", "SEMICOLON"},
        {K_EQUAL, "EQUAL", "EQUALS"},
        {K_LEFT_BRACKET, "LEFT_BRACKET", "L BRACKET"},
        {K_BACKSLASH, "BACKSLASH", "BACKSLASH"},
        {K_RIGHT_BRACKET, "RIGHT_BRACKET", "R BRACKET"},
        {K_GRAVE, "GRAVE", "GRAVE"},
    };
    v.insert(v.end(), std::begin(rest), std::end(rest));
    return v;
}

const PadName kPadNames[kPadInputCount] = {
    {"NONE", "NONE", "NONE"},
    {"A", "A", "CROSS"},
    {"B", "B", "CIRCLE"},
    {"X", "X", "SQUARE"},
    {"Y", "Y", "TRIANGLE"},
    {"LB", "LB", "L1"},
    {"RB", "RB", "R1"},
    {"LT", "LT", "L2"},
    {"RT", "RT", "R2"},
    {"BACK", "VIEW", "SHARE"},
    {"START", "MENU", "OPTIONS"},
    {"GUIDE", "GUIDE", "PS BUTTON"},
    {"LS", "L STICK", "L3"},
    {"RS", "R STICK", "R3"},
    {"DPAD_UP", "D-PAD UP", "D-PAD UP"},
    {"DPAD_DOWN", "D-PAD DOWN", "D-PAD DOWN"},
    {"DPAD_LEFT", "D-PAD LEFT", "D-PAD LEFT"},
    {"DPAD_RIGHT", "D-PAD RIGHT", "D-PAD RIGHT"},
};

const ActionDef kActions[kActionCount] = {
    {"up", "D-PAD UP", K_UP, 0, kPadDUp, true, 0x0010u},
    {"down", "D-PAD DOWN", K_DOWN, 0, kPadDDown, true, 0x0040u},
    {"left", "D-PAD LEFT", K_LEFT, 0, kPadDLeft, true, 0x0080u},
    {"right", "D-PAD RIGHT", K_RIGHT, 0, kPadDRight, true, 0x0020u},
    {"cross", "CROSS", K_A + ('X' - 'A'), K_SPACE, kPadA, true, 0x4000u},
    {"circle", "CIRCLE", K_A + ('C' - 'A'), K_ESCAPE, kPadB, true, 0x2000u},
    {"square", "SQUARE", K_A + ('Z' - 'A'), K_KP_0, kPadX, false, 0x8000u},
    {"triangle", "TRIANGLE", K_A + ('V' - 'A'), K_KP_0 + 1, kPadY, true, 0x1000u},
    {"l1", "L1", K_A + ('Q' - 'A'), 0, kPadLB, false, 0x0400u},
    {"r1", "R1", K_A + ('E' - 'A'), 0, kPadRB, false, 0x0800u},
    {"l2", "L2", K_LEFT_SHIFT, 0, kPadLT, false, 0x0100u},
    {"r2", "R2", K_RIGHT_SHIFT, 0, kPadRT, false, 0x0200u},
    {"l3", "L3", 'F', 0, kPadLS, false, 0x0002u},
    {"r3", "R3", 'R', 0, kPadRS, false, 0x0004u},
    {"start", "START", K_ENTER, 0, kPadStart, true, 0x0008u},
    {"select", "SELECT", K_TAB, 0, kPadBack, false, 0x0001u},
    {"ls_up", "LEFT STICK UP", 'W', 0, kPadNone, false, 0},
    {"ls_down", "LEFT STICK DOWN", 'S', 0, kPadNone, false, 0},
    {"ls_left", "LEFT STICK LEFT", 'A', 0, kPadNone, false, 0},
    {"ls_right", "LEFT STICK RIGHT", 'D', 0, kPadNone, false, 0},
    {"rs_up", "RIGHT STICK UP", 'I', 0, kPadNone, false, 0},
    {"rs_down", "RIGHT STICK DOWN", 'K', 0, kPadNone, false, 0},
    {"rs_left", "RIGHT STICK LEFT", 'J', 0, kPadNone, false, 0},
    {"rs_right", "RIGHT STICK RIGHT", 'L', 0, kPadNone, false, 0},
    {"walk", "WALK", K_LEFT_CONTROL, 0, kPadNone, false, 0},
};

// What a mouse button can do: the option's value is the index here (kMouseActions in mok_controls.cpp).
const int kMouseActions[] = {-1, kActCross, kActCircle, kActSquare, kActTriangle, kActL1, kActR1, kActL2, kActR2,
                             kActL3, kActR3, kActStart, kActSelect, kActUp, kActDown, kActLeft, kActRight, kActWalk};

const std::vector<OptionDef> &options()
{
    static const std::vector<OptionDef> o = {
        {"gamepad", "CONTROLLER", {-1, 0, 1, 2, 3}, -1, "Which controller plays. Auto takes the one last used."},
        {"pad_labels", "BUTTON NAMES", {0, 1, 2}, 0,
         "Names shown for controller buttons. Auto picks PlayStation names for a Sony controller."},
        {"button_icons", "BUTTON ICONS", {0, 1, 2, 3}, 0,
         "Button pictures in the game. Auto shows the buttons of the controller, or the keys, you play with."},
        {"deadzone", "STICK DEADZONE", {0, 5, 10, 15, 20, 25, 30, 35, 40, 45, 50}, 10,
         "Percent of stick travel ignored (radial); raise it if the character drifts."},
        {"sensitivity", "STICK SENSITIVITY", {50, 60, 70, 80, 90, 100, 110, 120, 130, 140, 150, 175, 200}, 100,
         "Above 1.0x the sticks reach full tilt sooner."},
        {"invert_left", "INVERT LEFT STICK", {0, 1, 2, 3}, 0, "Flips the PS2 left stick (movement)."},
        {"invert_right", "INVERT RIGHT STICK", {0, 1, 2, 3}, 0, "Flips the PS2 right stick (targeting)."},
        {"swap_sticks", "SWAP STICKS", {0, 1}, 0, "Move with the right stick, target with the left."},
        {"trigger_threshold", "L2 R2 PRESS POINT", {25, 40, 55, 70, 85}, 55,
         "How far a trigger goes down before it counts (percent)."},
        {"walk_tilt", "WALK TILT", {20, 30, 40, 50, 60, 70, 80}, 50,
         "Stick tilt from keys or buttons while WALK is held (percent)."},
        {"background_input", "BACKGROUND INPUT", {0, 1}, 1,
         "Read the controller when the game window is not in front."},
        {"rumble", "RUMBLE", {0, 1}, 1,
         "Vibration, for Xbox type (XInput) controllers. The game's own vibration option must be on too."},
        {"modern_camera", "MODERN CAMERA", {0, 1}, 0,
         "The right stick or the mouse turns the camera around the player. Hold L1 (LB) and move it to target enemies; tap L1 to look around."},
        {"camera_speed_x", "CAMERA SPEED X", {50, 60, 70, 80, 90, 100, 110, 120, 130, 140, 150, 175, 200}, 100,
         "How fast the modern camera turns left and right."},
        {"camera_speed_y", "CAMERA SPEED Y", {50, 60, 70, 80, 90, 100, 110, 120, 130, 140, 150, 175, 200}, 100,
         "How fast the modern camera moves up and down."},
        {"camera_invert", "INVERT CAMERA", {0, 1, 2, 3}, 0, "Flips the right stick and the mouse, for the modern camera only."},
        {"mouse_sensitivity", "MOUSE SENSITIVITY", {10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 120, 140, 160, 180, 200, 250, 300, 400}, 100,
         "How far the modern camera turns with the mouse. Lower it for a mouse with a high DPI setting."},
        {"mouse_left", "MOUSE LEFT", {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17}, 1,
         "What the left mouse button does while you play with the modern camera on. In menus it does nothing."},
        {"mouse_right", "MOUSE RIGHT", {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17}, 5,
         "What the right mouse button does. On L1, holding it targets with the mouse, and aims with the bow."},
        {"mouse_middle", "MOUSE MIDDLE", {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17}, 6,
         "What the middle mouse button does while you play with the modern camera on."},
        {"mouse_back", "MOUSE BACK", {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17}, 3,
         "What the rear thumb button (mouse 4) does while you play with the modern camera on."},
        {"mouse_forward", "MOUSE FORWARD", {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17}, 2,
         "What the front thumb button (mouse 5) does while you play with the modern camera on."},
    };
    return o;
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

void compact(std::array<int, 2> &k)
{
    if (k[0] == 0 || k[0] == k[1])
    {
        k[0] = k[1];
        k[1] = 0;
    }
}

void dedupe(State &s, std::vector<std::string> *warnings)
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
                        if (warnings)
                            warnings->push_back(std::string("key ") + (findKey(k) ? findKey(k)->ini : "?") +
                                                " is bound twice; kept on " + kActions[a].ini);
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

} // namespace

const std::vector<KeyName> &keyNames()
{
    static const std::vector<KeyName> v = buildKeyNames();
    return v;
}
const KeyName *findKey(int code)
{
    for (const KeyName &k : keyNames())
        if (k.code == code)
            return &k;
    return nullptr;
}
int keyFromIniName(const std::string &name)
{
    const std::string n = upper(trim(name));
    for (const KeyName &k : keyNames())
        if (n == k.ini)
            return k.code;
    return -1;
}
const PadName &padName(int input) { return kPadNames[std::clamp(input, 0, kPadInputCount - 1)]; }
int padFromIniName(const std::string &name)
{
    const std::string n = upper(trim(name));
    for (int i = 0; i < kPadInputCount; ++i)
        if (n == kPadNames[i].ini)
            return i;
    return -1;
}
const ActionDef &action(int a) { return kActions[std::clamp(a, 0, kActionCount - 1)]; }
const OptionDef &option(int o) { return options()[std::clamp(o, 0, kOptCount - 1)]; }

int optionIndex(int o, int value)
{
    const OptionDef &d = option(o);
    int best = 0;
    for (int i = 1; i < static_cast<int>(d.values.size()); ++i)
        if (std::abs(d.values[i] - value) < std::abs(d.values[best] - value))
            best = i;
    return best;
}

std::string optionText(int o, int v)
{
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
        return v > 0 && v < static_cast<int>(std::size(kMouseActions)) ? kActions[kMouseActions[v]].label : "NONE";
    default:
        return std::to_string(v);
    }
}

// GLFW win32_init.c createKeyTables, limited to the keys the game can bind.
int keyFromScancode(int sc)
{
    static const int table[][2] = {
        {0x00B, K_0},          {0x002, K_0 + 1},      {0x003, K_0 + 2},      {0x004, K_0 + 3},      {0x005, K_0 + 4},
        {0x006, K_0 + 5},      {0x007, K_0 + 6},      {0x008, K_0 + 7},      {0x009, K_0 + 8},      {0x00A, K_0 + 9},
        {0x01E, 'A'},          {0x030, 'B'},          {0x02E, 'C'},          {0x020, 'D'},          {0x012, 'E'},
        {0x021, 'F'},          {0x022, 'G'},          {0x023, 'H'},          {0x017, 'I'},          {0x024, 'J'},
        {0x025, 'K'},          {0x026, 'L'},          {0x032, 'M'},          {0x031, 'N'},          {0x018, 'O'},
        {0x019, 'P'},          {0x010, 'Q'},          {0x013, 'R'},          {0x01F, 'S'},          {0x014, 'T'},
        {0x016, 'U'},          {0x02F, 'V'},          {0x011, 'W'},          {0x02D, 'X'},          {0x015, 'Y'},
        {0x02C, 'Z'},          {0x028, K_APOSTROPHE}, {0x02B, K_BACKSLASH},  {0x033, K_COMMA},      {0x00D, K_EQUAL},
        {0x029, K_GRAVE},      {0x01A, K_LEFT_BRACKET}, {0x00C, K_MINUS},    {0x034, K_PERIOD},     {0x01B, K_RIGHT_BRACKET},
        {0x027, K_SEMICOLON},  {0x035, K_SLASH},      {0x00E, K_BACKSPACE},  {0x153, K_DELETE},     {0x14F, K_END},
        {0x01C, K_ENTER},      {0x001, K_ESCAPE},     {0x147, K_HOME},       {0x152, K_INSERT},     {0x15D, K_KB_MENU},
        {0x151, K_PAGE_DOWN},  {0x149, K_PAGE_UP},    {0x045, K_PAUSE},      {0x039, K_SPACE},      {0x00F, K_TAB},
        {0x03A, K_CAPS_LOCK},  {0x145, K_NUM_LOCK},   {0x046, K_SCROLL_LOCK}, {0x03B, K_F1},        {0x03C, K_F1 + 1},
        {0x03D, K_F1 + 2},     {0x03E, K_F1 + 3},     {0x03F, K_F1 + 4},     {0x040, K_F1 + 5},     {0x041, K_F1 + 6},
        {0x042, K_F1 + 7},     {0x043, K_F1 + 8},     {0x044, K_F1 + 9},     {0x057, K_F1 + 10},    {0x058, K_F1 + 11},
        {0x038, K_LEFT_ALT},   {0x01D, K_LEFT_CONTROL}, {0x02A, K_LEFT_SHIFT}, {0x138, K_RIGHT_ALT}, {0x11D, K_RIGHT_CONTROL},
        {0x036, K_RIGHT_SHIFT}, {0x150, K_DOWN},      {0x14B, K_LEFT},       {0x14D, K_RIGHT},      {0x148, K_UP},
        {0x052, K_KP_0},       {0x04F, K_KP_0 + 1},   {0x050, K_KP_0 + 2},   {0x051, K_KP_0 + 3},   {0x04B, K_KP_0 + 4},
        {0x04C, K_KP_0 + 5},   {0x04D, K_KP_0 + 6},   {0x047, K_KP_0 + 7},   {0x048, K_KP_0 + 8},   {0x049, K_KP_0 + 9},
        {0x04E, K_KP_ADD},     {0x053, K_KP_DECIMAL}, {0x135, K_KP_DIVIDE},  {0x11C, K_KP_ENTER},   {0x059, K_KP_EQUAL},
        {0x037, K_KP_MULTIPLY}, {0x04A, K_KP_SUBTRACT},
    };
    for (const auto &e : table)
        if (e[0] == sc)
            return e[1];
    return 0;
}
int scancodeFromMessage(uint32_t lParam, int vkScancode)
{
    int sc = static_cast<int>((lParam >> 16) & 0x1FF);
    if (sc == 0)
        sc = vkScancode;
    if (sc == 0x054) // Alt+PrtSc
        sc = 0x137;
    if (sc == 0x146) // Ctrl+Pause
        sc = 0x045;
    if (sc == 0x136) // some IMEs: right shift
        sc = 0x036;
    return sc;
}
int scancodeFromKey(int code)
{
    for (int sc = 1; sc < 0x200; ++sc)
        if (keyFromScancode(sc) == code)
            return sc;
    return 0;
}

uint16_t xinputMask(int input)
{
    switch (input)
    {
    case kPadA: return 0x1000;
    case kPadB: return 0x2000;
    case kPadX: return 0x4000;
    case kPadY: return 0x8000;
    case kPadLB: return 0x0100;
    case kPadRB: return 0x0200;
    case kPadBack: return 0x0020;
    case kPadStart: return 0x0010;
    case kPadGuide: return 0x0400;
    case kPadLS: return 0x0040;
    case kPadRS: return 0x0080;
    case kPadDUp: return 0x0001;
    case kPadDDown: return 0x0002;
    case kPadDLeft: return 0x0004;
    case kPadDRight: return 0x0008;
    default: return 0;
    }
}

int padFromXInput(uint16_t wButtons, uint8_t leftTrigger, uint8_t rightTrigger, int triggerPct)
{
    for (int i = kPadNone + 1; i < kPadInputCount; ++i)
    {
        bool down;
        if (i == kPadLT)
            down = leftTrigger * 100.0f / 255.0f >= static_cast<float>(triggerPct);
        else if (i == kPadRT)
            down = rightTrigger * 100.0f / 255.0f >= static_cast<float>(triggerPct);
        else
            down = (wButtons & xinputMask(i)) != 0;
        if (down)
            return i;
    }
    return kPadNone;
}

State::State()
{
    defaultsKeys();
    defaultsPad();
    defaultsOptions();
}
void State::defaultsKeys()
{
    for (int a = 0; a < kActionCount; ++a)
        keys[a] = {kActions[a].key0, kActions[a].key1};
}
void State::defaultsPad()
{
    for (int a = 0; a < kActionCount; ++a)
        pad[a] = kActions[a].pad;
}
void State::defaultsOptions()
{
    for (int o = 0; o < kOptCount; ++o)
        opt[o] = options()[o].def;
}

namespace
{
// One controls.* line (mokctl loadLocked).
void applyLine(State &s, const std::string &rawLine, std::vector<std::string> *warnings)
{
    const std::string line = trim(rawLine);
    const size_t eq = line.find('=');
    if (line.empty() || line[0] == '#' || eq == std::string::npos)
        return;
    const std::string key = trim(line.substr(0, eq));
    const std::string val = trim(line.substr(eq + 1));
    if (key.compare(0, 9, "controls.") != 0)
        return;
    const std::string k = key.substr(9);
    auto warn = [&](const std::string &w) {
        if (warnings)
            warnings->push_back(w);
    };
    if (k.compare(0, 4, "key.") == 0 || k.compare(0, 4, "pad.") == 0)
    {
        const std::string act = k.substr(4);
        int a = -1;
        for (int i = 0; i < kActionCount; ++i)
            if (act == kActions[i].ini)
                a = i;
        if (a < 0)
        {
            warn("unknown input in " + key);
            return;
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
                    warn("unknown key '" + item + "' in " + key);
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
                warn("unknown controller input '" + val + "' in " + key);
            else
                s.pad[a] = p;
        }
        return;
    }
    bool known = (k == "version");
    for (int o = 0; o < kOptCount; ++o)
        if (k == options()[o].ini)
        {
            s.opt[o] = options()[o].values[optionIndex(o, std::atoi(val.c_str()))];
            known = true;
        }
    if (!known)
        warn("unknown setting " + key);
}

// controls.version: 1 had W/A/S/D as second keys of the D-pad and no keys on the sticks, L3, R3 and WALK.
constexpr int kControlsVersion = 2;

// Key defaults of a version 1 file (mokctl version1Keys).
std::array<int, 2> version1Keys(int a)
{
    switch (a)
    {
    case kActUp: return {K_UP, 'W'};
    case kActDown: return {K_DOWN, 'S'};
    case kActLeft: return {K_LEFT, 'A'};
    case kActRight: return {K_RIGHT, 'D'};
    case kActL3:
    case kActR3:
    case kActWalk: return {0, 0};
    default:
        if (a >= kActLsUp && a <= kActRsRight)
            return {0, 0};
        return {kActions[a].key0, kActions[a].key1};
    }
}

// The game's rules (mokctl migrateKeys): W/A/S/D move to the left stick only if all four D-pad rows are the old
// defaults and the left stick has no keys; the right stick, L3, R3 and WALK get their keys only where they have
// none and the key is free.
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

State loadLines(const std::vector<std::string> &lines, std::vector<std::string> *warnings)
{
    // The version decides what a missing line means, so it is looked for first (none = 1).
    int version = 1;
    for (const std::string &l : lines)
    {
        const size_t eq = l.find('=');
        if (eq != std::string::npos && trim(l.substr(0, eq)) == "controls.version")
            version = std::atoi(l.c_str() + eq + 1);
    }
    State s;
    const bool old = version < 2;
    if (old)
        for (int a = 0; a < kActionCount; ++a)
            s.keys[a] = version1Keys(a);
    for (const std::string &l : lines)
        applyLine(s, l, warnings);
    dedupe(s, warnings);
    if (old)
        migrateKeys(s);
    return s;
}
} // namespace

State loadControls(const IniFile &ini, std::vector<std::string> *warnings)
{
    return loadLines(ini.lines(), warnings);
}

State parseControlsText(const std::string &text, std::vector<std::string> *warnings)
{
    std::vector<std::string> lines;
    std::stringstream ss(text);
    std::string line;
    while (std::getline(ss, line))
        lines.push_back(line);
    return loadLines(lines, warnings);
}

std::string controlsIniText(const State &s)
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
        o << "controls." << options()[i].ini << "=" << s.opt[i] << "\n";
    return o.str();
}

void storeControls(IniFile &ini, const State &s)
{
    // mokctl writeIni: drop every controls.* line, keep the rest in order, append the block.
    std::vector<std::string> keep;
    for (const std::string &l : ini.lines())
        if (trim(l).compare(0, 9, "controls.") != 0)
            keep.push_back(l);
    if (keep.empty())
        keep.push_back(kPcSettingsHeader);
    std::stringstream ss(controlsIniText(s));
    std::string line;
    while (std::getline(ss, line))
        keep.push_back(line);
    ini.lines() = std::move(keep);
}

std::string keysShown(const std::array<int, 2> &k)
{
    std::string t;
    for (int code : k)
        if (const KeyName *kn = code ? findKey(code) : nullptr)
            t += (t.empty() ? "" : ", ") + std::string(kn->shown);
    return t.empty() ? "NONE" : t;
}
const char *padShown(int input, bool ps)
{
    const PadName &p = padName(input);
    return ps ? p.ps : p.xbox;
}

Message assignKey(State &s, int a, int code)
{
    Message m;
    m.action = a;
    m.keyboard = true;
    if (a < 0 || a >= kActionCount || !findKey(code))
    {
        m.text = "That key cannot be bound.";
        return m;
    }
    const std::string name = findKey(code)->shown;
    auto &mine = s.keys[a];
    if (mine[0] == code)
    {
        m.text = name + " is already set.";
        return m;
    }
    if (mine[1] == code)
    {
        std::swap(mine[0], mine[1]);
        m.changed = true;
        m.text = name + " is now the first key.";
        return m;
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
                m.text = name + " is the only key for " + kActions[from].label + ": not changed.";
                return m;
            }
            theirs = {giveBack, 0};
            mine = (giveBack == mine[0]) ? std::array<int, 2>{code, 0} : std::array<int, 2>{code, mine[0]};
            m.changed = true;
            m.text = name + " swapped with " + kActions[from].label + ".";
            return m;
        }
        m.text = name + " moved from " + kActions[from].label + ".";
    }
    else
        m.text = name + " set.";
    mine = {code, mine[0]};
    m.changed = true;
    return m;
}

Message assignPad(State &s, int a, int input, bool ps)
{
    Message m;
    m.action = a;
    m.keyboard = false;
    if (a < 0 || a >= kActionCount || input < 0 || input >= kPadInputCount)
        return m;
    const std::string name = padShown(input, ps);
    if (s.pad[a] == input)
    {
        m.text = name + " is already set.";
        return m;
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
            m.text = name + " is needed by " + kActions[from].label + ": not changed.";
            return m;
        }
        s.pad[from] = s.pad[a];
        m.text = name + (s.pad[from] == kPadNone ? " moved from " : " swapped with ") + kActions[from].label + ".";
    }
    else
        m.text = input == kPadNone ? std::string("Cleared.") : name + " set.";
    s.pad[a] = input;
    m.changed = true;
    return m;
}

Message clearBinding(State &s, int a, bool keyboard, bool ps)
{
    Message m;
    m.action = a;
    m.keyboard = keyboard;
    if (a < 0 || a >= kActionCount)
        return m;
    if (keyboard)
    {
        if (kActions[a].menuNeeded)
        {
            m.text = std::string(kActions[a].label) + " needs a key: set another one instead.";
            return m;
        }
        if (s.keys[a][0] == 0 && s.keys[a][1] == 0)
        {
            m.text = "No keys to clear.";
            return m;
        }
        s.keys[a] = {0, 0};
        m.changed = true;
        m.text = "Keys cleared.";
        return m;
    }
    // Controller: put the default input back (with the usual swap rules).
    m = assignPad(s, a, kActions[a].pad, ps);
    if (m.changed && m.text.find(" moved from ") == std::string::npos && m.text.find(" swapped with ") == std::string::npos)
        m.text = "Default put back.";
    return m;
}
} // namespace ctl
} // namespace mokl
