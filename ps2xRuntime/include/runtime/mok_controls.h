#pragma once

// Controls for the Mark of Kri PC port: keyboard and controller remapping and stick settings.
//
// Every PS2 pad input (the sixteen buttons, the eight stick directions and a keyboard WALK
// modifier) can take up to two keyboard keys and one controller input. The controller's sticks
// drive the PS2 sticks with a deadzone, sensitivity, per-axis invert and an optional swap.
// Bindings live in pc_settings.ini as controls.* lines (see controls_design.md); the
// PC SETTINGS > CONTROLS pages edit them through the menu model below, and a launcher can edit
// the same lines while the game is closed.
//
// Thread use: readPad is called by the pad emulation (game thread); the menu functions by the
// PC SETTINGS script commands (game thread). Everything is guarded by one mutex.

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

namespace mokctl
{
    // PS2 pad inputs that can be bound.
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
        kActWalk, // keyboard/controller-button stick directions use the WALK TILT while held
        kActionCount
    };

    // CONTROLLER = AUTO with more than one connected: the one last used. down = what is held, a bit for each button.
    struct PadFollower
    {
        static constexpr int kPads = 4;
        struct Pad
        {
            bool there = false;
            uint32_t down = 0;
        };
        int active = -1;
        uint32_t before[kPads] = {};

        int follow(const Pad (&pads)[kPads])
        {
            if (active >= 0 && !pads[active].there)
                active = -1;
            for (int i = 0; i < kPads && active < 0; ++i)
                if (pads[i].there)
                    active = i;
            // Not while the present one is held: a tool like DS4Windows shows one controller as two, pressed together.
            for (int i = 0; i < kPads && active >= 0 && pads[active].down == 0; ++i)
                if (pads[i].there && (pads[i].down & ~before[i]) != 0)
                    active = i;
            for (int i = 0; i < kPads; ++i)
                before[i] = pads[i].there ? pads[i].down : ~0u; // held while it is connected: not a press
            return active;
        }
    };

    // Fills a 32-byte DualShock 2 status block: data[0] 0x01, data[1] 0x73, data[2..3] buttons
    // (active low), data[4..7] RX RY LX LY. All inputs read as released while a binding is being
    // captured and until every key and button is let go afterwards.
    void readPad(uint8_t *data);

    // The mouse moved this many pixels / a button was pressed (window thread). For the button icons.
    void noteMouse(float travel, bool click);

    // Once per window frame (window thread): holds and hides the pointer while the mouse plays (modern camera only).
    void windowFrame();

    // Loads the controls.* lines of pc_settings.ini (done on first use; call again to re-read).
    void load();
    // Rewrites the controls.* lines of pc_settings.ini and keeps every other line.
    void save();
    // Every key, button and option back to its default, written to the file. False if it could not be written.
    bool resetAll();
    // pc_settings.ini (working directory), and the lock every writer of that file takes.
    std::filesystem::path iniPath();
    std::mutex &iniFileMutex();

    // ------------------------------------------------------------------------------------------
    // Menu model for PC SETTINGS > CONTROLS (drawn by mok_pc_settings.cpp with the game's menus).
    // ------------------------------------------------------------------------------------------
    enum class Page
    {
        Controls = 0,   // links to the two binding pages, stick and controller options
        Keyboard = 1,   // one row per Action: up to two keys
        Controller = 2  // one row per Action: one controller input
    };
    enum class RowKind
    {
        Link,    // opens `link`
        Choice,  // left/right/cross cycle option `id` through `choices` values
        Binding, // cross captures a new input for action `id`, square clears / restores it
        Action   // RESET TO DEFAULTS for the page
    };
    struct MenuRow
    {
        std::string label;
        std::string value;
        std::string hint0;
        std::string hint1;
        RowKind kind = RowKind::Choice;
        bool enabled = true;
        int link = -1;    // Link: Page
        int id = -1;      // Choice: option id; Binding: Action
        int choices = 0;  // Choice: number of values
    };

    const char *pageTitle(Page page);
    std::vector<MenuRow> menuRows(Page page);
    // Every text a value of this page can show (keeps the value column still).
    std::vector<std::string> menuValueTexts(Page page);

    void changeChoice(int optionId, int dir); // saves
    void resetPage(Page page);                // saves

    // Binding capture. beginCapture starts listening (Keyboard page: keys; Controller page:
    // controller buttons and triggers). ESC cancels, so does 6 seconds without input. Call
    // updateCapture every menu tick until it returns Bound or Cancelled.
    enum class Capture
    {
        Idle,
        Waiting,
        Bound,
        Cancelled
    };
    void beginCapture(Page page, int action);
    Capture updateCapture();
    bool capturing();
    // Square on a binding row. Keyboard: removes the keys (refused for inputs the menus need).
    // Controller: puts back the default input.
    void clearBinding(Page page, int action);

    // Names used in pc_settings.ini (also for a launcher). Return nullptr / -1 when unknown.
    const char *actionIniName(int action);
    const char *keyIniName(int raylibKey);
    int keyFromIniName(const std::string &name);
}
