// Modern camera for the Mark of Kri PC port: see include/runtime/mok_modern_camera.h and
// audits/modern_camera/DESIGN.md. The camera maths and the L1 logic are in mok_modern_camera_core.h.
//
// Guest functions used here (SCUS_971.40):
//   0x105f58 Camera::update(this)    once per game frame, does nothing while paused. Hooked before it runs, to see
//            what kind of camera the game wants.
//   0x106b90 Camera::updateEnvironmentCollisions(this, Vector3d *)   called by update at 0x106748 with the new eye
//            and, 0x10 behind it, the new look-at point, both on update's stack and read back afterwards. Replaced
//            while the orbit camera is on: shake, wobble and everything after it stay the game's.
//   0x18ca10 evcollis_check(type, from, to, result, flags, float)    the game's own ray against the level

#include "runtime/mok_modern_camera.h"
#include "runtime/mok_glyphs.h"
#include "mok_modern_camera_core.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_memory.h"
#include "mok_modern_camera_mouse.h" // windows.h: after the PS2 headers, which use names it defines

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace mokcam
{
namespace
{
    constexpr uint32_t kCameraUpdate = 0x105F58u, kCollisions = 0x106B90u, kCollisionsReturn = 0x106750u;
    constexpr uint32_t kRay = 0x18CA10u;

    constexpr uint32_t gPlayer1Handle = 0x436C24u, gPadManager = 0x436C28u, gCameraManager = 0x436C38u;
    constexpr uint32_t gMainMenu = 0x43523Cu, gPaused = 0x3DB070u, gPlayerPaused = 0x436CACu;
    constexpr uint32_t gFlying = 0x3DBB50u, gCollisionsOn = 0x3DBB58u, gRawStep = 0x3DBA78u, gTune = 0x3DBE40u;
    constexpr uint32_t gLookKey = 0x436C8Cu, gBirdKey = 0x436C98u;
    constexpr uint32_t kGuestL1 = 4u;

    // The game's camera modes (Camera +0x270).
    enum Mode : uint32_t
    {
        kNormal = 1,
        kBow = 6,
        kLock = 7,
        kLook = 8,
        kWall = 9,
        kRoof = 10,
        kFollow = 11,
        kGrab = 0x11,
        kDeath = 0x12,
        kCombo = 0x13
    };

    PS2Runtime::RecompiledFunction g_updateOriginal = nullptr;
    PS2Runtime::RecompiledFunction g_collisionsOriginal = nullptr;
    bool g_ready = false;
    bool g_log = false;

    // Between the pad read and the camera update. Both normally run on the game thread.
    std::mutex g_mutex;
    PadGate g_gate;
    struct Shared
    {
        Options options;
        Scene scene = Scene::Original;
        L1Role role = L1Role::Look;
        bool bow = false, locked = false;
        double cameraAt = -10.0; // when the camera last ran
        uint32_t frame = 0;
        float x = 0.0f, y = 0.0f; // the stick, when the camera has it
        bool sweeping = false;
        bool playing = false;       // no menu, as of the last camera update
        bool mouseToCamera = false; // the mouse movement waits for the next camera update
    } g_shared;
    MouseSweep g_sweep;
    bool g_l1Before = false;
    std::atomic<bool> g_enabled{false};
    std::atomic<uint32_t> g_travel{0};

    // Game thread only.
    Rig g_rig;
    bool g_driving = false;     // the orbit camera made the last picture
    bool g_wantDrive = false;   // it is to make this one
    bool g_cut = false;
    bool g_onlyBusy = false;    // since the orbit camera stopped there was nothing but a combo or grab camera
    float g_away = 0.0f;        // and for how long
    V3 g_lastEye;

    double seconds()
    {
        return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    // The pointer belongs to the game (asked by the mouse thread).
    bool wantsMouse()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return g_shared.options.enabled && g_shared.playing && seconds() - g_shared.cameraAt < 0.5 && !mokglyph::settingsOpen();
    }

    void takeMouse(float &x, float &y)
    {
        int64_t dx, dy;
        mouse::take(dx, dy);
        x = static_cast<float>(dx);
        y = static_cast<float>(dy);
        g_travel.fetch_add(static_cast<uint32_t>(std::min(std::fabs(x) + std::fabs(y), 1e6f)), std::memory_order_relaxed);
    }

    uint32_t rd32(const uint8_t *rdram, uint32_t a)
    {
        uint32_t v;
        std::memcpy(&v, rdram + (a & PS2_RAM_MASK), 4);
        return v;
    }
    float rdF(const uint8_t *rdram, uint32_t a)
    {
        float v;
        std::memcpy(&v, rdram + (a & PS2_RAM_MASK), 4);
        return v;
    }
    V3 rdV(const uint8_t *rdram, uint32_t a) { return {rdF(rdram, a), rdF(rdram, a + 4u), rdF(rdram, a + 8u)}; }
    void wr32(uint8_t *rdram, uint32_t a, uint32_t v) { std::memcpy(rdram + (a & PS2_RAM_MASK), &v, 4); }
    void wrF(uint8_t *rdram, uint32_t a, float v) { std::memcpy(rdram + (a & PS2_RAM_MASK), &v, 4); }
    void wrV(uint8_t *rdram, uint32_t a, const V3 &v)
    {
        wrF(rdram, a, v.x);
        wrF(rdram, a + 4u, v.y);
        wrF(rdram, a + 8u, v.z);
    }
    // An object in main memory, all of it inside the RAM (the scratchpad is not).
    bool inRam(uint32_t a, uint32_t bytes)
    {
        const uint32_t segment = a >> 28, p = a & 0x1FFFFFFFu;
        return segment != 7u && segment != 1u && (a & 3u) == 0u && p >= 0x1000u && p < PS2_RAM_SIZE &&
               bytes <= PS2_RAM_SIZE - p;
    }

    struct Player
    {
        uint32_t object = 0;
        V3 position;
        float facing = 0.0f;
        uint32_t lock = 4; // current target group, 4 = none
        bool locked = false;
    };
    constexpr uint32_t kLocks = 0x17F0u, kLockSize = 0x40u; // three PlayerLock: +0x20 centre, +0x30 how many

    bool readPlayer(const uint8_t *rdram, Player &out)
    {
        const uint32_t handle = rd32(rdram, gPlayer1Handle);
        if (!inRam(handle, 0x14u))
            return false;
        out.object = rd32(rdram, handle + 0x10u);
        if (!inRam(out.object, 0x1CC0u))
            return false;
        const uint32_t model = rd32(rdram, out.object + 0xA50u);
        if (!inRam(model, 0x50u))
            return false;
        out.position = rdV(rdram, model + 0x40u);
        out.facing = rdF(rdram, model + 4u);
        out.lock = rd32(rdram, out.object + 0xB0Cu);
        for (uint32_t i = 0; i < 3u; ++i)
            out.locked = out.locked || (rd32(rdram, out.object + kLocks + i * kLockSize + 0x30u) & 0xFFu) != 0u;
        return finite(out.position) && std::isfinite(out.facing);
    }

    // The position of the group the player is fighting, and how far away the farthest group is.
    bool readTargets(const uint8_t *rdram, const Player &player, V3 &centre, float &spread)
    {
        bool current = false;
        spread = 0.0f;
        for (uint32_t i = 0; i < 3u; ++i)
        {
            const uint32_t lock = player.object + kLocks + i * kLockSize;
            if ((rd32(rdram, lock + 0x30u) & 0xFFu) == 0u)
                continue;
            const V3 at = rdV(rdram, lock + 0x20u);
            const float distance = finite(at) ? length(at - player.position) : 1e9f;
            if (distance > 25.0f) // left behind, or not filled in yet
                continue;
            spread = std::max(spread, distance);
            if (i == player.lock)
            {
                centre = at;
                current = true;
            }
        }
        return current;
    }

    Scene sceneFor(uint32_t mode)
    {
        switch (mode)
        {
        case kNormal:
        case kFollow:
        case kLock:
            return Scene::Orbit;
        case kCombo:
        case kGrab:
        case kDeath:
            return Scene::Busy;
        case kWall:
        case kRoof:
            return Scene::Fixed;
        case kLook:
            return Scene::Look;
        default:
            return Scene::Original;
        }
    }

    void cameraUpdate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t camera = GPR_U32(ctx, 4);
        const uint32_t manager = rd32(rdram, gCameraManager);
        if (!inRam(camera, 0x4E0u) || !inRam(manager, 0x6F4u) || rd32(rdram, manager + 0x6F0u) != camera)
        {
            g_updateOriginal(rdram, ctx, runtime);
            return;
        }

        const bool frozen = (rd32(rdram, gPaused) & 1u) != 0u || rd32(rdram, gMainMenu) != 0u;
        Player player;
        const bool havePlayer = readPlayer(rdram, player);
        const uint32_t mode = rd32(rdram, camera + 0x270u);
        const bool onPlayer = havePlayer && rd32(rdram, camera + 0x30Cu) == rd32(rdram, gPlayer1Handle);
        Scene scene = Scene::Original;
        if (!frozen && onPlayer && rd32(rdram, gFlying) == 0u && rd32(rdram, gCollisionsOn) != 0u)
            scene = sceneFor(mode);

        bool enabled;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            enabled = g_shared.options.enabled;
            Scene forPad = scene;
            // A script has stopped the player, or a message is waiting for a button.
            const uint32_t pads = rd32(rdram, gPadManager);
            if (rd32(rdram, gPlayerPaused) != 0u || (inRam(pads, 0x1D0u) && rd32(rdram, pads + 8u + 0x1B8u) != 0u))
                forPad = Scene::Original;
            if (g_log && enabled && forPad != g_shared.scene)
                std::fprintf(stderr, "[camera] mode %u: scene %d -> %d\n", mode, int(g_shared.scene), int(forPad));
            g_shared.scene = forPad;
            const uint32_t look = rd32(rdram, gLookKey), bird = rd32(rdram, gBirdKey);
            g_shared.role = look == kGuestL1 ? L1Role::Look : bird == kGuestL1 ? L1Role::Bird : L1Role::Other;
            g_shared.bow = havePlayer && rd32(rdram, player.object + 0xD54u) == 3u &&
                           rd32(rdram, player.object + 0x1C88u) != 0u;
            g_shared.locked = havePlayer && player.locked;
            g_shared.playing = !frozen && havePlayer;
            g_shared.cameraAt = seconds();
            ++g_shared.frame;
        }

        if (!frozen) // a pause changes nothing: the picture goes on where it stopped
        {
            const float step = std::clamp(rdF(rdram, gRawStep), 0.0f, 0.05f);
            g_wantDrive = enabled && scene == Scene::Orbit;
            if (!g_wantDrive)
            {
                g_onlyBusy = enabled && scene == Scene::Busy && (g_driving || g_onlyBusy);
                g_away = g_driving ? 0.0f : g_away + step;
                g_driving = false;
            }
            // The game put the camera somewhere else since the last picture (its shake moves it far less).
            const V3 eye = rdV(rdram, camera + 0x90u);
            g_cut = g_driving && !(length(eye - g_lastEye) < 1.5f);
        }
        g_updateOriginal(rdram, ctx, runtime);
    }

    // The game's ray against the level, called in the middle of its camera update. A guest function may stop early
    // so that the scheduler can deliver an interrupt; it is carried on right here until it is through, which only
    // puts the interrupt off for a few microseconds.
    struct GuestRay
    {
        uint8_t *rdram;
        R5900Context *ctx;
        PS2Runtime *runtime;
        const R5900Context &saved;
        uint32_t savedSp;
        bool usable;
        bool broken = false;

        bool operator()(const V3 &from, const V3 &to, V3 &hit)
        {
            if (!usable || broken)
                return false;
            const uint32_t frame = (savedSp - 0x100u) & ~0xFu;
            const uint32_t a = frame + 0x20u, b = frame + 0x30u, result = frame + 0x40u;
            wrV(rdram, a, from);
            wrF(rdram, a + 12u, 1.0f);
            wrV(rdram, b, to);
            wrF(rdram, b + 12u, 1.0f);
            *ctx = saved;
            SET_GPR_U32(ctx, 4, 0u);
            SET_GPR_U32(ctx, 5, a);
            SET_GPR_U32(ctx, 6, b);
            SET_GPR_U32(ctx, 7, result);
            SET_GPR_U32(ctx, 8, 1u);
            SET_GPR_U32(ctx, 29, frame);
            SET_GPR_U32(ctx, 31, kCollisionsReturn);
            ctx->f[12] = 99999.0f;
            ctx->pc = kRay;
            for (int i = 0; ctx->pc != kCollisionsReturn; ++i)
            {
                if (i > 100000 || !runtime->hasFunction(ctx->pc))
                {
                    std::fprintf(stderr, "[camera] level ray stopped at 0x%x; wall checks are off for this picture\n", ctx->pc);
                    broken = true;
                    return false;
                }
                runtime->lookupFunction(ctx->pc)(rdram, ctx, runtime);
            }
            if (GPR_U32(ctx, 2) == 0u)
                return false;
            hit = rdV(rdram, result);
            return true;
        }
    };

    void cameraCollisions(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t camera = GPR_U32(ctx, 4), points = GPR_U32(ctx, 5);
        Player player;
        // The mode may have changed since the hook on update looked at it.
        if (!g_wantDrive || GPR_U32(ctx, 31) != kCollisionsReturn || !inRam(points, 0x20u) || !inRam(camera, 0x4E0u) ||
            sceneFor(rd32(rdram, camera + 0x270u)) != Scene::Orbit || !readPlayer(rdram, player))
        {
            g_driving = false;
            g_collisionsOriginal(rdram, ctx, runtime);
            return;
        }

        RigIn in;
        in.dt = rdF(rdram, gRawStep); // real time, also in slow motion
        const float height = rdF(rdram, gTune), rise = rdF(rdram, gTune + 4u) - height, back = rdF(rdram, gTune + 8u);
        if (height > 0.5f && height < 6.0f && back > 2.0f && back < 20.0f && std::fabs(rise) < back)
        {
            in.distance = std::sqrt(rise * rise + back * back);
            in.pitch = std::atan2(rise, back);
            in.pivot = player.position + V3{0.0f, height, 0.0f};
        }
        else
            in.pivot = player.position + V3{0.0f, 2.6f, 0.0f};
        in.facing = player.facing;
        in.eyeNow = rdV(rdram, camera + 0x90u);
        in.toNow = rdV(rdram, camera + 0xB0u);
        in.seed = !g_driving || g_cut;
        in.keepDirection = !g_driving && g_onlyBusy && g_away < 4.0f;
        in.alert = player.locked;
        in.combat = readTargets(rdram, player, in.target, in.spread);
        in.target.y += 1.5f; // from the feet to the chest
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            const Options &o = g_shared.options;
            in.stickX = g_shared.x;
            in.stickY = g_shared.y;
            in.sweeping = g_shared.sweeping;
            in.gainX = o.invertX ? -o.speedX : o.speedX;
            in.gainY = o.invertY ? -o.speedY : o.speedY;
            if (g_shared.mouseToCamera)
            {
                takeMouse(in.mouseX, in.mouseY);
                in.mouseX *= kMouseTurn * (o.invertX ? -o.mouse : o.mouse);
                in.mouseY *= kMouseTurn * (o.invertY ? -o.mouse : o.mouse);
            }
        }
        if (g_log && in.seed)
            std::fprintf(stderr, "[camera] orbit %s (%.1f s away%s)\n", g_cut ? "after a cut" : "on", g_away,
                         in.keepDirection ? ", same direction as before" : "");

        const R5900Context saved = *ctx;
        const uint32_t sp = GPR_U32(ctx, 29);
        GuestRay ray{rdram, ctx, runtime, saved, sp, inRam((sp - 0x4000u) & ~3u, 0x4000u)};
        const RigOut out = g_rig.step(in, ray);
        *ctx = saved;
        if (!finite(out.eye) || !finite(out.to))
        {
            g_rig.reset();
            g_driving = false;
            g_collisionsOriginal(rdram, ctx, runtime);
            return;
        }

        wrV(rdram, points, out.eye);
        wrV(rdram, points + 0x10u, out.to);
        g_lastEye = out.eye;
        g_driving = true;
        g_cut = false;
        // What the game's own check leaves behind when nothing is in the way: its counters would otherwise make it
        // change the camera mode because "the player cannot be seen".
        const uint32_t flags = rd32(rdram, camera + 0x354u);
        wr32(rdram, camera + 0x354u, flags & 0xFFFF0000u);
        wr32(rdram, camera + 0x340u, 0u);
        wr32(rdram, camera + 0x344u, 0u);
        wr32(rdram, camera + 0x34Cu, 1u);
        for (uint32_t i = 0; i < 16u; i += 4u) // where the look-at point was
            wr32(rdram, camera + 0x360u + i, rd32(rdram, camera + 0x280u + i));
        ctx->pc = GPR_U32(ctx, 31);
    }

    bool hook(PS2Runtime *rt, uint32_t address, PS2Runtime::RecompiledFunction fn, PS2Runtime::RecompiledFunction &original)
    {
        if (!rt->hasFunction(address))
            return false;
        const PS2Runtime::RecompiledFunction current = rt->lookupFunction(address);
        if (current == fn)
            return original != nullptr; // already installed (the port restarted the game)
        original = current;
        return original && rt->registerFunction(address, fn);
    }
} // namespace

void install(PS2Runtime *runtime)
{
    const char *log = std::getenv("PS2X_CAMERA_LOG");
    g_log = log && log[0] == '1';
    // The game may have been restarted: nothing known about its memory holds any more.
    g_rig.reset();
    g_driving = g_wantDrive = g_cut = g_onlyBusy = false;
    const bool collisions = runtime->hasFunction(kRay) && hook(runtime, kCollisions, &cameraCollisions, g_collisionsOriginal);
    const bool update = collisions && hook(runtime, kCameraUpdate, &cameraUpdate, g_updateOriginal);
    std::lock_guard<std::mutex> lock(g_mutex);
    g_gate.reset();
    g_sweep.reset();
    const Options options = g_shared.options;
    g_shared = Shared{};
    g_shared.options = options;
    g_ready = update;
    std::fprintf(stderr, "[camera] modern camera hooks: update=%d collisions=%d\n", update, collisions);
}

void filterPad(uint16_t &buttons, float &gameX, float &gameY, float stickX, float stickY, const Options &options)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_shared.options = options;
    g_shared.options.enabled = options.enabled && g_ready;
    g_shared.x = g_shared.y = 0.0f;
    g_enabled = g_shared.options.enabled;
    if (!g_shared.options.enabled)
    {
        g_gate.reset();
        g_shared.sweeping = g_shared.mouseToCamera = false;
        return;
    }

    constexpr uint16_t kL1 = 0x0400u, kFaces = 0xF000u;
    GateIn in;
    in.now = seconds();
    in.l1 = (buttons & kL1) == 0u;
    in.stick = std::min(std::sqrt(stickX * stickX + stickY * stickY), 1.0f);
    in.face = (buttons & kFaces) != kFaces;
    in.scene = in.now - g_shared.cameraAt < 0.5 ? g_shared.scene : Scene::Original; // movies, loading, title
    in.role = g_shared.role;
    in.bow = g_shared.bow;
    in.locked = g_shared.locked;
    in.frame = g_shared.frame;
    // While L1 is held the mouse is the targeting stick; what was moved before L1 went down is not part of it.
    float mouseX = 0.0f, mouseY = 0.0f;
    if (in.l1)
    {
        takeMouse(mouseX, mouseY);
        if (g_l1Before)
            g_sweep.add(mouseX * options.mouse, mouseY * options.mouse);
        in.mouse = g_sweep.stick(mouseX, mouseY);
        in.flick = g_sweep.flick();
    }
    else
        g_sweep.reset();
    g_l1Before = in.l1;
    const GateOut out = g_gate.step(in);

    buttons = static_cast<uint16_t>(out.l1 ? buttons & ~kL1 : buttons | kL1);
    if (!out.stickToGame)
        gameX = gameY = 0.0f;
    if (out.mouseToGame && in.mouse && in.stick <= PadGate::kSweepTilt)
    {
        gameX = mouseX;
        gameY = mouseY;
    }
    g_shared.mouseToCamera = out.stickToCamera;
    if (!in.l1 && !out.stickToCamera) // nobody's: it must not turn the camera later
        takeMouse(mouseX, mouseY);
    if (out.stickToCamera)
    {
        g_shared.x = stickX;
        g_shared.y = stickY;
    }
    g_shared.sweeping = out.sweeping;
}

bool enabled()
{
    return g_enabled;
}

bool windowFrame(void *window)
{
    if (g_enabled)
        mouse::beat(window, &wantsMouse);
    return mouse::captured();
}

bool mouseCaptured()
{
    return mouse::captured();
}

uint32_t mouseButtons()
{
    return mouse::takeButtons();
}

uint32_t mouseTravel()
{
    return g_travel.load(std::memory_order_relaxed);
}
} // namespace mokcam
