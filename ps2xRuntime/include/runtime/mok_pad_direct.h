#pragma once

// Low-latency host input for mok_controls.cpp.
//
// raylib refreshes its controller and keyboard state once per window frame, so what the game reads can be a
// whole frame old and a press shorter than a frame can vanish. This module reads XInput (and the bound keys that
// Windows can report without ambiguity) at the moment the game reads the pad, and a light sampler thread (4 ms)
// remembers presses that begin and end between two game reads.
//
// It has no bindings and knows no raylib functions: mok_controls.cpp decides which controller plays and applies
// the bindings, and falls back to raylib for everything this module cannot answer for certain.
//
// It also drives the vibration motors of that XInput controller (raylib cannot). The sampler thread sends the
// values, and turns the motors off when the game stops reading the pad, its window is not in front, the controller
// changes or nothing new was asked for a while.
//
//   PS2X_PAD_DIRECT=0   raylib state only, as before (also turns the sampler and the vibration off)
//   PS2X_PAD_LATENCY=1  summary on stderr every 5 s (works with PS2X_PAD_DIRECT=0 too, for comparison)

#include <cstdint>

namespace mokpad
{
    // Bit numbers of Result::padDown: the order of PadInput in mok_controls.cpp (bit 0, "none", is never set).
    enum Bit
    {
        kNone,
        kA,
        kB,
        kX,
        kY,
        kLB,
        kRB,
        kLT,
        kRT,
        kBack,
        kStart,
        kGuide, // XInput does not report it; raylib does not either
        kLS,
        kRS,
        kDUp,
        kDDown,
        kDLeft,
        kDRight,
        kBitCount
    };
    constexpr int kMaxKeys = 64;

    struct Request
    {
        void *window = nullptr;        // game window (HWND); null: leave the keyboard to raylib
        bool wantPad = false;          // a controller plays now (chosen, connected, focus rule passed) and raylib's
                                       // list says it is the only XInput one
        bool rumble = false;           // the player wants vibration
        int triggerPercent = 55;       // trigger travel that counts as pressed
        const int *keys = nullptr;     // bound keys, raylib codes, 0 = empty
        const bool *raylibDown = nullptr; // raylib's state of the same keys
        int keyCount = 0;
    };
    struct Result
    {
        bool pad = false;              // false: use raylib for the controller
        uint32_t padDown = 0;          // 1 << Bit
        float axis[6] = {0, 0, 0, 0, -1, -1}; // raylib's order, signs and scale
        bool keyDown[kMaxKeys] = {};   // always valid for Request::keyCount entries
    };

    bool direct();  // PS2X_PAD_DIRECT is not 0 and this is Windows
    bool logging(); // PS2X_PAD_LATENCY=1

    // One game read. Fresh state, plus every press since the previous read that is not older than 250 ms.
    void read(const Request &rq, Result &out);
    // The state at this moment without using up remembered presses (binding capture and suppression).
    void peek(const Request &rq, Result &out);

    // What the game asks of the DualShock 2's motors: small on or off, large 0..255. Kept until the next call.
    void setMotors(bool small, uint8_t large);
    // The program is about to end: motors off now and for good.
    void stopMotors();

    // One of the game's windows is the one in front: the picture has a window of its own with HDR.
    bool gameInFront();

    // Unit tests: a made-up controller in place of XInput's and of the window in front. Null takes it away again and
    // leaves no controller at all. Windows only; elsewhere there is no vibration to test.
    struct TestController
    {
        bool (*connected)(uint32_t slot);
        void (*vibrate)(uint32_t slot, uint16_t low, uint16_t high);
        void *(*windowInFront)();
    };
    void useTestController(const TestController *controller);

    // PS2X_PAD_LATENCY: what the game was given in this read. padFromDirect tells which source it came from.
    void logGameRead(bool padFromDirect, uint32_t padDown, const Request &rq, const bool *keyDown);
}
