// Low-latency host input: see include/runtime/mok_pad_direct.h.
// No raylib here (its names clash with windows.h); key codes are raylib's numbers.

#include "runtime/mok_pad_direct.h"

#include <cstdlib>

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <xinput.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <thread>
#include <utility>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace mokpad
{
namespace
{
    using GetStateFn = DWORD(WINAPI *)(DWORD, XINPUT_STATE *);
    using SetStateFn = DWORD(WINAPI *)(DWORD, XINPUT_VIBRATION *);

    constexpr double kPressMaxAgeMs = 250.0; // a remembered press older than this is not given to the game
    constexpr double kIdleMs = 500.0;        // no game read for this long: the sampler rests
    constexpr double kMotorReadMs = 250.0; // no game read for this long: motors off
    constexpr double kMotorMaxMs = 4000.0; // nothing new asked for this long: motors off (the game's longest effect is 2.6 s)
    constexpr int kKeyCodes = 349;           // raylib key codes are 0..348
    constexpr uint32_t kTriggerBits = (1u << kLT) | (1u << kRT);

    double nowMs()
    {
        static const double perMs = [] {
            LARGE_INTEGER f;
            QueryPerformanceFrequency(&f);
            return static_cast<double>(f.QuadPart) / 1000.0;
        }();
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        return static_cast<double>(t.QuadPart) / perMs;
    }

    // One button or key, sampled often and read by the game now and then.
    struct Input
    {
        bool down = false;     // newest sample
        bool pending = false;  // went down since the game last read it
        bool reported = false; // what the last game read returned
        double downAt = 0.0;   // when the newest press and release were sampled
        double upAt = 0.0;

        void sample(bool d, double t)
        {
            if (d == down)
                return;
            down = d;
            (d ? downAt : upAt) = t;
            if (d)
                pending = true;
        }
        // A press is given to at least one read. When the button was let go and pressed again between two reads,
        // the game first gets one read with it up, so it sees the second press as a new one.
        bool take(double t, bool splitRepress)
        {
            const bool fresh = pending && t - downAt <= kPressMaxAgeMs;
            if (reported && fresh && splitRepress)
            {
                reported = false; // `pending` stays for the next read
                return false;
            }
            pending = false;
            reported = down || fresh;
            return reported;
        }
        void forget()
        {
            pending = false;
            reported = false;
        }
    };

    struct Key
    {
        Input in;
        int vk = 0;         // 0: Windows cannot tell this key apart, raylib only
        bool armed = false; // seen up since the window came to the front
        bool real = false;  // raylib's current "down" belongs to a press seen here
    };

    // What one controller's motors were told; slot -1: all off.
    struct Motors
    {
        int slot = -1;
        WORD low = 0;  // left, heavy: the DualShock's large motor
        WORD high = 0; // right, light: its small motor
        bool operator==(const Motors &) const = default;
    };

    struct Stat
    {
        double sum = 0.0;
        double max = 0.0;
        uint32_t n = 0;
        void add(double v)
        {
            sum += v;
            max = std::max(max, v);
            ++n;
        }
        double avg() const { return n ? sum / n : 0.0; }
    };

    struct LogState
    {
        double since = 0.0;
        double lastRead = 0.0;
        Stat gap, age, padLat, keyLat;
        uint32_t directReads = 0, raylibReads = 0;
        uint32_t padPresses = 0, padSeen = 0;
        uint32_t samples = 0;
        uint32_t padDown = 0;
        bool keyDown[kKeyCodes] = {};
    };

    struct State
    {
        std::mutex m;
        bool started = false;
        double lastRead = -1e9;

        // XInput
        GetStateFn getState = nullptr;
        SetStateFn setState = nullptr;
        uint32_t connected = 0; // slots that answered last time
        uint32_t probed = 0;    // slots asked at least once
        int slot = -1;          // the only connected slot, or -1
        XINPUT_STATE xi{};
        double sampledAt = 0.0;
        int triggerPercent = 55;
        Input pad[kBitCount];

        // Vibration
        bool small = false; // asked by the game
        uint8_t large = 0;
        double askedAt = -1e9;
        bool rumble = false;    // the player's setting
        bool padPlays = false;  // Request::wantPad of the last game read
        bool closing = false;
        std::mutex motorIo; // held while the motors are set; taken before `m`, guards `sent`
        Motors sent;

        // Keyboard
        HWND window = nullptr;
        HKL layout = nullptr;
        int codes[kMaxKeys] = {};
        int codeCount = 0;
        Key keys[kKeyCodes];

        LogState log;
    };
    // Never destroyed: the sampler thread runs until the process ends.
    State &state()
    {
        static State *s = new State;
        return *s;
    }

    // useTestController()
    std::atomic<const TestController *> g_test{nullptr};
    DWORD WINAPI testGetState(DWORD slot, XINPUT_STATE *out)
    {
        const TestController *c = g_test.load();
        *out = {};
        return c && c->connected(slot) ? ERROR_SUCCESS : ERROR_DEVICE_NOT_CONNECTED;
    }
    DWORD WINAPI testSetState(DWORD slot, XINPUT_VIBRATION *v)
    {
        const TestController *c = g_test.load();
        if (!c || !c->connected(slot))
            return ERROR_DEVICE_NOT_CONNECTED;
        c->vibrate(slot, v->wLeftMotorSpeed, v->wRightMotorSpeed);
        return ERROR_SUCCESS;
    }
    HWND windowInFront()
    {
        const TestController *c = g_test.load();
        return c ? static_cast<HWND>(c->windowInFront()) : GetForegroundWindow();
    }

    // ---------------------------------------------------------------------------------------
    // XInput
    // ---------------------------------------------------------------------------------------
    std::pair<GetStateFn, SetStateFn> loadXInput()
    {
        // GLFW's own list and order, so both read the same library.
        for (const char *name : {"xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll"})
            if (HMODULE h = LoadLibraryExA(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32))
                if (auto fn = reinterpret_cast<GetStateFn>(reinterpret_cast<void *>(GetProcAddress(h, "XInputGetState"))))
                    return {fn, reinterpret_cast<SetStateFn>(reinterpret_cast<void *>(GetProcAddress(h, "XInputSetState")))};
        return {nullptr, nullptr};
    }

    float triggerAxis(BYTE v) { return std::clamp(v / 127.5f - 1.0f, -1.0f, 1.0f); }

    // The buttons as GLFW and raylib report them, with the triggers at the player's press point.
    uint32_t padBits(const XINPUT_GAMEPAD &g, int triggerPercent)
    {
        static const struct
        {
            WORD mask;
            int bit;
        } kMap[] = {
            {XINPUT_GAMEPAD_A, kA},
            {XINPUT_GAMEPAD_B, kB},
            {XINPUT_GAMEPAD_X, kX},
            {XINPUT_GAMEPAD_Y, kY},
            {XINPUT_GAMEPAD_LEFT_SHOULDER, kLB},
            {XINPUT_GAMEPAD_RIGHT_SHOULDER, kRB},
            {XINPUT_GAMEPAD_BACK, kBack},
            {XINPUT_GAMEPAD_START, kStart},
            {XINPUT_GAMEPAD_LEFT_THUMB, kLS},
            {XINPUT_GAMEPAD_RIGHT_THUMB, kRS},
            {XINPUT_GAMEPAD_DPAD_UP, kDUp},
            {XINPUT_GAMEPAD_DPAD_DOWN, kDDown},
            {XINPUT_GAMEPAD_DPAD_LEFT, kDLeft},
            {XINPUT_GAMEPAD_DPAD_RIGHT, kDRight},
        };
        uint32_t bits = 0;
        for (const auto &e : kMap)
            if (g.wButtons & e.mask)
                bits |= 1u << e.bit;
        // GLFW: opposite directions together count as neither.
        constexpr uint32_t lr = (1u << kDLeft) | (1u << kDRight), ud = (1u << kDUp) | (1u << kDDown);
        if ((bits & lr) == lr)
            bits &= ~lr;
        if ((bits & ud) == ud)
            bits &= ~ud;
        const auto pressed = [&](BYTE v) {
            const float travel = std::clamp((triggerAxis(v) + 1.0f) * 0.5f, 0.0f, 1.0f);
            return travel * 100.0f >= static_cast<float>(triggerPercent);
        };
        if (pressed(g.bLeftTrigger))
            bits |= 1u << kLT;
        if (pressed(g.bRightTrigger))
            bits |= 1u << kRT;
        return bits;
    }

    void padAxes(const XINPUT_GAMEPAD &g, float *a)
    {
        const auto stick = [](SHORT v) { return std::clamp((v + 0.5f) / 32767.5f, -1.0f, 1.0f); };
        a[0] = stick(g.sThumbLX);
        a[1] = -stick(g.sThumbLY); // raylib: down is positive
        a[2] = stick(g.sThumbRX);
        a[3] = -stick(g.sThumbRY);
        a[4] = triggerAxis(g.bLeftTrigger);
        a[5] = triggerAxis(g.bRightTrigger);
    }

    void chooseSlotLocked(State &s)
    {
        int slot = -1;
        if (s.probed == 0xFu && s.connected && (s.connected & (s.connected - 1)) == 0)
            for (int i = 0; i < XUSER_MAX_COUNT; ++i)
                if (s.connected == (1u << i))
                    slot = i;
        if (slot == s.slot)
            return;
        s.slot = slot;
        for (Input &in : s.pad)
            in = Input{};
    }

    // Asks the chosen slot. The lock is held across the call so that samples are used in the order they were taken.
    bool samplePadLocked(State &s)
    {
        if (s.slot < 0)
            return false;
        XINPUT_STATE xi{};
        if (s.getState(static_cast<DWORD>(s.slot), &xi) != ERROR_SUCCESS)
        {
            s.connected &= ~(1u << s.slot);
            chooseSlotLocked(s);
            return false;
        }
        const double t = nowMs();
        s.xi = xi;
        s.sampledAt = t;
        const uint32_t bits = padBits(xi.Gamepad, s.triggerPercent);
        for (int i = kNone + 1; i < kBitCount; ++i)
        {
            const bool d = (bits >> i) & 1u;
            if (d && !s.pad[i].down)
                ++s.log.padPresses;
            s.pad[i].sample(d, t);
        }
        return true;
    }

    // ---------------------------------------------------------------------------------------
    // Keyboard: GLFW names keys by scancode, GetAsyncKeyState by virtual key. Only keys whose virtual key belongs
    // to one physical key are read here. Left out on purpose, so raylib keeps answering for them:
    //   arrows, Insert..Page Down and number pad digits/point (the pad sends the arrows' codes with Num Lock off),
    //   Enter and number pad Enter (same code), Pause, Ctrl and Alt (AltGr sends a false Left Ctrl).
    // ---------------------------------------------------------------------------------------
    struct KeyScan
    {
        int code; // raylib
        UINT scan; // GLFW's win32_init.c, with 0xE0 for its extended bit
    };
    const KeyScan kKeyScans[] = {
        {'A', 0x1E}, {'B', 0x30}, {'C', 0x2E}, {'D', 0x20}, {'E', 0x12}, {'F', 0x21}, {'G', 0x22}, {'H', 0x23},
        {'I', 0x17}, {'J', 0x24}, {'K', 0x25}, {'L', 0x26}, {'M', 0x32}, {'N', 0x31}, {'O', 0x18}, {'P', 0x19},
        {'Q', 0x10}, {'R', 0x13}, {'S', 0x1F}, {'T', 0x14}, {'U', 0x16}, {'V', 0x2F}, {'W', 0x11}, {'X', 0x2D},
        {'Y', 0x15}, {'Z', 0x2C},
        {'1', 0x02}, {'2', 0x03}, {'3', 0x04}, {'4', 0x05}, {'5', 0x06}, {'6', 0x07}, {'7', 0x08}, {'8', 0x09},
        {'9', 0x0A}, {'0', 0x0B},
        {39 /*apostrophe*/, 0x28}, {92 /*backslash*/, 0x2B}, {44 /*comma*/, 0x33}, {61 /*equal*/, 0x0D},
        {96 /*grave*/, 0x29}, {91 /*left bracket*/, 0x1A}, {45 /*minus*/, 0x0C}, {46 /*period*/, 0x34},
        {93 /*right bracket*/, 0x1B}, {59 /*semicolon*/, 0x27}, {47 /*slash*/, 0x35},
        {32 /*space*/, 0x39}, {256 /*escape*/, 0x01}, {258 /*tab*/, 0x0F}, {259 /*backspace*/, 0x0E},
        {290, 0x3B}, {291, 0x3C}, {292, 0x3D}, {293, 0x3E}, {294, 0x3F}, {295, 0x40}, {296, 0x41}, {297, 0x42},
        {298, 0x43}, {299, 0x44}, {300, 0x57}, {301, 0x58}, // F1..F12
        {340 /*left shift*/, 0x2A}, {344 /*right shift*/, 0x36},
        {331 /*pad divide*/, 0xE035}, {332 /*pad multiply*/, 0x37}, {333 /*pad subtract*/, 0x4A}, {334 /*pad add*/, 0x4E},
    };

    void mapKeysLocked(State &s, HKL layout)
    {
        s.layout = layout;
        for (Key &k : s.keys)
            k = Key{};
        UINT vkOf[0x80] = {};
        for (UINT sc = 1; sc < 0x80; ++sc)
            if (sc < 0x47 || sc > 0x53 || sc == 0x4A || sc == 0x4E) // number pad digits send VK_NUMPADn or arrows
                vkOf[sc] = MapVirtualKeyExW(sc, MAPVK_VSC_TO_VK_EX, layout);
        for (const KeyScan &e : kKeyScans)
        {
            const UINT vk = MapVirtualKeyExW(e.scan, MAPVK_VSC_TO_VK_EX, layout);
            bool unique = vk != 0 && vk < 0xFF && vk != VK_PACKET && vk != VK_PROCESSKEY;
            for (UINT sc = 1; sc < 0x80; ++sc)
                if (vkOf[sc] == vk && sc != e.scan && sc != 0x7C) // 0x7C: listed as a second Tab, no keyboard sends it
                    unique = false;
            s.keys[e.code].vk = unique ? static_cast<int>(vk) : 0;
        }
    }

    bool vkDown(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

    void disarmKeysLocked(State &s)
    {
        for (int i = 0; i < s.codeCount; ++i)
        {
            Key &k = s.keys[s.codes[i]];
            k.armed = k.real = false;
            k.in = Input{};
        }
    }

    void sampleKeysLocked(State &s)
    {
        // Alt and the Windows key start system shortcuts (Alt+Tab, Win+D) that never reach the game's window.
        if (!s.window || GetForegroundWindow() != s.window || vkDown(VK_MENU) || vkDown(VK_LWIN) || vkDown(VK_RWIN))
        {
            disarmKeysLocked(s);
            return;
        }
        const bool ctrl = vkDown(VK_CONTROL);
        for (int i = 0; i < s.codeCount; ++i)
        {
            Key &k = s.keys[s.codes[i]];
            if (!k.vk)
                continue;
            if (ctrl && k.vk == VK_ESCAPE) // Ctrl+Esc opens the Start menu
            {
                k.armed = k.real = false;
                k.in = Input{};
                continue;
            }
            const bool d = vkDown(k.vk);
            if (!k.armed)
            {
                k.armed = !d; // a key held while the window came to the front stays raylib's
                continue;
            }
            if (d)
                k.real = true;
            k.in.sample(d, nowMs());
        }
    }

    void setKeysLocked(State &s, const Request &rq)
    {
        int codes[kMaxKeys];
        int n = 0;
        for (int i = 0; i < rq.keyCount && i < kMaxKeys; ++i)
            if (rq.keys[i] > 0 && rq.keys[i] < kKeyCodes)
                codes[n++] = rq.keys[i];
        const HWND window = static_cast<HWND>(rq.window);
        if (n == s.codeCount && std::equal(codes, codes + n, s.codes) && window == s.window)
            return;
        disarmKeysLocked(s);
        std::copy(codes, codes + n, s.codes);
        s.codeCount = n;
        s.window = window;
        disarmKeysLocked(s);
    }

    // ---------------------------------------------------------------------------------------
    // Vibration
    // ---------------------------------------------------------------------------------------
    Motors wantedMotorsLocked(const State &s)
    {
        const double t = nowMs();
        if (s.closing || !s.rumble || !s.padPlays || s.slot < 0 || (!s.small && !s.large))
            return {};
        if (t - s.lastRead > kMotorReadMs || t - s.askedAt > kMotorMaxMs)
            return {};
        if (!s.window || windowInFront() != s.window)
            return {};
        return {s.slot, static_cast<WORD>(s.large * 257), static_cast<WORD>(s.small ? 65535 : 0)};
    }

    // Sends the motors only what changed. Setting them can be slow, so `m` is not held meanwhile.
    void applyMotors(State &s)
    {
        std::lock_guard<std::mutex> io(s.motorIo);
        Motors want;
        SetStateFn set;
        {
            std::lock_guard<std::mutex> lock(s.m);
            want = wantedMotorsLocked(s);
            set = s.setState;
        }
        if (!set || want == s.sent)
            return;
        const auto send = [&](const Motors &m, WORD low, WORD high) {
            XINPUT_VIBRATION v{low, high};
            // MOK_PAD_TRACE=1: what the controller is really told, and whether Windows took it.
            static const bool s_trace = std::getenv("MOK_PAD_TRACE") != nullptr;
            const double from = s_trace ? nowMs() : 0.0;
            const DWORD result = set(static_cast<DWORD>(m.slot), &v);
            if (s_trace)
                std::fprintf(stderr, "[padtrace] controller %d told low=%u high=%u: %s, at %.0f ms, took %.1f ms\n", m.slot, low, high,
                             result == ERROR_SUCCESS ? "ok" : "refused", from, nowMs() - from);
            return result == ERROR_SUCCESS;
        };
        if (s.sent.slot >= 0 && s.sent.slot != want.slot)
            send(s.sent, 0, 0);
        if (want.slot >= 0 && !send(want, want.low, want.high))
            want = {};
        s.sent = want;
    }

    // ---------------------------------------------------------------------------------------
    // Sampler thread
    // ---------------------------------------------------------------------------------------
    void samplerMain()
    {
        State &s = state();
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (const auto fns = loadXInput(); fns.first)
        {
            std::lock_guard<std::mutex> lock(s.m);
            if (!s.getState) // else a test's
            {
                s.getState = fns.first;
                s.setState = fns.second;
            }
        }
        else
            std::fprintf(stderr, "[controls] no XInput library; controllers are read through raylib\n");

        int nextProbe = 0;
        double nextProbeAt = 0.0;
        double nextLayoutAt = 0.0;
        for (;;)
        {
            const double t = nowMs();
            bool idle;
            int slot;
            HWND window;
            HKL layout;
            {
                std::lock_guard<std::mutex> lock(s.m);
                idle = t - s.lastRead > kIdleMs;
                if (!idle)
                {
                    samplePadLocked(s);
                    sampleKeysLocked(s);
                    ++s.log.samples;
                }
                slot = s.slot;
                window = s.window;
                layout = s.layout;
            }
            applyMotors(s);
            // Asking an empty slot is slow, so it happens here, without the lock: one slot every 250 ms, each slot
            // once a second (all four at once the first time).
            if (s.getState && !idle && t >= nextProbeAt)
            {
                if (nextProbe != slot)
                {
                    XINPUT_STATE xi{};
                    const bool ok = s.getState(static_cast<DWORD>(nextProbe), &xi) == ERROR_SUCCESS;
                    std::lock_guard<std::mutex> lock(s.m);
                    s.probed |= 1u << nextProbe;
                    s.connected = ok ? (s.connected | (1u << nextProbe)) : (s.connected & ~(1u << nextProbe));
                    chooseSlotLocked(s);
                }
                nextProbe = (nextProbe + 1) % XUSER_MAX_COUNT;
                nextProbeAt = s.probed == 0xFu ? t + 250.0 : 0.0;
            }
            if (window && t >= nextLayoutAt)
            {
                nextLayoutAt = t + 1000.0;
                const HKL now = GetKeyboardLayout(GetWindowThreadProcessId(window, nullptr));
                if (now && now != layout)
                {
                    std::lock_guard<std::mutex> lock(s.m);
                    mapKeysLocked(s, now);
                }
            }
            LARGE_INTEGER due;
            due.QuadPart = idle ? -500000 : -40000; // 50 ms or 4 ms, in 100 ns units
            if (!timer || !SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE) ||
                WaitForSingleObject(timer, 1000) != WAIT_OBJECT_0)
                Sleep(idle ? 50 : 4);
        }
    }

    void startLocked(State &s)
    {
        if (s.started)
            return;
        s.started = true;
        std::thread(samplerMain).detach();
        std::fprintf(stderr, "[controls] direct input %s, 4 ms sampler, latency log %s\n", direct() ? "on" : "off (raylib)",
                     logging() ? "on" : "off");
    }

    bool envIs(const char *name, char c)
    {
        const char *v = std::getenv(name);
        return v && v[0] == c;
    }
} // namespace

bool direct()
{
    static const bool on = !envIs("PS2X_PAD_DIRECT", '0');
    return on;
}

bool logging()
{
    static const bool on = envIs("PS2X_PAD_LATENCY", '1');
    return on;
}

void read(const Request &rq, Result &out)
{
    out = Result{};
    for (int i = 0; i < rq.keyCount && i < kMaxKeys; ++i)
        out.keyDown[i] = rq.raylibDown[i];
    if (!direct() && !logging())
        return;

    State &s = state();
    std::lock_guard<std::mutex> lock(s.m);
    startLocked(s);
    const double start = nowMs();
    if (start - s.lastRead > kIdleMs) // the sampler was resting (movie, loading): what it knew is old
    {
        for (Input &in : s.pad)
            in.forget();
        disarmKeysLocked(s);
    }
    s.lastRead = start;
    s.triggerPercent = rq.triggerPercent;
    s.rumble = rq.rumble && direct();
    s.padPlays = rq.wantPad;
    setKeysLocked(s, rq);

    const bool pad = samplePadLocked(s) && rq.wantPad;
    sampleKeysLocked(s);
    if (!direct())
        return; // only watching, for the log
    const double t = nowMs();

    if (pad)
    {
        out.pad = true;
        padAxes(s.xi.Gamepad, out.axis);
        for (int i = kNone + 1; i < kBitCount; ++i)
            if (s.pad[i].take(t, ((kTriggerBits >> i) & 1u) == 0)) // a trigger hovering at its press point is no re-press
                out.padDown |= 1u << i;
        // Two quick presses in opposite directions must not arrive together (a D-pad cannot do that): the earlier
        // one now, the later one in the next read.
        for (const auto &p : {std::pair<int, int>{kDLeft, kDRight}, std::pair<int, int>{kDUp, kDDown}})
        {
            const uint32_t a = 1u << p.first, b = 1u << p.second;
            if ((out.padDown & a) && (out.padDown & b))
            {
                const bool aFirst = s.pad[p.first].downAt < s.pad[p.second].downAt;
                Input &later = s.pad[aFirst ? p.second : p.first];
                later.reported = false;
                later.pending = true;
                out.padDown &= ~(aFirst ? b : a);
            }
        }
    }
    else
    {
        // Nothing pressed while the controller does not play (window in the background) may reach the game later.
        for (Input &in : s.pad)
            in.forget();
    }

    for (int i = 0; i < rq.keyCount && i < kMaxKeys; ++i)
    {
        const int code = rq.keys[i];
        if (code <= 0 || code >= kKeyCodes)
            continue;
        Key &k = s.keys[code];
        if (!k.vk || !k.armed)
            continue;
        const bool d = k.in.take(t, true);
        // A key raylib holds down that Windows never did: a posted key message (test drivers). Keep it.
        out.keyDown[i] = d || (rq.raylibDown[i] && !k.real);
        if (!k.in.down && !rq.raylibDown[i])
            k.real = false;
    }
}

void peek(const Request &rq, Result &out)
{
    out = Result{};
    for (int i = 0; i < rq.keyCount && i < kMaxKeys; ++i)
        out.keyDown[i] = rq.raylibDown[i];
    if (!direct())
        return;
    State &s = state();
    std::lock_guard<std::mutex> lock(s.m);
    if (!s.started)
        return;
    s.triggerPercent = rq.triggerPercent;
    if (samplePadLocked(s) && rq.wantPad)
    {
        out.pad = true;
        padAxes(s.xi.Gamepad, out.axis);
        for (int i = kNone + 1; i < kBitCount; ++i)
            if (s.pad[i].down)
                out.padDown |= 1u << i;
    }
    sampleKeysLocked(s);
    for (int i = 0; i < rq.keyCount && i < kMaxKeys; ++i)
        if (rq.keys[i] > 0 && rq.keys[i] < kKeyCodes)
        {
            const Key &k = s.keys[rq.keys[i]];
            out.keyDown[i] = out.keyDown[i] || (k.vk && k.armed && k.in.down);
        }
}

void setMotors(bool small, uint8_t large)
{
    State &s = state();
    std::lock_guard<std::mutex> lock(s.m);
    s.small = small;
    s.large = large;
    s.askedAt = nowMs();
}

void stopMotors()
{
    State &s = state();
    {
        std::lock_guard<std::mutex> lock(s.m);
        s.closing = true;
    }
    applyMotors(s);
}

void useTestController(const TestController *controller)
{
    State &s = state();
    std::lock_guard<std::mutex> io(s.motorIo);
    std::lock_guard<std::mutex> lock(s.m);
    s.getState = testGetState; // without a controller: every slot is empty
    s.setState = testSetState;
    g_test.store(controller);
    s.connected = s.probed = 0u;
    chooseSlotLocked(s);
    s.sent = {};
    s.small = s.closing = false;
    s.large = 0u;
}

void logGameRead(bool padFromDirect, uint32_t padDown, const Request &rq, const bool *keyDown)
{
    if (!logging())
        return;
    char line[512];
    line[0] = 0;
    {
        State &s = state();
        std::lock_guard<std::mutex> lock(s.m);
        LogState &l = s.log;
        const double t = nowMs();
        if (l.since == 0.0)
        {
            l = LogState{};
            l.since = t;
        }
        else
            l.gap.add(t - l.lastRead);
        l.lastRead = t;
        ++(padFromDirect ? l.directReads : l.raylibReads);
        if (padFromDirect)
            l.age.add(t - s.sampledAt);
        // Time from the change (as sampled here) to this read. Without the controller's slot there is nothing to compare.
        if (s.slot >= 0 && rq.wantPad)
            for (int i = kNone + 1; i < kBitCount; ++i)
            {
                const bool d = (padDown >> i) & 1u;
                if (d == (((l.padDown >> i) & 1u) != 0))
                    continue;
                l.padSeen += d ? 1 : 0;
                const double at = d ? s.pad[i].downAt : s.pad[i].upAt;
                if (at > 0.0 && t - at < 1000.0)
                    l.padLat.add(t - at);
            }
        l.padDown = padDown;
        for (int i = 0; i < rq.keyCount && i < kMaxKeys; ++i)
        {
            const int code = rq.keys[i];
            if (code <= 0 || code >= kKeyCodes || keyDown[i] == l.keyDown[code])
                continue;
            l.keyDown[code] = keyDown[i];
            const Key &k = s.keys[code];
            const double at = keyDown[i] ? k.in.downAt : k.in.upAt;
            if (k.vk && k.armed && at > 0.0 && t - at < 1000.0)
                l.keyLat.add(t - at);
        }
        if (t - l.since >= 5000.0)
        {
            const double sec = (t - l.since) / 1000.0;
            char age[48];
            if (l.age.n)
                std::snprintf(age, sizeof(age), "%.3f/%.3f ms", l.age.avg(), l.age.max);
            else
                std::snprintf(age, sizeof(age), "unknown (raylib)");
            std::snprintf(line, sizeof(line),
                          "[padlat] %.1f s: slot %d, reads %u xinput + %u raylib (gap avg/max %.1f/%.1f ms), sample age avg/max %s | "
                          "controller change to read: %u, avg/max %.2f/%.2f ms, presses %u sampled %u seen | "
                          "key change to read: %u, avg/max %.2f/%.2f ms | sampler %.0f/s\n",
                          sec, s.slot, l.directReads, l.raylibReads, l.gap.avg(), l.gap.max, age, l.padLat.n, l.padLat.avg(),
                          l.padLat.max, l.padPresses, l.padSeen, l.keyLat.n, l.keyLat.avg(), l.keyLat.max, l.samples / sec);
            l.since = t;
            l.gap = l.age = l.padLat = l.keyLat = Stat{};
            l.directReads = l.raylibReads = l.padPresses = l.padSeen = l.samples = 0;
        }
    }
    if (line[0])
        std::fputs(line, stderr);
}
bool gameInFront()
{
    DWORD owner = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &owner);
    return owner == GetCurrentProcessId();
}
} // namespace mokpad

#else // not Windows: raylib only

namespace mokpad
{
bool gameInFront() { return true; }
bool direct() { return false; }
bool logging() { return false; }
void read(const Request &rq, Result &out)
{
    out = Result{};
    for (int i = 0; i < rq.keyCount && i < kMaxKeys; ++i)
        out.keyDown[i] = rq.raylibDown[i];
}
void peek(const Request &rq, Result &out) { read(rq, out); }
void setMotors(bool, uint8_t) {}
void stopMotors() {}
void useTestController(const TestController *) {}
void logGameRead(bool, uint32_t, const Request &, const bool *) {}
}

#endif
