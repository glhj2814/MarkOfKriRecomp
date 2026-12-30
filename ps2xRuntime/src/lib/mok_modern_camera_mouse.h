#pragma once

// The mouse for the modern camera: raw movement and buttons, and the pointer lock. Included by mok_modern_camera.cpp.
//
// A thread of its own receives Windows' raw input, so nothing depends on how often the window or the game runs, on
// pointer acceleration or on the edge of the screen. The same thread holds the pointer: every few milliseconds it asks
// whether the game is really being played in the window in front, and lets go as soon as it is not, even if the window
// or the game hangs. It starts the first time the modern camera is on; without the option nothing here ever runs.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace mokcam::mouse
{
#if defined(_WIN32)
    using Wanted = bool (*)(); // the game is being played with the modern camera (called without any lock held)

    struct State
    {
        Wanted wanted = nullptr;
        std::atomic<HWND> window{nullptr};
        std::atomic<int64_t> beat{0}; // when the window thread last came by, ms
        std::atomic<bool> captured{false};
        std::atomic<int64_t> x{0}, y{0}; // counts since they were last taken
        std::atomic<uint32_t> down{0}, pressed{0}; // bit 0 left, 1 right, 2 middle, 3 back, 4 forward

        // Mouse thread only.
        HWND sink = nullptr;
        RECT clip{};
        bool haveAbsolute = false;
        LONG absoluteX = 0, absoluteY = 0;
        bool failed = false;
    };
    // Never destroyed: the thread runs until the process ends.
    inline State &state()
    {
        static State *s = new State;
        return *s;
    }

    inline int64_t nowMs()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    inline bool inFront(const State &s, HWND window)
    {
        if (!window || GetForegroundWindow() != window || IsIconic(window) || nowMs() - s.beat.load() > 500)
            return false;
        // The player moves or resizes the window, or has its menu open.
        GUITHREADINFO gui{};
        gui.cbSize = sizeof(gui);
        return !GetGUIThreadInfo(GetWindowThreadProcessId(window, nullptr), &gui) ||
               (gui.flags & (GUI_INMOVESIZE | GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE)) == 0;
    }

    // Holds the pointer on one spot inside the picture, wherever the window is now.
    inline void hold(State &s, HWND window)
    {
        RECT r{};
        if (!GetClientRect(window, &r))
            return;
        MapWindowPoints(window, nullptr, reinterpret_cast<POINT *>(&r), 2);
        InflateRect(&r, -8, -8);
        if (r.right <= r.left || r.bottom <= r.top)
            return;
        POINT at{s.clip.left, s.clip.top};
        if (IsRectEmpty(&s.clip))
            GetCursorPos(&at);
        if (!PtInRect(&r, at))
            at = {(r.left + r.right) / 2, (r.top + r.bottom) / 2};
        s.clip = {at.x, at.y, at.x + 1, at.y + 1};
        RECT now{};
        if (!GetClipCursor(&now) || !EqualRect(&now, &s.clip)) // Windows drops it now and then
            ClipCursor(&s.clip);
    }

    inline void capture(State &s, HWND window)
    {
        const RAWINPUTDEVICE device{0x01, 0x02, RIDEV_INPUTSINK, s.sink}; // generic desktop, mouse
        if (!RegisterRawInputDevices(&device, 1, sizeof(device)))
        {
            if (!s.failed)
                std::fprintf(stderr, "[camera] no raw mouse input (error %lu); the mouse does not turn the camera\n", GetLastError());
            s.failed = true;
            return;
        }
        s.x = s.y = 0;
        s.down = s.pressed = 0u;
        s.haveAbsolute = false;
        s.clip = {};
        hold(s, window);
        s.captured = true;
    }

    inline void release(State &s)
    {
        s.captured = false;
        const RAWINPUTDEVICE device{0x01, 0x02, RIDEV_REMOVE, nullptr};
        RegisterRawInputDevices(&device, 1, sizeof(device));
        RECT now{};
        if (GetClipCursor(&now) && EqualRect(&now, &s.clip)) // not one another program has set meanwhile
            ClipCursor(nullptr);
        s.x = s.y = 0;
        s.down = s.pressed = 0u;
    }

    inline void received(State &s, const RAWMOUSE &m)
    {
        if (m.usFlags & MOUSE_MOVE_ABSOLUTE) // remote desktop, virtual machines, some tablets
        {
            const bool all = (m.usFlags & MOUSE_VIRTUAL_DESKTOP) != 0;
            const LONG px = MulDiv(m.lLastX, GetSystemMetrics(all ? SM_CXVIRTUALSCREEN : SM_CXSCREEN), 65535);
            const LONG py = MulDiv(m.lLastY, GetSystemMetrics(all ? SM_CYVIRTUALSCREEN : SM_CYSCREEN), 65535);
            if (s.haveAbsolute)
            {
                s.x += px - s.absoluteX;
                s.y += py - s.absoluteY;
            }
            s.haveAbsolute = true;
            s.absoluteX = px;
            s.absoluteY = py;
        }
        else
        {
            s.x += m.lLastX;
            s.y += m.lLastY;
        }
        if (!m.usButtonFlags)
            return;
        // Raw input names the physical buttons; Windows' left-handed setting is applied here.
        const bool swapped = GetSystemMetrics(SM_SWAPBUTTON) != 0;
        for (uint32_t b = 0; b < 5u; ++b)
        {
            const uint32_t bit = 1u << (swapped && b < 2u ? 1u - b : b);
            if (m.usButtonFlags & (RI_MOUSE_LEFT_BUTTON_DOWN << (b * 2u)))
            {
                s.down |= bit;
                s.pressed |= bit;
            }
            if (m.usButtonFlags & (RI_MOUSE_LEFT_BUTTON_UP << (b * 2u)))
                s.down &= ~bit;
        }
    }

    inline void threadMain()
    {
        State &s = state();
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        s.sink = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!s.sink)
        {
            std::fprintf(stderr, "[camera] no window for raw mouse input (error %lu)\n", GetLastError());
            return;
        }
        HWND window = nullptr;
        int64_t checkedAt = 0;
        for (;;)
        {
            const bool captured = s.captured;
            MsgWaitForMultipleObjectsEx(0, nullptr, captured ? 5 : 20, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
            {
                if (msg.message == WM_INPUT && captured)
                {
                    RAWINPUT input;
                    UINT size = sizeof(input);
                    if (GetRawInputData(reinterpret_cast<HRAWINPUT>(msg.lParam), RID_INPUT, &input, &size, sizeof(RAWINPUTHEADER)) !=
                            static_cast<UINT>(-1) &&
                        input.header.dwType == RIM_TYPEMOUSE)
                        received(s, input.data.mouse);
                }
                DispatchMessageW(&msg); // DefWindowProc frees the raw input
                if (nowMs() - checkedAt >= 5) // a fast mouse never lets the queue run empty
                    break;
            }
            const int64_t t = nowMs();
            if (t - checkedAt < 5)
                continue;
            checkedAt = t;
            const HWND current = s.window;
            const bool want = s.wanted() && inFront(s, current);
            if (captured && (!want || current != window))
                release(s);
            else if (captured)
                hold(s, window);
            else if (want && !s.failed)
            {
                // The click that brought the window to the front may be on its title bar or its X: let it finish.
                bool held = false;
                for (int vk : {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2})
                    held = held || (GetAsyncKeyState(vk) & 0x8000) != 0;
                if (!held)
                {
                    window = current;
                    capture(s, window);
                }
            }
        }
    }

    // Window thread, once per window frame.
    inline void beat(void *window, Wanted wanted)
    {
        State &s = state();
        s.window = static_cast<HWND>(window);
        s.beat = nowMs();
        static bool started = false;
        if (started)
            return;
        started = true;
        s.wanted = wanted;
        std::thread(threadMain).detach();
        std::fprintf(stderr, "[camera] mouse control ready\n");
    }
    inline bool captured() { return state().captured; }
    inline void take(int64_t &x, int64_t &y)
    {
        x = state().x.exchange(0);
        y = state().y.exchange(0);
    }
    // Held now, or pressed and let go again since the last call.
    inline uint32_t takeButtons()
    {
        State &s = state();
        const uint32_t pressed = s.pressed.exchange(0u);
        return s.captured ? pressed | s.down : 0u;
    }
#else
    using Wanted = bool (*)();
    inline void beat(void *, Wanted) {}
    inline bool captured() { return false; }
    inline void take(int64_t &x, int64_t &y) { x = y = 0; }
    inline uint32_t takeButtons() { return 0u; }
#endif
}
