#include "MiniTest.h"
#include "ps2_runtime.h"
#include "runtime/mok_controls.h"
#include "runtime/mok_glyphs.h"
#include "runtime/mok_loading.h"
#include "runtime/mok_studio_video.h"
#include "runtime/mok_pad_direct.h"
#include "runtime/mok_quit.h"
#include <array>
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "Stubs/Pad.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>
#include <cstdint>
#include <string>


namespace
{
    constexpr uint32_t kPadDataAddr = 0x1000;

    constexpr uint16_t kPadBtnSelect = 1u << 0;
    constexpr uint16_t kPadBtnL3 = 1u << 1;
    constexpr uint16_t kPadBtnR3 = 1u << 2;
    constexpr uint16_t kPadBtnStart = 1u << 3;
    constexpr uint16_t kPadBtnUp = 1u << 4;
    constexpr uint16_t kPadBtnRight = 1u << 5;
    constexpr uint16_t kPadBtnDown = 1u << 6;
    constexpr uint16_t kPadBtnLeft = 1u << 7;
    constexpr uint16_t kPadBtnL2 = 1u << 8;
    constexpr uint16_t kPadBtnR2 = 1u << 9;
    constexpr uint16_t kPadBtnL1 = 1u << 10;
    constexpr uint16_t kPadBtnR1 = 1u << 11;
    constexpr uint16_t kPadBtnTriangle = 1u << 12;
    constexpr uint16_t kPadBtnCircle = 1u << 13;
    constexpr uint16_t kPadBtnCross = 1u << 14;
    constexpr uint16_t kPadBtnSquare = 1u << 15;

    void setRegU32(R5900Context &ctx, int reg, uint32_t value)
    {
        ctx.r[reg] = _mm_set_epi64x(0, static_cast<int64_t>(value));
    }

    void openPadPort(R5900Context &ctx, std::vector<uint8_t> &rdram, uint32_t port = 0, uint32_t slot = 0)
    {
        setRegU32(ctx, 4, port);
        setRegU32(ctx, 5, slot);
        setRegU32(ctx, 6, kPadDataAddr + 0x200u);
        ps2_stubs::scePadPortOpen(rdram.data(), &ctx, nullptr);
    }

    void closePadPort(R5900Context &ctx, std::vector<uint8_t> &rdram, uint32_t port = 0, uint32_t slot = 0)
    {
        setRegU32(ctx, 4, port);
        setRegU32(ctx, 5, slot);
        ps2_stubs::scePadPortClose(rdram.data(), &ctx, nullptr);
    }

    void runPadRead(R5900Context &ctx, std::vector<uint8_t> &rdram)
    {
        setRegU32(ctx, 4, 0u);
        setRegU32(ctx, 5, 0u);
        setRegU32(ctx, 6, kPadDataAddr); // a2
        ps2_stubs::scePadRead(rdram.data(), &ctx, nullptr);
    }

    uint16_t readButtons(const std::vector<uint8_t> &rdram)
    {
        const uint8_t *data = rdram.data() + kPadDataAddr;
        return static_cast<uint16_t>(data[2] | (data[3] << 8));
    }
}

#if defined(_WIN32)
namespace
{
    // A made-up controller in slot 0 that remembers what its motors were told.
    struct Told
    {
        uint16_t low, high;
        std::chrono::steady_clock::time_point at;
    };
    std::mutex g_toldMutex;
    std::vector<Told> g_told;
    std::atomic<bool> g_plugged{true}, g_inFront{true};
    int g_window, g_otherWindow;
    const mokpad::TestController kTestController{
        [](uint32_t slot) { return slot == 0u && g_plugged.load(); },
        [](uint32_t, uint16_t low, uint16_t high) {
            std::lock_guard<std::mutex> lock(g_toldMutex);
            g_told.push_back({low, high, std::chrono::steady_clock::now()});
        },
        []() -> void * { return g_inFront.load() ? &g_window : &g_otherWindow; }};

    Told lastTold()
    {
        std::lock_guard<std::mutex> lock(g_toldMutex);
        return g_told.empty() ? Told{} : g_told.back();
    }
    // Reads the pad as the running game does until the motors were told this. Generous: the PC may be busy.
    bool motorsBecome(uint16_t low, uint16_t high, bool setting = true, bool reading = true)
    {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        for (;;)
        {
            if (reading)
            {
                mokpad::Request rq;
                rq.window = &g_window;
                rq.wantPad = true;
                rq.rumble = setting;
                mokpad::Result out;
                mokpad::read(rq, out);
            }
            const Told now = lastTold();
            if (now.low == low && now.high == high)
                return true;
            if (std::chrono::steady_clock::now() > until)
                return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }
    }
    // What the game calls: scePadSetActDirect with the small motor in byte 0 and the large one in byte 1.
    void gameAsks(std::vector<uint8_t> &rdram, uint8_t small, uint8_t large, uint32_t port = 0u)
    {
        constexpr uint32_t kData = 0x1800u;
        const uint8_t align[6] = {0u, 1u, 0xFFu, 0xFFu, 0xFFu, 0xFFu}, data[6] = {small, large, 0u, 0u, 0u, 0u};
        R5900Context ctx{};
        setRegU32(ctx, 4, port);
        setRegU32(ctx, 6, kData);
        std::memcpy(rdram.data() + kData, align, sizeof(align));
        ps2_stubs::scePadSetActAlign(rdram.data(), &ctx, nullptr);
        std::memcpy(rdram.data() + kData, data, sizeof(data));
        ps2_stubs::scePadSetActDirect(rdram.data(), &ctx, nullptr);
    }
}
#endif

void register_pad_input_tests()
{
    MiniTest::Case("PadInput", [](TestCase &tc)
                   {
#if defined(_WIN32)
        tc.Run("the game's vibration reaches the right motor and always ends", [](TestCase &t)
        {
            if (!mokpad::direct())
                return;
            std::vector<uint8_t> rdram(0x4000u, 0u);
            R5900Context ctx{};
            openPadPort(ctx, rdram);
            mokpad::useTestController(&kTestController);

            gameAsks(rdram, 0u, 128u);
            t.IsTrue(motorsBecome(128u * 257u, 0u), "the large motor should run at half strength, alone");
            gameAsks(rdram, 1u, 0u);
            t.IsTrue(motorsBecome(0u, 65535u), "the small motor should run, alone");
            gameAsks(rdram, 1u, 255u);
            t.IsTrue(motorsBecome(65535u, 65535u), "both motors should run at full strength");
            gameAsks(rdram, 0u, 0u, 1u);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            t.IsTrue(motorsBecome(65535u, 65535u), "the other port's motors are not this controller's");

            // Length: from the game's call to its next one.
            gameAsks(rdram, 0u, 0u);
            t.IsTrue(motorsBecome(0u, 0u), "the motors should stop when the game says so");
            gameAsks(rdram, 0u, 200u);
            t.IsTrue(motorsBecome(200u * 257u, 0u), "the next effect should start");
            const auto began = lastTold().at;
            const auto end = began + std::chrono::milliseconds(300);
            while (std::chrono::steady_clock::now() < end)
                motorsBecome(200u * 257u, 0u);
            const auto asked = std::chrono::steady_clock::now();
            gameAsks(rdram, 0u, 0u);
            t.IsTrue(motorsBecome(0u, 0u), "it should end");
            t.IsTrue(lastTold().at >= asked && lastTold().at - asked < std::chrono::seconds(2), "it should end when the game says so, not earlier or much later");

            const auto start = [&] {
                gameAsks(rdram, 1u, 100u);
                return motorsBecome(100u * 257u, 65535u);
            };
            t.IsTrue(start(), "vibration before the setting is switched off");
            t.IsTrue(motorsBecome(0u, 0u, false), "the player's setting should switch it off");
            t.IsTrue(start(), "and on again");
            g_inFront = false;
            t.IsTrue(motorsBecome(0u, 0u), "another window in front should stop it");
            g_inFront = true;
            t.IsTrue(start(), "back in front");
            t.IsTrue(motorsBecome(0u, 0u, true, false), "a game that no longer reads the pad (loading, a film) should stop it");
            t.IsTrue(start(), "the game reads again");
            t.IsTrue(motorsBecome(0u, 0u), "an effect the game forgets should end by itself");
            t.IsTrue(start(), "vibration before the port closes");
            closePadPort(ctx, rdram);
            t.IsTrue(motorsBecome(0u, 0u), "closing the port should stop it");
            openPadPort(ctx, rdram);
            t.IsTrue(start(), "vibration before the controller is pulled out");
            g_plugged = false;
            for (int i = 0; i < 20; ++i)
                motorsBecome(100u * 257u, 65535u);
            gameAsks(rdram, 0u, 0u);
            g_plugged = true;
            gameAsks(rdram, 0u, 60u);
            t.IsTrue(motorsBecome(60u * 257u, 0u), "a controller that comes back should vibrate again");
            t.IsTrue(start(), "vibration before the end of the program");
            mokpad::stopMotors();
            const Told last = lastTold();
            t.IsTrue(last.low == 0u && last.high == 0u, "the end of the program should stop it at once");
            gameAsks(rdram, 1u, 255u);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            t.IsTrue(lastTold().low == 0u && lastTold().high == 0u, "and nothing should start it after that");
            closePadPort(ctx, rdram);
            mokpad::useTestController(nullptr);
        });
#endif
        // The spinning marker over a target: ObjManager::AddExtraModelInstanceToDrawList as mscai_drawLockMarker calls it.
        tc.Run("target marker has the colour of the pad's button", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            static uint32_t s_calls = 0u;
            const auto nothing = [](uint8_t *, R5900Context *, PS2Runtime *) { ++s_calls; };
            t.IsTrue(runtime.registerFunction(0x316DF0u, nothing) && runtime.registerFunction(0x1816C0u, nothing), "functions should register");
            mokglyph::install(&runtime);

            constexpr uint32_t kLight = 0x200000u;
            const float original[4] = {0.5f, 0.25f, 0.125f, 0.0f};
            const auto draw = [&](uint32_t lock, uint32_t returnTo) {
                std::memcpy(rdram.data() + kLight + 0x30u, original, 16u);
                R5900Context ctx{};
                ctx.r[17] = _mm_set_epi64x(0, lock);
                ctx.r[8] = _mm_set_epi64x(0, kLight);
                ctx.r[31] = _mm_set_epi64x(0, returnTo);
                const uint32_t before = s_calls;
                runtime.lookupFunction(0x1816C0u)(rdram.data(), &ctx, &runtime);
                t.Equals(s_calls, before + 1u, "the game's own function should run once");
                std::array<float, 4> c{};
                std::memcpy(c.data(), rdram.data() + kLight + 0x30u, 16u);
                return c;
            };
            const auto unchanged = [&](const std::array<float, 4> &c) { return std::memcmp(c.data(), original, 16u) == 0; };
            mokglyph::ButtonMap map;
            map.pad[mokctl::kActCross] = mokpad::kA;
            map.pad[mokctl::kActCircle] = mokpad::kB;
            map.pad[mokctl::kActSquare] = mokpad::kX;
            map.pad[mokctl::kActTriangle] = mokpad::kY;
            const auto use = [&](mokglyph::Set set) {
                map.set = set;
                mokglyph::publish(map);
                mokglyph::endFrame(rdram.data(), false);
            };

            use(mokglyph::Set::Xbox);
            const auto a = draw(0u, 0x16E200u), x = draw(1u, 0x16E200u), b = draw(2u, 0x16E200u);
            t.IsTrue(a[1] > 0.8f && a[0] < 0.5f && a[2] < 0.5f, "A should be green");
            t.IsTrue(x[2] > 0.8f && x[0] < 0.5f && x[1] < 0.7f, "X should be blue");
            t.IsTrue(b[0] > 0.8f && b[1] < 0.3f && b[2] < 0.3f, "B should be red");
            t.IsTrue(a[3] == 0.0f && x[3] == 0.0f && b[3] == 0.0f, "nothing else should change");
            t.IsTrue(unchanged(draw(0u, 0x16E204u)), "other models should keep their light");
            t.IsTrue(unchanged(draw(3u, 0x16E200u)), "an unknown slot should keep the game's colour");
            for (const mokglyph::Set set : {mokglyph::Set::PlayStation, mokglyph::Set::Keyboard})
            {
                use(set);
                for (uint32_t lock = 0u; lock < 3u; ++lock)
                    t.IsTrue(unchanged(draw(lock, 0x16E200u)), "the game's own colours should stay");
            }
        });

        tc.Run("the controller last used plays", [](TestCase &t)
        {
            mokctl::PadFollower f;
            mokctl::PadFollower::Pad p[mokctl::PadFollower::kPads];
            t.Equals(f.follow(p), -1, "none connected");
            p[1].there = true;
            t.Equals(f.follow(p), 1, "the only one");
            p[0].there = true;
            p[0].down = 4u;
            t.Equals(f.follow(p), 1, "one that is held while it is connected does not take over");
            p[0].down = 0u;
            f.follow(p);
            p[0].down = 2u;
            t.Equals(f.follow(p), 0, "a press takes over at once");
            p[1].down = 2u;
            t.Equals(f.follow(p), 0, "one controller shown as two does not go to and fro");
            p[0].down = 0u;
            t.Equals(f.follow(p), 0, "a button that is still held is not a press");
            p[1].down = 0u;
            f.follow(p);
            p[1].down = 8u;
            t.Equals(f.follow(p), 1, "back again");
            p[1].there = false;
            t.Equals(f.follow(p), 0, "pulled out: the other one");
        });

        // FontManager::ParseString gets the text with the names of the buttons in use.
        tc.Run("texts name the buttons of the controller in use", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            static std::string s_shown;
            const auto parse = [](uint8_t *ram, R5900Context *ctx, PS2Runtime *) {
                s_shown = reinterpret_cast<const char *>(ram + (static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[5])) & PS2_RAM_MASK));
            };
            t.IsTrue(runtime.registerFunction(0x316DF0u, parse), "function should register");
            mokglyph::install(&runtime);
            constexpr uint32_t kText = 0x200000u;
            const auto shown = [&](const char *text) {
                std::memset(rdram.data() + kText, 0, 128u);
                std::memcpy(rdram.data() + kText, text, std::strlen(text));
                R5900Context ctx{};
                ctx.r[5] = _mm_set_epi64x(0, kText);
                ctx.r[29] = _mm_set_epi64x(0, 0x1F00000);
                runtime.lookupFunction(0x316DF0u)(rdram.data(), &ctx, &runtime);
                return s_shown;
            };
            mokglyph::ButtonMap map;
            const auto bind = [&](int action, int pad) { map.pad[action] = static_cast<uint8_t>(pad); };
            bind(mokctl::kActCross, mokpad::kA), bind(mokctl::kActCircle, mokpad::kB), bind(mokctl::kActSquare, mokpad::kX);
            bind(mokctl::kActTriangle, mokpad::kY), bind(mokctl::kActL1, mokpad::kLB), bind(mokctl::kActR1, mokpad::kRB);
            bind(mokctl::kActL2, mokpad::kLT), bind(mokctl::kActR2, mokpad::kRT), bind(mokctl::kActR3, mokpad::kRS);
            bind(mokctl::kActStart, mokpad::kStart);
            const auto use = [&](mokglyph::Set set) {
                map.set = set;
                mokglyph::publish(map);
                mokglyph::endFrame(rdram.data(), false);
            };
            static const char *const kTexts[][2] = { // invented texts: as the game would show them, with an Xbox controller
                {"TAP THE R2 BUTTON TO PICK UP TOM'S LANTERN", "TAP THE RT BUTTON TO PICK UP TOM'S LANTERN"},
                {"YOU CAN CLOSE THE WINDOW BY HOLDING THE R2", "YOU CAN CLOSE THE WINDOW BY HOLDING THE RT"},
                {"NOW LET GO OF R2.", "NOW LET GO OF RT."},
                {"HOLD THE R1 BUTTON TO WHISTLE", "HOLD THE RB BUTTON TO WHISTLE"},
                {"USE THE L1 BUTTON", "USE THE LB BUTTON"},
                {"MAP AND PRESSING L2 OR GO BACK TO THE GARDEN", "MAP AND PRESSING LT OR GO BACK TO THE GARDEN"},
                {"BY TOUCHING THE TRIANGLE BUTTON.", "BY TOUCHING THE Y BUTTON."},
                {"AT THE OLD GATE, PRESS THE X BUTTON TO JUMP", "AT THE OLD GATE, PRESS THE A BUTTON TO JUMP"},
                {"R3 BUTTON TWICE", "RS BUTTON TWICE"},
                {"PRESS START BUTTON NOW", "PRESS MENU BUTTON NOW"},
                {"PRESS START THEN SELECT \"OPEN THE GREEN BOX\".", "PRESS MENU THEN SELECT \"OPEN THE GREEN BOX\"."},
                {"START AT THE", "START AT THE"},
                {"IS IT TOO LATE TO START?", "IS IT TOO LATE TO START?"},
                {"APPLE~COMMA~ SELECT THE FRUIT WITH THE GREEN", "APPLE~COMMA~ SELECT THE FRUIT WITH THE GREEN"},
                {"SAMPLE BOX (4KG)(MADE BY SOMEBODY~RT~7)", "SAMPLE BOX (4KG)(MADE BY SOMEBODY~RT~7)"},
            };
            use(mokglyph::Set::Xbox);
            for (const auto &x : kTexts)
                t.Equals(shown(x[0]), std::string(x[1]), "with an Xbox controller");
            use(mokglyph::Set::PlayStation);
            for (const auto &x : kTexts)
                t.Equals(shown(x[0]), std::string(x[0]), "with a PlayStation controller the game's own text stays");
            bind(mokctl::kActR2, mokpad::kLB), bind(mokctl::kActL1, mokpad::kRT);
            use(mokglyph::Set::Xbox);
            t.Equals(shown("TAP THE R2 BUTTON"), std::string("TAP THE LB BUTTON"), "after a change of buttons the one that works");
            use(mokglyph::Set::PlayStation);
            t.Equals(shown("TAP THE R2 BUTTON"), std::string("TAP THE L1 BUTTON"), "also with a PlayStation controller");
        });

        // Invented lines; the real ones are in mok_glyphs.cpp as hashes only.
        tc.Run("lines of a hint are found by their hash and get other words", [](TestCase &t)
        {
            static constexpr mokglyph::HintLine kLines[] = {
                {0x225535488c263071ull, "HOLD L1 AND LOOK", "HOLD L1 AND MOVE THE MOUSE"}, // LOOK AT THE CLOUDS WITH THE BLUE LENS OF THE
                {0xaf8b48595e6ec3dcull, "TO COUNT THEM", "TO COUNT THEM ALL"}, // TELESCOPE TO COUNT THE BIRDS
            };
            const auto shown = [](const char *text, bool keyboard = false) {
                const char *const s = mokglyph::replaceHint(text, kLines, 2, keyboard);
                return std::string(s ? s : "(unchanged)");
            };
            t.Equals(shown("LOOK AT THE CLOUDS WITH THE BLUE LENS OF THE"), std::string("HOLD L1 AND LOOK"), "the first line");
            t.Equals(shown("LOOK AT THE CLOUDS WITH THE BLUE LENS OF THE", true), std::string("HOLD L1 AND MOVE THE MOUSE"), "with the mouse");
            t.Equals(shown("TELESCOPE TO COUNT THE BIRDS"), std::string("TO COUNT THEM"), "the second line");
            t.Equals(shown("TELESCOPE TO COUNT THE BIRDS \r\n"), std::string("TO COUNT THEM"), "spaces and line ends after it do not count");
            for (const char *other : {"", " ", "\r\n", "TELESCOPE", "TELESCOPE TO COUNT THE BIRD", "TELESCOPE TO COUNT THE BIRDS.", " TELESCOPE TO COUNT THE BIRDS",
                                      "TELESCOPE  TO COUNT THE BIRDS", "Telescope to count the birds", "PRESS THE L1 BUTTON"})
                t.Equals(shown(other), std::string("(unchanged)"), "any other text is left alone");
        });

        // LevelManager::initInitialImage and engLoadIndicator::WaitUntilFinished, as startLevel calls them.
        tc.Run("a level's opening picture waits for the loading slide show", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            constexpr uint32_t kGp = 0x439B70u, kIndicator = 0x500000u, kReturn = 0x100848u, kInside = 0x2E6110u;
            static uint32_t s_waits, s_argument;
            static bool s_late;
            s_waits = 0u;
            const auto back = [](uint8_t *, R5900Context *ctx, PS2Runtime *) { ctx->pc = getRegU32(ctx, 31); };
            const auto wait = [](uint8_t *, R5900Context *ctx, PS2Runtime *) {
                ++s_waits;
                s_argument = getRegU32(ctx, 4);
                ctx->pc = s_late ? kInside : getRegU32(ctx, 31); // late: the scheduler took over inside the wait
            };
            t.IsTrue(runtime.registerFunction(mokload::kWaitUntilFinished, wait) && runtime.registerFunction(mokload::kOpeningPicture, back),
                     "functions should register");
            const auto put = [&](uint32_t a, uint32_t v) { std::memcpy(rdram.data() + a, &v, 4u); };
            const auto call = [&](mokload::RunFirst &first, uint32_t indicator, uint32_t active, uint32_t kind, R5900Context &ctx) {
                put(kGp - 0x28A4u, indicator);
                put(kIndicator + 0x10u, active);
                put(kIndicator + 0x20u, kind);
                ctx.pc = mokload::kOpeningPicture;
                setRegU32(ctx, 4, 0x3D8730u);
                setRegU32(ctx, 28, kGp);
                setRegU32(ctx, 29, 0x1FFDC00u);
                setRegU32(ctx, 31, kReturn);
                return mokload::openingPictureMayLoad(first, rdram.data(), &ctx, &runtime);
            };
            const auto asCalled = [&](R5900Context &ctx) { return getRegU32(&ctx, 4) == 0x3D8730u && getRegU32(&ctx, 31) == kReturn; };
            mokload::RunFirst first;
            R5900Context ctx{};
            s_late = false;
            t.IsTrue(call(first, 0u, 1u, 2u, ctx) && call(first, kIndicator, 0u, 2u, ctx) && call(first, kIndicator, 1u, 1u, ctx) &&
                         call(first, kIndicator, 1u, 0u, ctx) && s_waits == 0u && asCalled(ctx),
                     "without a running slide show nothing changes");
            t.IsTrue(call(first, kIndicator, 1u, 0x102u, ctx) && s_waits == 1u && s_argument == kIndicator && asCalled(ctx),
                     "the slide show is waited for once, then the picture loads with its own registers");
            s_late = true;
            t.IsFalse(call(first, kIndicator, 1u, 2u, ctx), "a wait that is not over holds the picture back");
            t.IsTrue(s_waits == 2u && getRegU32(&ctx, 31) == mokload::kOpeningPicture, "the wait should come back to the picture");
            ctx.pc = mokload::kOpeningPicture; // the wait returns while the slide show is still marked as running
            t.IsTrue(mokload::openingPictureMayLoad(first, rdram.data(), &ctx, &runtime) && s_waits == 2u && asCalled(ctx),
                     "after the wait the picture loads, without a second wait");
        });

        tc.Run("the 989 Studios video plays once before the first still picture", [](TestCase &t)
        {
            PS2Runtime runtime;
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            static std::string s_played;
            static bool s_late;
            s_played.clear();
            const auto movie = [](uint8_t *ram, R5900Context *ctx, PS2Runtime *) {
                s_played += reinterpret_cast<const char *>(ram + mokstudio::kIntroName);
                ctx->pc = s_late ? 0x2C7900u : getRegU32(ctx, 31); // late: the scheduler took over inside the movie
            };
            const auto back = [](uint8_t *, R5900Context *ctx, PS2Runtime *) { ctx->pc = getRegU32(ctx, 31); };
            t.IsTrue(runtime.memory().initialize() && runtime.registerFunction(mokstudio::kShowIntroMovie, movie) &&
                         runtime.registerFunction(mokstudio::kFirstScreen, back), "functions should register");
            const auto name = [&] { return std::string(reinterpret_cast<const char *>(rdram.data() + mokstudio::kIntroName)); };
            mokload::RunFirst video;
            R5900Context ctx{};
            const auto call = [&] {
                ctx.pc = mokstudio::kFirstScreen;
                setRegU32(ctx, 4, 0x1FFD000u);
                setRegU32(ctx, 29, 0x1FFCF00u);
                setRegU32(ctx, 31, 0x2D73F4u);
                return mokstudio::pictureMayShow(video, rdram.data(), &ctx, &runtime);
            };
            const auto asCalled = [&] { return getRegU32(&ctx, 4) == 0x1FFD000u && getRegU32(&ctx, 31) == 0x2D73F4u; };
            s_late = false;
            t.IsTrue(call() && s_played.empty() && asCalled(), "with another name in memory nothing changes");
            std::memcpy(rdram.data() + mokstudio::kIntroName, mokstudio::kIntro, sizeof mokstudio::kIntro);
            t.IsTrue(call() && s_played == mokstudio::kStudio && name() == mokstudio::kIntro && asCalled(),
                     "the video plays and the opening movie has its name back");
            s_late = true;
            s_played.clear();
            t.IsFalse(call(), "the picture waits while the video runs");
            ctx.pc = mokstudio::kFirstScreen;
            t.IsTrue(mokstudio::pictureMayShow(video, rdram.data(), &ctx, &runtime) && s_played == mokstudio::kStudio &&
                         name() == mokstudio::kIntro && asCalled(), "after it the picture shows, and the video is not played again");
        });

        tc.Run("quit to desktop: NO is preselected and NO or back returns", [](TestCase &t)
        {
            using namespace mokquit;
            for (const bool pause : {false, true})
            {
                Question q;
                Input in;
                q.open(pause);
                t.IsFalse(q.yesSelected(), "NO is preselected");
                in.keys = kKeyConfirm; // still held from the press that opened the question
                t.IsTrue(q.step(in).answer == Answer::None && q.step(in).answer == Answer::None, "the opening press does not answer");
                in.keys = 0;
                q.step(in);
                in.keys = kKeyConfirm;
                Result r = q.step(in);
                t.IsTrue(r.answer == Answer::No && r.sound == 471, "confirm without a move is NO");
                in.keys = 0;
                q.step(in);
                in.keys = kKeyConfirm;
                t.IsTrue(q.step(in).answer == Answer::None, "one answer only");

                in.keys = 0;
                q.open(pause);
                q.step(in);
                in.keys = kKeyLeft;
                r = q.step(in);
                t.IsTrue(q.yesSelected() && r.redraw && r.sound == 469, "left goes to YES");
                in.keys = kKeyBack;
                t.IsTrue(q.step(in).answer == Answer::No, "back is NO even on YES");

                in.keys = 0;
                q.open(pause);
                t.IsFalse(q.yesSelected(), "NO again the next time");
                q.step(in);
                in.keys = kKeyLeft;
                q.step(in);
                in.keys = kKeyConfirm | kKeyBack;
                t.IsTrue(q.step(in).answer == Answer::No, "confirm and back together keep the game open");
            }
        });

        tc.Run("quit to desktop: YES closes once, by keys or mouse", [](TestCase &t)
        {
            using namespace mokquit;
            Question q;
            Request request;
            Input in;
            int asked = 0, answers = 0;
            const auto step = [&]() {
                const Result r = q.step(in);
                if (r.answer == Answer::Yes)
                {
                    ++answers;
                    asked += request.ask() ? 1 : 0;
                }
                return r;
            };
            q.open(true);
            step();
            t.IsFalse(request.closeNow(false), "nothing closes before YES");
            in.keys = kKeyLeft;
            step();
            in.keys = kKeyConfirm;
            step();
            in.keys = 0;
            step();
            in.keys = kKeyConfirm;
            step();
            t.Equals(answers, 1, "one YES");
            t.IsTrue(request.closeNow(false), "YES closes");
            t.IsFalse(request.ask(), "a second request changes nothing");
            t.Equals(asked, 1, "closed once");

            for (const bool pause : {false, true})
            {
                const Layout l = layout(pause);
                in = Input();
                q.open(pause);
                q.step(in);
                in.mouseX = static_cast<float>(l.yesX + 5);
                in.mouseY = static_cast<float>(l.answerY + 5);
                t.IsFalse(q.step(in).redraw, "a mouse that did not move selects nothing");
                ++in.moves;
                t.IsTrue(q.step(in).redraw && q.yesSelected(), "the mouse over YES selects it");
                in.mouseX = 300.0f;
                ++in.clicksLeft;
                t.IsTrue(q.step(in).answer == Answer::None, "a click beside the words does nothing");
                in.mouseX = static_cast<float>(l.noX + 5);
                ++in.clicksLeft;
                t.IsTrue(q.step(in).answer == Answer::No, "a click on NO is NO");

                q.open(pause);
                q.step(in);
                in.mouseX = static_cast<float>(l.yesX + 5);
                ++in.clicksLeft;
                t.IsTrue(q.step(in).answer == Answer::Yes, "a click on YES is YES");

                q.open(pause);
                q.step(in);
                ++in.clicksRight;
                t.IsTrue(q.step(in).answer == Answer::No, "a right click is back");
            }
        });

        tc.Run("quit to desktop: no close during a card write", [](TestCase &t)
        {
            using namespace mokquit;
            Request request;
            CardWatch card;
            request.ask();
            t.IsTrue(request.closeNow(card.busy(50, false)), "no write, no wait");
            card.changed(1000);
            t.IsFalse(request.closeNow(card.busy(1001, true)), "a file is open for writing");
            t.IsFalse(request.closeNow(card.busy(1000 + CardWatch::kQuietMs, true)), "still open: still waiting");
            t.IsFalse(request.closeNow(card.busy(1500, false)), "between two commands of one save");
            card.changed(1900);
            t.IsFalse(request.closeNow(card.busy(2500, false)), "the next command starts the wait again");
            t.IsTrue(request.closeNow(card.busy(1900 + CardWatch::kQuietMs, false)), "closes after the save");
            t.IsTrue(request.closeNow(card.busy(1900 + CardWatch::kForgottenMs, true)), "a forgotten file does not hold it for ever");
        });

        tc.Run("quit to desktop: the script warns in the pause menu and waits after YES", [](TestCase &t)
        {
            for (const bool pause : {false, true})
            {
                const std::string s = mokquit::script(pause);
                const auto has = [&s](const char *text) { return s.find(text) != std::string::npos; };
                t.Equals(has("UNSAVED PROGRESS"), pause, "the warning is for the pause menu");
                t.IsTrue(has(",~EX~\n") && has(",~TR~\n"), "prompts are the game's icons, so they follow the controller");
                t.IsTrue(has(":PcQuitWait\nWait 0.1\nGoto PcQuitWait\n"), "nothing goes on behind YES");
                size_t from = 0;
                while (from < s.size())
                {
                    const size_t end = s.find('\n', from);
                    t.IsTrue(end - from < 100, "lines stay short");
                    from = end + 1;
                }
            }
        });

        tc.Run("scePadRead uses override state", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            const uint16_t buttons = static_cast<uint16_t>(0xFFFFu & ~kPadBtnCross & ~kPadBtnStart);
            ps2_stubs::setPadOverrideState(buttons, 0x00, 0xFF, 0x10, 0xEE);

            runPadRead(ctx, rdram);

            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadRead should return 1");
            t.Equals(readButtons(rdram), buttons, "button bitmask should match override state");
            const uint8_t *data = rdram.data() + kPadDataAddr;
            t.Equals(data[4], static_cast<uint8_t>(0x10), "rx should match override");
            t.Equals(data[5], static_cast<uint8_t>(0xEE), "ry should match override");
            t.Equals(data[6], static_cast<uint8_t>(0x00), "lx should match override");
            t.Equals(data[7], static_cast<uint8_t>(0xFF), "ly should match override");

            ps2_stubs::clearPadOverrideState();
            closePadPort(ctx, rdram);
        });

        tc.Run("scePad2 sockets read host input in libpad2's headerless layout", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;
            constexpr uint32_t kParamAddr = kPadDataAddr + 0x100u;
            constexpr uint32_t kProfileAddr = kPadDataAddr + 0x140u;

            ps2_stubs::scePad2Init(rdram.data(), &ctx, nullptr);

            const int32_t param[4] = {2, 0, 0, 0}; // option, port, slot, number
            std::memcpy(rdram.data() + kParamAddr, param, sizeof(param));
            setRegU32(ctx, 4, kParamAddr);
            setRegU32(ctx, 5, kPadDataAddr + 0x200u);
            ps2_stubs::scePad2CreateSocket(rdram.data(), &ctx, nullptr);
            const int32_t socket = static_cast<int32_t>(getRegU32(&ctx, 2));
            t.Equals(socket, 0, "first socket should be number 0");

            setRegU32(ctx, 4, static_cast<uint32_t>(socket));
            ps2_stubs::scePad2GetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<int32_t>(getRegU32(&ctx, 2)), 1, "an open socket should report the stable state");

            setRegU32(ctx, 4, static_cast<uint32_t>(socket));
            setRegU32(ctx, 5, kProfileAddr);
            ps2_stubs::scePad2GetButtonProfile(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<int32_t>(getRegU32(&ctx, 2)), 4, "a DualShock 2 profile is four bytes");
            t.Equals(rdram[kProfileAddr + 3], static_cast<uint8_t>(0xFF), "every DualShock 2 input should be present");

            const uint16_t buttons = static_cast<uint16_t>(0xFFFFu & ~kPadBtnCross & ~kPadBtnUp);
            ps2_stubs::setPadOverrideState(buttons, 0x01, 0x02, 0x03, 0x04);
            setRegU32(ctx, 4, static_cast<uint32_t>(socket));
            setRegU32(ctx, 5, kPadDataAddr);
            ps2_stubs::scePad2Read(rdram.data(), &ctx, nullptr);
            ps2_stubs::clearPadOverrideState();

            const uint8_t *data = rdram.data() + kPadDataAddr;
            t.Equals(static_cast<int32_t>(getRegU32(&ctx, 2)), 18, "scePad2Read should report 18 bytes");
            t.Equals(static_cast<uint16_t>(data[0] | (data[1] << 8)), buttons, "buttons should start at byte 0, active-low");
            t.Equals(data[2], static_cast<uint8_t>(0x03), "rx follows the buttons");
            t.Equals(data[5], static_cast<uint8_t>(0x02), "ly is the last stick byte");
            t.Equals(data[12], static_cast<uint8_t>(0xFF), "cross pressure should be full while held");
            t.Equals(data[13], static_cast<uint8_t>(0x00), "square pressure should be zero when released");

            setRegU32(ctx, 4, static_cast<uint32_t>(socket));
            setRegU32(ctx, 5, kProfileAddr);
            ps2_stubs::sceVibGetProfile(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<int32_t>(getRegU32(&ctx, 2)), 1, "a DualShock 2 vibration profile is one byte; games size actuator data from it");
            t.Equals(rdram[kProfileAddr], static_cast<uint8_t>(0x03), "both DualShock 2 motors should be reported");

            setRegU32(ctx, 4, static_cast<uint32_t>(socket));
            ps2_stubs::sceVibSetActParam(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<int32_t>(getRegU32(&ctx, 2)), 1, "actuator updates on an open socket should succeed");

            setRegU32(ctx, 4, static_cast<uint32_t>(socket));
            ps2_stubs::scePad2DeleteSocket(rdram.data(), &ctx, nullptr);
            setRegU32(ctx, 4, static_cast<uint32_t>(socket));
            ps2_stubs::scePad2GetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<int32_t>(getRegU32(&ctx, 2)), 0, "a deleted socket should report no link");
        });

        tc.Run("scePadRead button bits are active-low", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            struct ButtonCase
            {
                uint16_t mask;
                const char *name;
            };

            const ButtonCase cases[] = {
                {kPadBtnSelect, "select"},
                {kPadBtnL3, "l3"},
                {kPadBtnR3, "r3"},
                {kPadBtnStart, "start"},
                {kPadBtnUp, "up"},
                {kPadBtnRight, "right"},
                {kPadBtnDown, "down"},
                {kPadBtnLeft, "left"},
                {kPadBtnL2, "l2"},
                {kPadBtnR2, "r2"},
                {kPadBtnL1, "l1"},
                {kPadBtnR1, "r1"},
                {kPadBtnTriangle, "triangle"},
                {kPadBtnCircle, "circle"},
                {kPadBtnCross, "cross"},
                {kPadBtnSquare, "square"}};

            for (const auto &entry : cases)
            {
                const uint16_t buttons = static_cast<uint16_t>(0xFFFFu & ~entry.mask);
                ps2_stubs::setPadOverrideState(buttons, 0x80, 0x80, 0x80, 0x80);
                runPadRead(ctx, rdram);

                t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadRead should succeed for opened ports");
                const uint16_t mask = readButtons(rdram);
                t.IsTrue((mask & entry.mask) == 0, std::string("button should be active-low: ").append(entry.name));
            }

            ps2_stubs::clearPadOverrideState();
            closePadPort(ctx, rdram);
        });

        tc.Run("scePadGetButtonMask returns all buttons", [](TestCase &t)
               {
            R5900Context ctx;
            ps2_stubs::scePadGetButtonMask(nullptr, &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0xFFFF), "button mask should be 0xFFFF");
        });

        tc.Run("basic pad init/port/state functions return expected values", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadInit should succeed");

            ps2_stubs::scePadInit2(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadInit2 should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0), "closed port should report DISCONNECTED");

            openPadPort(ctx, rdram);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadPortOpen should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(6), "scePadGetState should return STABLE");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetReqState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0), "scePadGetReqState should return completed");

            ps2_stubs::scePadGetPortMax(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(2), "scePadGetPortMax should be 2");

            setRegU32(ctx, 4, 0u);
            ps2_stubs::scePadGetSlotMax(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadGetSlotMax should be 1");

            ps2_stubs::scePadGetModVersion(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0x0200), "scePadGetModVersion should be 0x0200");

            closePadPort(ctx, rdram);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadPortClose should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0), "closed port should return DISCONNECTED after close");
        });

        tc.Run("pad command state reports EXECCMD once before returning STABLE", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1u);
            setRegU32(ctx, 7, 3u);
            ps2_stubs::scePadSetMainMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetMainMode should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(5), "first state after mode command should be EXECCMD");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(6), "second state after mode command should return STABLE");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadEnterPressMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadEnterPressMode should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(5), "first state after press-mode command should be EXECCMD");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(6), "second state after press-mode command should return STABLE");

            closePadPort(ctx, rdram);
        });

        tc.Run("pad info and mode helpers return consistent values", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            setRegU32(ctx, 6, static_cast<uint32_t>(-1));
            ps2_stubs::scePadInfoAct(rdram.data(), &ctx, nullptr);
            t.IsTrue(static_cast<uint32_t>(getRegU32(&ctx, 2)) >= 1u, "scePadInfoAct should report at least one actuator descriptor");

            ps2_stubs::scePadInfoComb(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0), "scePadInfoComb should return 0");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1);
            setRegU32(ctx, 7, 0);
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(4), "scePadInfoMode CURID should return digital at open");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 4);
            setRegU32(ctx, 7, static_cast<uint32_t>(-1));
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.IsTrue(static_cast<uint32_t>(getRegU32(&ctx, 2)) >= 1u, "scePadInfoMode table count should be non-zero");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadInfoPressMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadInfoPressMode should report pressure support");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 0u);
            setRegU32(ctx, 7, 3u);
            ps2_stubs::scePadSetMainMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetMainMode should accept digital mode");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1u);
            setRegU32(ctx, 7, 0u);
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(4), "CURID should switch to digital mode");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1u);
            setRegU32(ctx, 7, 3u);
            ps2_stubs::scePadSetMainMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetMainMode should accept analog mode");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 4);
            setRegU32(ctx, 7, 0u);
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(7), "mode table entry should return DualShock in analog mode");

            closePadPort(ctx, rdram);
        });

        tc.Run("pads open in digital mode and switch to analog on scePadSetMainMode", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(6), "freshly opened port should report STABLE");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1);
            setRegU32(ctx, 7, 0);
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(4), "scePadInfoMode CURID should return digital at open");

            runPadRead(ctx, rdram);
            const uint8_t *data = rdram.data() + kPadDataAddr;
            t.Equals(data[1], static_cast<uint8_t>(0x41), "mode byte should be 0x41 (digital) at open");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1);
            setRegU32(ctx, 7, 3);
            ps2_stubs::scePadSetMainMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetMainMode should succeed switching to analog");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1);
            setRegU32(ctx, 7, 0);
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(7), "scePadInfoMode CURID should return analog after SetMainMode");

            // scePadSetMainMode queues a one-shot EXECCMD transient state; pump scePadGetState
            // once so the port settles back to STABLE before reading, mirroring the existing
            // "pad command state reports EXECCMD once before returning STABLE" test.
            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);

            runPadRead(ctx, rdram);
            t.Equals(data[1], static_cast<uint8_t>(0x73), "mode byte should be 0x73 (analog) after SetMainMode");

            closePadPort(ctx, rdram);
        });

        tc.Run("pad setters return success", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadSetActAlign(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetActAlign should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadSetActDirect(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetActDirect should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 0xFFFFu);
            ps2_stubs::scePadSetButtonInfo(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetButtonInfo should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1u);
            setRegU32(ctx, 7, 3u);
            ps2_stubs::scePadSetMainMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetMainMode should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadSetReqState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetReqState should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadSetVrefParam(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetVrefParam should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadSetWarningLevel(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0), "scePadSetWarningLevel should return 0");

            ps2_stubs::scePadEnd(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadEnd should succeed");

            openPadPort(ctx, rdram);
            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadEnterPressMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadEnterPressMode should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadExitPressMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadExitPressMode should succeed");

            closePadPort(ctx, rdram);
        });

        tc.Run("scePadRead fills pressure bytes and honors button info mask", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 0xFFFFu);
            ps2_stubs::scePadSetButtonInfo(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetButtonInfo should accept all buttons");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadEnterPressMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadEnterPressMode should enable pressure data");

            const uint16_t pressedButtons = static_cast<uint16_t>(0xFFFFu &
                                                                   ~kPadBtnLeft &
                                                                   ~kPadBtnUp &
                                                                   ~kPadBtnTriangle &
                                                                   ~kPadBtnCross &
                                                                   ~kPadBtnL1 &
                                                                   ~kPadBtnR2);
            ps2_stubs::setPadOverrideState(pressedButtons, 0x80, 0x80, 0x80, 0x80);
            runPadRead(ctx, rdram);

            const uint8_t *data = rdram.data() + kPadDataAddr;
            t.Equals(data[8], static_cast<uint8_t>(0x00), "right pressure should be clear when not pressed");
            t.Equals(data[9], static_cast<uint8_t>(0xFF), "left pressure should be populated when pressed");
            t.Equals(data[10], static_cast<uint8_t>(0xFF), "up pressure should be populated when pressed");
            t.Equals(data[11], static_cast<uint8_t>(0x00), "down pressure should be clear when not pressed");
            t.Equals(data[12], static_cast<uint8_t>(0xFF), "triangle pressure should be populated when pressed");
            t.Equals(data[13], static_cast<uint8_t>(0x00), "circle pressure should be clear when not pressed");
            t.Equals(data[14], static_cast<uint8_t>(0xFF), "cross pressure should be populated when pressed");
            t.Equals(data[15], static_cast<uint8_t>(0x00), "square pressure should be clear when not pressed");
            t.Equals(data[16], static_cast<uint8_t>(0xFF), "L1 pressure should be populated when pressed");
            t.Equals(data[17], static_cast<uint8_t>(0x00), "L2 pressure should be clear when not pressed");
            t.Equals(data[18], static_cast<uint8_t>(0x00), "R1 pressure should be clear when not pressed");
            t.Equals(data[19], static_cast<uint8_t>(0xFF), "R2 pressure should be populated when pressed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, static_cast<uint32_t>(kPadBtnL1 | kPadBtnR2));
            ps2_stubs::scePadSetButtonInfo(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetButtonInfo should narrow the enabled pressure mask");

            runPadRead(ctx, rdram);

            t.Equals(data[9], static_cast<uint8_t>(0x00), "masked-out direction pressure should clear");
            t.Equals(data[10], static_cast<uint8_t>(0x00), "masked-out direction pressure should clear");
            t.Equals(data[12], static_cast<uint8_t>(0x00), "masked-out face-button pressure should clear");
            t.Equals(data[14], static_cast<uint8_t>(0x00), "masked-out face-button pressure should clear");
            t.Equals(data[16], static_cast<uint8_t>(0xFF), "enabled L1 pressure should remain populated");
            t.Equals(data[19], static_cast<uint8_t>(0xFF), "enabled R2 pressure should remain populated");

            ps2_stubs::clearPadOverrideState();
            closePadPort(ctx, rdram);
        });

        tc.Run("pad string helpers map state codes", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            setRegU32(ctx, 4, 1);
            setRegU32(ctx, 5, kPadDataAddr);
            ps2_stubs::scePadStateIntToStr(rdram.data(), &ctx, nullptr);
            t.IsTrue(std::string(reinterpret_cast<const char *>(rdram.data() + kPadDataAddr)).find("FINDPAD") != std::string::npos,
                     "state 1 should map to FINDPAD");

            setRegU32(ctx, 4, 0);
            setRegU32(ctx, 5, kPadDataAddr + 64);
            ps2_stubs::scePadStateIntToStr(rdram.data(), &ctx, nullptr);
            t.IsTrue(std::string(reinterpret_cast<const char *>(rdram.data() + kPadDataAddr + 64)).find("DISCONNECTED") != std::string::npos,
                     "state 0 should map to DISCONNECTED");

            setRegU32(ctx, 4, 1);
            setRegU32(ctx, 5, kPadDataAddr + 128);
            ps2_stubs::scePadReqIntToStr(rdram.data(), &ctx, nullptr);
            t.IsTrue(std::string(reinterpret_cast<const char *>(rdram.data() + kPadDataAddr + 128)).find("BUSY") != std::string::npos,
                     "req state 1 should map to BUSY");
        });
        tc.Run("scePadGetFrameCount increments", [](TestCase &t)
               {
            R5900Context ctx;
            ps2_stubs::scePadGetFrameCount(nullptr, &ctx, nullptr);
            const uint32_t first = getRegU32(&ctx, 2);
            ps2_stubs::scePadGetFrameCount(nullptr, &ctx, nullptr);
            const uint32_t second = getRegU32(&ctx, 2);
            t.Equals(second, first + 1, "frame count should increment");
        });

        tc.Run("scePadStateIntToStr and scePadReqIntToStr write strings", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            setRegU32(ctx, 4, 6);
            setRegU32(ctx, 5, kPadDataAddr);
            ps2_stubs::scePadStateIntToStr(rdram.data(), &ctx, nullptr);
            const char *stateStr = reinterpret_cast<const char *>(rdram.data() + kPadDataAddr);
            t.IsTrue(std::string(stateStr).find("STABLE") != std::string::npos, "state string should include STABLE");

            setRegU32(ctx, 4, 0);
            setRegU32(ctx, 5, kPadDataAddr + 64);
            ps2_stubs::scePadReqIntToStr(rdram.data(), &ctx, nullptr);
            const char *reqStr = reinterpret_cast<const char *>(rdram.data() + kPadDataAddr + 64);
            t.IsTrue(std::string(reqStr).find("COMPLETE") != std::string::npos, "req string should include COMPLETE");
        });
    });
}
