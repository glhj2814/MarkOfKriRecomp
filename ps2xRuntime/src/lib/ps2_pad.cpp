#include "runtime/ps2_pad.h"
#include "runtime/mok_controls.h"

// Keyboard and controller input goes through the bindings of PC SETTINGS > CONTROLS
// (mok_controls.cpp, stored as controls.* lines in pc_settings.ini). With no controls lines the
// bindings are:
//   keyboard   D-pad arrows, left stick W/A/S/D (half tilt with Left Ctrl), right stick I/J/K/L,
//              Cross X/Space, Circle C/Esc, Square Z/Num 0, Triangle V/Num 1, L1 Q, R1 E,
//              L2 Left Shift, R2 Right Shift, L3 F, R3 R, Start Enter, Select Tab
//   controller positional (A = Cross, B = Circle, X = Square, Y = Triangle, LB/RB = L1/R1,
//              LT/RT = L2/R2, sticks = sticks, View/Menu = Select/Start, stick presses = L3/R3)
bool PSPadBackend::readState(int /*port*/, int /*slot*/, uint8_t *data, size_t size)
{
    if (!data || size < 32)
        return false;
    mokctl::readPad(data);
    return true;
}
