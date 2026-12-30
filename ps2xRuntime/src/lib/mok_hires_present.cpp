// Zero-copy presentation of the higher-resolution picture: see mok_hires_present.h.
// No raylib here (its names clash with windows.h); ps2_runtime.cpp wraps the GL texture.

#include "mok_hires_present.h"
#include "runtime/gs/gs_hires.h"

#if defined(_WIN32) && (!defined(MOK_RENDERER_D3D11) || MOK_RENDERER_D3D11) // 0: left out, see MOK_RENDERERS in CMakeLists.txt

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <GL/gl.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace
{
    constexpr GLenum kWglAccessReadOnlyNV = 0x0000;
    constexpr GLenum kClampToEdge = 0x812F;
    constexpr GLenum kSyncGpuCommandsComplete = 0x9117;
    constexpr GLenum kAlreadySignaled = 0x911A;
    constexpr GLenum kConditionSatisfied = 0x911C;

    using PFN_wglDXOpenDeviceNV = HANDLE(WINAPI *)(void *dxDevice);
    using PFN_wglDXRegisterObjectNV = HANDLE(WINAPI *)(HANDLE hDevice, void *dxObject, GLuint name, GLenum type, GLenum access);
    using PFN_wglDXUnregisterObjectNV = BOOL(WINAPI *)(HANDLE hDevice, HANDLE hObject);
    using PFN_wglDXLockObjectsNV = BOOL(WINAPI *)(HANDLE hDevice, GLint count, HANDLE *hObjects);
    using PFN_wglDXUnlockObjectsNV = BOOL(WINAPI *)(HANDLE hDevice, GLint count, HANDLE *hObjects);
    using PFN_wglGetExtensionsStringARB = const char *(WINAPI *)(HDC hdc);
    using GLsyncT = void *;
    using PFN_glFenceSync = GLsyncT(APIENTRY *)(GLenum condition, GLbitfield flags);
    using PFN_glClientWaitSync = GLenum(APIENTRY *)(GLsyncT sync, GLbitfield flags, uint64_t timeout);
    using PFN_glDeleteSync = void(APIENTRY *)(GLsyncT sync);

    struct Api
    {
        PFN_wglDXOpenDeviceNV open = nullptr;
        PFN_wglDXRegisterObjectNV reg = nullptr;
        PFN_wglDXUnregisterObjectNV unreg = nullptr;
        PFN_wglDXLockObjectsNV lock = nullptr;
        PFN_wglDXUnlockObjectsNV unlock = nullptr;
        PFN_glFenceSync fenceSync = nullptr;
        PFN_glClientWaitSync clientWaitSync = nullptr;
        PFN_glDeleteSync deleteSync = nullptr;
    } api;

    struct Slot
    {
        ComPtr<ID3D11Texture2D> tex; // the GS device's texture opened on our device
        GLuint glTex = 0;
        HANDLE object = nullptr;
    };

    struct PendingRelease
    {
        int slot = -1;
        uint32_t ringGen = 0u;
        GLsyncT sync = nullptr;
    };

    struct State
    {
        bool tried = false;
        bool on = false;
        int attempts = 0;
        ComPtr<ID3D11Device> device;
        HANDLE interop = nullptr;
        uint32_t ringGen = 0u;
        uint32_t ringW = 0u, ringH = 0u;
        std::array<Slot, gshires::kShareSlots> slots;
        gshires::LatchedSlot cur;      // shown now (pinned)
        GLsyncT curSync = nullptr;     // GPU fence after the last draw that read it
        bool locked = false;
        std::vector<PendingRelease> releases;
    } g;

    bool loadApi()
    {
        auto getExt = reinterpret_cast<PFN_wglGetExtensionsStringARB>(wglGetProcAddress("wglGetExtensionsStringARB"));
        const char *ext = getExt ? getExt(wglGetCurrentDC()) : nullptr;
        if (!ext || !std::strstr(ext, "WGL_NV_DX_interop"))
            return false;
        api.open = reinterpret_cast<PFN_wglDXOpenDeviceNV>(wglGetProcAddress("wglDXOpenDeviceNV"));
        api.reg = reinterpret_cast<PFN_wglDXRegisterObjectNV>(wglGetProcAddress("wglDXRegisterObjectNV"));
        api.unreg = reinterpret_cast<PFN_wglDXUnregisterObjectNV>(wglGetProcAddress("wglDXUnregisterObjectNV"));
        api.lock = reinterpret_cast<PFN_wglDXLockObjectsNV>(wglGetProcAddress("wglDXLockObjectsNV"));
        api.unlock = reinterpret_cast<PFN_wglDXUnlockObjectsNV>(wglGetProcAddress("wglDXUnlockObjectsNV"));
        api.fenceSync = reinterpret_cast<PFN_glFenceSync>(wglGetProcAddress("glFenceSync"));
        api.clientWaitSync = reinterpret_cast<PFN_glClientWaitSync>(wglGetProcAddress("glClientWaitSync"));
        api.deleteSync = reinterpret_cast<PFN_glDeleteSync>(wglGetProcAddress("glDeleteSync"));
        return api.open && api.reg && api.unreg && api.lock && api.unlock && api.fenceSync && api.clientWaitSync && api.deleteSync;
    }

    // A Direct3D device of our own on the GPU the GS renderer runs on, opened for GL interop.
    bool init()
    {
        if (g.tried)
            return g.on;
        const uint64_t luid = gshires::adapterLuid();
        if (luid == 0u)
        {
            // The GS renderer may not exist yet; give up after a while (no GPU renderer at all).
            if (++g.attempts > 600)
                g.tried = true;
            return false;
        }
        g.tried = true;
        if (gshires::vulkanRaster()) // after the Vulkan window failed: OpenGL cannot open its pictures, they are read back
        {
            gshires::setZeroCopy(false);
            return false;
        }
        const char *off = std::getenv("PS2X_HIRES_NOINTEROP");
        if (off && off[0] == '1')
            return false;
        if (!loadApi())
        {
            std::fprintf(stderr, "[hires] no WGL_NV_DX_interop: the high-resolution picture is read back through the CPU\n");
            return false;
        }
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter1> adapter;
        LUID want{};
        want.LowPart = static_cast<DWORD>(luid & 0xFFFFFFFFu);
        want.HighPart = static_cast<LONG>(luid >> 32);
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumAdapterByLuid(want, IID_PPV_ARGS(&adapter))))
        {
            std::fprintf(stderr, "[hires] the GS renderer's GPU was not found for sharing\n");
            return false;
        }
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        if (FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &g.device, nullptr,
                                     nullptr)))
        {
            std::fprintf(stderr, "[hires] no Direct3D 11 device for sharing\n");
            return false;
        }
        g.interop = api.open(g.device.Get());
        if (!g.interop)
        {
            std::fprintf(stderr, "[hires] OpenGL cannot share with the GS renderer's GPU (another GPU runs the window?)\n");
            g.device.Reset();
            return false;
        }
        DXGI_ADAPTER_DESC1 d{};
        adapter->GetDesc1(&d);
        std::fprintf(stderr, "[hires] zero-copy presentation on %ls (the picture stays on the GPU)\n", d.Description);
        g.on = true;
        gshires::setZeroCopy(true);
        return true;
    }

    void releaseRing()
    {
        for (Slot &s : g.slots)
        {
            if (s.object)
                api.unreg(g.interop, s.object);
            if (s.glTex)
                glDeleteTextures(1, &s.glTex);
            s = Slot{};
        }
        g.ringW = g.ringH = 0u;
    }

    // (Re)opens the GS ring when it was made again (first use, scale or display size change).
    bool syncRing()
    {
        gshires::ShareRing ring;
        if (!gshires::shareRing(ring))
            return false;
        if (ring.generation == g.ringGen && g.slots[0].object)
            return true;
        releaseRing();
        g.ringGen = ring.generation;
        for (uint32_t i = 0; i < gshires::kShareSlots; ++i)
        {
            Slot &s = g.slots[i];
            if (FAILED(g.device->OpenSharedResource(static_cast<HANDLE>(ring.handles[i]), IID_PPV_ARGS(&s.tex))))
            {
                std::fprintf(stderr, "[hires] could not open shared picture %u\n", i);
                releaseRing();
                return false;
            }
            glGenTextures(1, &s.glTex);
            s.object = api.reg(g.interop, s.tex.Get(), s.glTex, GL_TEXTURE_2D, kWglAccessReadOnlyNV);
            if (!s.object)
            {
                std::fprintf(stderr, "[hires] could not register shared picture %u with OpenGL\n", i);
                releaseRing();
                return false;
            }
            // Linear, clamped, no mipmaps (the GL default minification would leave it incomplete).
            if (api.lock(g.interop, 1, &s.object))
            {
                glBindTexture(GL_TEXTURE_2D, s.glTex);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, kClampToEdge);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, kClampToEdge);
                glBindTexture(GL_TEXTURE_2D, 0);
                api.unlock(g.interop, 1, &s.object);
            }
        }
        g.ringW = ring.width;
        g.ringH = ring.height;
        std::fprintf(stderr, "[hires] shared pictures %ux%u opened\n", ring.width, ring.height);
        return true;
    }

    // Hands a slot back to the GS thread once our GPU finished reading it.
    void queueRelease(const gshires::LatchedSlot &slot, GLsyncT sync)
    {
        if (slot.slot < 0)
            return;
        if (!sync)
        {
            gshires::releaseSlot(slot.slot, slot.ringGen);
            return;
        }
        g.releases.push_back(PendingRelease{slot.slot, slot.ringGen, sync});
    }

    void processReleases()
    {
        for (size_t i = 0; i < g.releases.size();)
        {
            const GLenum r = api.clientWaitSync(g.releases[i].sync, 0, 0);
            if (r == kAlreadySignaled || r == kConditionSatisfied)
            {
                api.deleteSync(g.releases[i].sync);
                gshires::releaseSlot(g.releases[i].slot, g.releases[i].ringGen);
                g.releases.erase(g.releases.begin() + static_cast<std::ptrdiff_t>(i));
            }
            else
                ++i;
        }
    }

    void retireCurrent()
    {
        queueRelease(g.cur, g.curSync);
        g.cur = gshires::LatchedSlot{};
        g.curSync = nullptr;
    }
}

namespace mokhires
{
bool update()
{
    if (!init())
        return false;
    processReleases();
    gshires::LatchedSlot ls;
    const int r = gshires::takeLatchedSlot(ls);
    if (r == 0)
        return true;
    if (r < 0)
    {
        retireCurrent();
        return true;
    }
    if (!syncRing() || ls.ringGen != g.ringGen || ls.slot < 0 || !g.slots[static_cast<size_t>(ls.slot)].object)
    {
        gshires::releaseSlot(ls.slot, ls.ringGen);
        retireCurrent();
        return true;
    }
    // The resolve was handed to the GPU at the vblank capture; it is normally done long before this.
    if (!gshires::waitSlot(ls.fence, 25u))
    {
        gshires::releaseSlot(ls.slot, ls.ringGen); // keep the previous picture this time
        return true;
    }
    retireCurrent();
    g.cur = ls;
    return true;
}

bool current(unsigned &glTexture, int &width, int &height, int &texWidth, int &texHeight)
{
    if (!g.on || g.cur.slot < 0)
        return false;
    const Slot &s = g.slots[static_cast<size_t>(g.cur.slot)];
    if (!s.object)
        return false;
    glTexture = s.glTex;
    width = static_cast<int>(g.cur.width);
    height = static_cast<int>(g.cur.height);
    texWidth = static_cast<int>(g.ringW);
    texHeight = static_cast<int>(g.ringH);
    return width > 0 && height > 0 && texWidth >= width && texHeight >= height;
}

bool beginDraw()
{
    if (!g.on || g.cur.slot < 0 || g.locked)
        return false;
    Slot &s = g.slots[static_cast<size_t>(g.cur.slot)];
    if (!s.object || !api.lock(g.interop, 1, &s.object))
        return false;
    g.locked = true;
    return true;
}

void endDraw()
{
    if (!g.locked)
        return;
    Slot &s = g.slots[static_cast<size_t>(g.cur.slot)];
    api.unlock(g.interop, 1, &s.object);
    g.locked = false;
    if (g.curSync)
        api.deleteSync(g.curSync);
    g.curSync = api.fenceSync(kSyncGpuCommandsComplete, 0);
}

void dropCurrent()
{
    if (g.on)
        retireCurrent();
}
}

#else

namespace mokhires
{
bool update() { return false; }
bool current(unsigned &, int &, int &, int &, int &) { return false; }
bool beginDraw() { return false; }
void endDraw() {}
void dropCurrent() {}
}

#endif
