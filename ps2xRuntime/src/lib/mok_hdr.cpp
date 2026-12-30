// HDR presentation for the Mark of Kri PC port (Windows).
//
// The window is GLFW/raylib on OpenGL, which cannot hand an HDR picture to Windows. When HDR is on,
// the finished SDR frame is mapped to HDR by a GL pass that draws into a Direct3D 11 texture shared
// with GL (WGL_NV_DX_interop2). That texture is copied into the back buffer of a DXGI flip-model swap
// chain (R16G16B16A16_FLOAT, scRGB) on a child window covering the game window, and presented there.
// The child is disabled and transparent to hit tests, so mouse and keyboard still reach GLFW.
//
// No raylib here: its names clash with windows.h. mok_pc_settings.cpp drives this through mok_hdr.h.

#include "mok_hdr.h"

#if defined(_WIN32)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <GL/gl.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "opengl32.lib")

#include "runtime/mok_presets_query.h" // here because this file has windows.h and no raylib

using Microsoft::WRL::ComPtr;

namespace
{
    // WGL_NV_DX_interop / interop2
    constexpr GLenum kWglAccessWriteDiscardNV = 0x0002;
    using PFN_wglDXOpenDeviceNV = HANDLE(WINAPI *)(void *dxDevice);
    using PFN_wglDXCloseDeviceNV = BOOL(WINAPI *)(HANDLE hDevice);
    using PFN_wglDXRegisterObjectNV = HANDLE(WINAPI *)(HANDLE hDevice, void *dxObject, GLuint name, GLenum type, GLenum access);
    using PFN_wglDXUnregisterObjectNV = BOOL(WINAPI *)(HANDLE hDevice, HANDLE hObject);
    using PFN_wglDXLockObjectsNV = BOOL(WINAPI *)(HANDLE hDevice, GLint count, HANDLE *hObjects);
    using PFN_wglDXUnlockObjectsNV = BOOL(WINAPI *)(HANDLE hDevice, GLint count, HANDLE *hObjects);
    using PFN_wglGetExtensionsStringARB = const char *(WINAPI *)(HDC hdc);

    struct Wgl
    {
        bool loaded = false;
        bool ok = false;
        PFN_wglDXOpenDeviceNV open = nullptr;
        PFN_wglDXCloseDeviceNV close = nullptr;
        PFN_wglDXRegisterObjectNV reg = nullptr;
        PFN_wglDXUnregisterObjectNV unreg = nullptr;
        PFN_wglDXLockObjectsNV lock = nullptr;
        PFN_wglDXUnlockObjectsNV unlock = nullptr;
    };
    Wgl g_wgl;

    struct State
    {
        HWND parent = nullptr;
        HWND child = nullptr;
        ComPtr<IDXGIFactory2> factory;
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11DeviceContext> context;
        HANDLE interopDevice = nullptr;
        ComPtr<IDXGISwapChain3> swapChain;
        ComPtr<ID3D11Texture2D> shared;
        HANDLE interopObject = nullptr;
        GLuint glTex = 0;
        int width = 0;
        int height = 0;
        bool tearing = false;
        bool active = false;
        bool locked = false;
        int reason = mokhdr::kReasonOk;
    };
    State g;

    bool logOn()
    {
        static const bool on = [] { const char *e = std::getenv("PS2X_HDR_LOG"); return e && e[0] == '1'; }();
        return on;
    }

    bool loadWgl()
    {
        if (g_wgl.loaded)
            return g_wgl.ok;
        g_wgl.loaded = true;
        const char *noInterop = std::getenv("PS2X_HDR_NOINTEROP");
        if (noInterop && noInterop[0] == '1')
            return false;
        auto getExt = reinterpret_cast<PFN_wglGetExtensionsStringARB>(wglGetProcAddress("wglGetExtensionsStringARB"));
        const char *ext = getExt ? getExt(wglGetCurrentDC()) : nullptr;
        if (!ext || !std::strstr(ext, "WGL_NV_DX_interop"))
        {
            std::fprintf(stderr, "[hdr] the OpenGL driver has no WGL_NV_DX_interop\n");
            return false;
        }
        g_wgl.open = reinterpret_cast<PFN_wglDXOpenDeviceNV>(wglGetProcAddress("wglDXOpenDeviceNV"));
        g_wgl.close = reinterpret_cast<PFN_wglDXCloseDeviceNV>(wglGetProcAddress("wglDXCloseDeviceNV"));
        g_wgl.reg = reinterpret_cast<PFN_wglDXRegisterObjectNV>(wglGetProcAddress("wglDXRegisterObjectNV"));
        g_wgl.unreg = reinterpret_cast<PFN_wglDXUnregisterObjectNV>(wglGetProcAddress("wglDXUnregisterObjectNV"));
        g_wgl.lock = reinterpret_cast<PFN_wglDXLockObjectsNV>(wglGetProcAddress("wglDXLockObjectsNV"));
        g_wgl.unlock = reinterpret_cast<PFN_wglDXUnlockObjectsNV>(wglGetProcAddress("wglDXUnlockObjectsNV"));
        g_wgl.ok = g_wgl.open && g_wgl.close && g_wgl.reg && g_wgl.unreg && g_wgl.lock && g_wgl.unlock;
        return g_wgl.ok;
    }

    UINT glVendorId()
    {
        const char *v = reinterpret_cast<const char *>(glGetString(GL_VENDOR));
        std::string s = v ? v : "";
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (s.find("nvidia") != std::string::npos)
            return 0x10DE;
        if (s.find("amd") != std::string::npos || s.find("ati") != std::string::npos)
            return 0x1002;
        if (s.find("intel") != std::string::npos)
            return 0x8086;
        return 0;
    }

    bool ensureFactory()
    {
        if (g.factory)
        {
            ComPtr<IDXGIFactory1> f1;
            if (SUCCEEDED(g.factory.As(&f1)) && f1->IsCurrent())
                return true;
            g.factory.Reset();
        }
        return SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&g.factory)));
    }

    // Device on the adapter that runs the GL context, opened for GL interop.
    bool ensureDevice()
    {
        if (g.device && g.interopDevice)
            return true;
        if (!loadWgl())
        {
            g.reason = mokhdr::kReasonNoInterop;
            return false;
        }
        if (!ensureFactory())
        {
            g.reason = mokhdr::kReasonNoDxgi;
            return false;
        }
        std::vector<ComPtr<IDXGIAdapter1>> adapters;
        const UINT vendor = glVendorId();
        ComPtr<IDXGIAdapter1> a;
        for (UINT i = 0; g.factory->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i)
        {
            DXGI_ADAPTER_DESC1 d{};
            a->GetDesc1(&d);
            if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
                continue;
            if (d.VendorId == vendor)
                adapters.insert(adapters.begin(), a);
            else
                adapters.push_back(a);
        }
        for (auto &ad : adapters)
        {
            const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
            ComPtr<ID3D11Device> dev;
            ComPtr<ID3D11DeviceContext> ctx;
            if (FAILED(D3D11CreateDevice(ad.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &dev,
                                         nullptr, &ctx)))
                continue;
            HANDLE h = g_wgl.open(dev.Get());
            if (!h)
                continue;
            g.device = dev;
            g.context = ctx;
            g.interopDevice = h;
            DXGI_ADAPTER_DESC1 d{};
            ad->GetDesc1(&d);
            std::fprintf(stderr, "[hdr] presenter device on %ls\n", d.Description);
            return true;
        }
        std::fprintf(stderr, "[hdr] no Direct3D 11 device could be shared with the OpenGL context\n");
        g.reason = mokhdr::kReasonNoInterop;
        return false;
    }

    LRESULT CALLBACK childProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
    {
        switch (msg)
        {
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
        {
            PAINTSTRUCT ps;
            BeginPaint(h, &ps);
            EndPaint(h, &ps);
            return 0;
        }
        default:
            return DefWindowProcW(h, msg, wp, lp);
        }
    }

    bool createChild(int w, int h)
    {
        static bool registered = false;
        const wchar_t *cls = L"MokHdrPresenter";
        if (!registered)
        {
            WNDCLASSW wc{};
            wc.lpfnWndProc = childProc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = cls;
            wc.hCursor = nullptr;
            wc.hbrBackground = nullptr;
            registered = RegisterClassW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
        }
        LONG_PTR style = GetWindowLongPtrW(g.parent, GWL_STYLE);
        SetWindowLongPtrW(g.parent, GWL_STYLE, style | WS_CLIPCHILDREN);
        g.child = CreateWindowExW(WS_EX_NOPARENTNOTIFY, cls, L"", WS_CHILD | WS_VISIBLE | WS_DISABLED | WS_CLIPSIBLINGS, 0, 0, w,
                                  h, g.parent, nullptr, GetModuleHandleW(nullptr), nullptr);
        return g.child != nullptr;
    }

    uint32_t g_targetGeneration = 0; // changes whenever the shared texture is released or made
    void releaseTarget()
    {
        ++g_targetGeneration;
        if (g.interopObject)
        {
            if (g.locked)
                g_wgl.unlock(g.interopDevice, 1, &g.interopObject);
            g.locked = false;
            g_wgl.unreg(g.interopDevice, g.interopObject);
            g.interopObject = nullptr;
        }
        if (g.glTex)
        {
            glDeleteTextures(1, &g.glTex);
            g.glTex = 0;
        }
        g.shared.Reset();
    }

    bool createTarget(int w, int h)
    {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(w);
        td.Height = static_cast<UINT>(h);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        for (int attempt = 0; attempt < 2; ++attempt)
        {
            td.MiscFlags = attempt == 0 ? 0u : static_cast<UINT>(D3D11_RESOURCE_MISC_SHARED);
            g.shared.Reset();
            if (FAILED(g.device->CreateTexture2D(&td, nullptr, &g.shared)))
                continue;
            glGenTextures(1, &g.glTex);
            g.interopObject = g_wgl.reg(g.interopDevice, g.shared.Get(), g.glTex, GL_TEXTURE_2D, kWglAccessWriteDiscardNV);
            if (g.interopObject)
            {
                // A new texture often gets the old one's GL name: callers compare this, not the name.
                ++g_targetGeneration;
                return true;
            }
            glDeleteTextures(1, &g.glTex);
            g.glTex = 0;
        }
        std::fprintf(stderr, "[hdr] could not share a %dx%d texture between Direct3D and OpenGL\n", w, h);
        return false;
    }

    // Windows "SDR content brightness" of the monitor, in nits (0 when unknown).
    float sdrWhiteNits(HMONITOR mon)
    {
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (!GetMonitorInfoW(mon, &mi))
            return 0.0f;
        UINT32 nPaths = 0, nModes = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &nPaths, &nModes) != ERROR_SUCCESS)
            return 0.0f;
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(nPaths);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(nModes);
        if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &nPaths, paths.data(), &nModes, modes.data(), nullptr) != ERROR_SUCCESS)
            return 0.0f;
        for (UINT32 i = 0; i < nPaths; ++i)
        {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
            src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            src.header.size = sizeof(src);
            src.header.adapterId = paths[i].sourceInfo.adapterId;
            src.header.id = paths[i].sourceInfo.id;
            if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS || std::wcscmp(src.viewGdiDeviceName, mi.szDevice) != 0)
                continue;
            DISPLAYCONFIG_SDR_WHITE_LEVEL wl{};
            wl.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
            wl.header.size = sizeof(wl);
            wl.header.adapterId = paths[i].targetInfo.adapterId;
            wl.header.id = paths[i].targetInfo.id;
            if (DisplayConfigGetDeviceInfo(&wl.header) == ERROR_SUCCESS)
                return static_cast<float>(wl.SDRWhiteLevel) / 1000.0f * 80.0f;
        }
        return 0.0f;
    }

    float halfToFloat(uint16_t h)
    {
        const uint32_t s = (h >> 15) & 1u, e = (h >> 10) & 0x1Fu, m = h & 0x3FFu;
        float v;
        if (e == 0)
            v = std::ldexp(static_cast<float>(m), -24);
        else if (e == 31)
            v = m ? NAN : INFINITY;
        else
            v = std::ldexp(static_cast<float>(m | 0x400u), static_cast<int>(e) - 25);
        return s ? -v : v;
    }
}

namespace mokhdr
{
Detect detect(void *parentHwnd)
{
    Detect r;
    if (!parentHwnd || !ensureFactory())
    {
        r.reason = kReasonNoDxgi;
        return r;
    }
    const HMONITOR mon = MonitorFromWindow(static_cast<HWND>(parentHwnd), MONITOR_DEFAULTTONEAREST);
    ComPtr<IDXGIAdapter1> a;
    bool found = false;
    for (UINT i = 0; !found && g.factory->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i)
    {
        ComPtr<IDXGIOutput> o;
        for (UINT j = 0; a->EnumOutputs(j, &o) != DXGI_ERROR_NOT_FOUND; ++j)
        {
            ComPtr<IDXGIOutput6> o6;
            if (FAILED(o.As(&o6)))
                continue;
            DXGI_OUTPUT_DESC1 d{};
            if (FAILED(o6->GetDesc1(&d)) || d.Monitor != mon)
                continue;
            found = true;
            r.windowsHdr = d.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
            r.monitorPeak = d.MaxLuminance;
            break;
        }
    }
    if (!found)
    {
        r.reason = kReasonNoDxgi;
        return r;
    }
    r.monitorPaper = sdrWhiteNits(mon);
    const char *force = std::getenv("PS2X_HDR_FORCE");
    const bool forced = force && force[0] == '1';
    r.reason = (r.windowsHdr || forced) ? kReasonOk : kReasonWindowsHdrOff;
    if (r.reason == kReasonOk && g.reason == kReasonNoInterop)
        r.reason = kReasonNoInterop; // known from an earlier attempt
    if (logOn())
        std::fprintf(stderr, "[hdr] detect: windows hdr %d, peak %.0f nits, sdr white %.0f nits, reason %d\n",
                     r.windowsHdr ? 1 : 0, r.monitorPeak, r.monitorPaper, r.reason);
    return r;
}

bool activate(void *parentHwnd, int width, int height)
{
    if (g.active)
        return true;
    g.parent = static_cast<HWND>(parentHwnd);
    g.reason = kReasonOk;
    if (!ensureDevice())
        return false;
    width = std::max(1, width);
    height = std::max(1, height);
    if (!createChild(width, height))
    {
        g.reason = kReasonPresentFailed;
        return false;
    }
    ComPtr<IDXGIFactory5> f5;
    BOOL allowTearing = FALSE;
    if (SUCCEEDED(g.factory.As(&f5)))
        f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof(allowTearing));
    g.tearing = allowTearing == TRUE;

    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = static_cast<UINT>(width);
    sd.Height = static_cast<UINT>(height);
    sd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 3; // composed by DWM in a child window: with 2 the queue stalls and halves the rate
    sd.Scaling = DXGI_SCALING_NONE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    sd.Flags = g.tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;
    ComPtr<IDXGISwapChain1> sc1;
    HRESULT hr = g.factory->CreateSwapChainForHwnd(g.device.Get(), g.child, &sd, nullptr, nullptr, &sc1);
    if (FAILED(hr) || FAILED(sc1.As(&g.swapChain)))
    {
        std::fprintf(stderr, "[hdr] CreateSwapChainForHwnd failed (0x%08lx)\n", static_cast<unsigned long>(hr));
        deactivate();
        g.reason = kReasonPresentFailed;
        return false;
    }
    g.factory->MakeWindowAssociation(g.child, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
    // At most one queued frame, so flip-model presentation adds no input lag on top of raylib's pacing.
    ComPtr<IDXGIDevice1> dxgiDev;
    if (SUCCEEDED(g.device.As(&dxgiDev)))
        dxgiDev->SetMaximumFrameLatency(1);
    UINT support = 0;
    g.swapChain->CheckColorSpaceSupport(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709, &support);
    hr = (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) ? g.swapChain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709)
                                                                       : E_FAIL;
    if (FAILED(hr))
    {
        std::fprintf(stderr, "[hdr] the swap chain cannot use the scRGB colour space (support 0x%x, 0x%08lx)\n", support,
                     static_cast<unsigned long>(hr));
        deactivate();
        g.reason = kReasonPresentFailed;
        return false;
    }
    if (!createTarget(width, height))
    {
        deactivate();
        g.reason = kReasonNoInterop;
        return false;
    }
    g.width = width;
    g.height = height;
    g.active = true;
    std::fprintf(stderr, "[hdr] on: %dx%d scRGB FP16 swap chain, tearing %s\n", width, height, g.tearing ? "allowed" : "not supported");
    return true;
}

void deactivate()
{
    releaseTarget();
    g.swapChain.Reset();
    if (g.context)
    {
        g.context->ClearState();
        g.context->Flush();
    }
    if (g.child)
    {
        DestroyWindow(g.child);
        g.child = nullptr;
    }
    if (g.active)
        std::fprintf(stderr, "[hdr] off\n");
    g.active = false;
}

bool active() { return g.active; }
int lastReason() { return g.reason; }
int width() { return g.width; }
int height() { return g.height; }

bool resize(int w, int h)
{
    if (!g.active)
        return false;
    w = std::max(1, w);
    h = std::max(1, h);
    if (w == g.width && h == g.height)
        return true;
    releaseTarget();
    g.context->ClearState();
    g.context->Flush();
    const HRESULT hr = g.swapChain->ResizeBuffers(0, static_cast<UINT>(w), static_cast<UINT>(h), DXGI_FORMAT_UNKNOWN,
                                                  g.tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u);
    MoveWindow(g.child, 0, 0, w, h, FALSE);
    if (FAILED(hr) || !createTarget(w, h))
    {
        std::fprintf(stderr, "[hdr] resize to %dx%d failed (0x%08lx)\n", w, h, static_cast<unsigned long>(hr));
        deactivate();
        g.reason = kReasonPresentFailed;
        return false;
    }
    g.width = w;
    g.height = h;
    std::fprintf(stderr, "[hdr] output resized to %dx%d\n", w, h);
    return true;
}

uint32_t targetGeneration() { return g_targetGeneration; }

unsigned lockTarget()
{
    if (!g.active || !g.interopObject)
        return 0;
    if (!g.locked)
        g.locked = g_wgl.lock(g.interopDevice, 1, &g.interopObject) == TRUE;
    return g.locked ? g.glTex : 0u;
}

bool unlockAndPresent(bool vsync, const char *dumpPath)
{
    if (!g.active)
        return false;
    static const bool s_timeLog = [] { const char *e = std::getenv("PS2X_PC_DEBUG"); return e && e[0] == '1'; }();
    static double s_unlockMs = 0.0, s_presentMs = 0.0;
    static uint32_t s_frames = 0u;
    const auto t0 = std::chrono::steady_clock::now();
    if (g.locked)
    {
        g_wgl.unlock(g.interopDevice, 1, &g.interopObject);
        g.locked = false;
    }
    const auto t1 = std::chrono::steady_clock::now();
    ComPtr<ID3D11Texture2D> back;
    if (FAILED(g.swapChain->GetBuffer(0, IID_PPV_ARGS(&back))))
    {
        deactivate();
        g.reason = kReasonPresentFailed;
        return false;
    }
    g.context->CopyResource(back.Get(), g.shared.Get());

    if (dumpPath)
    {
        // <dumpPath>.pfm (float RGB, values in scRGB units: 1.0 = 80 nits) and <dumpPath>.txt.
        D3D11_TEXTURE2D_DESC td{};
        back->GetDesc(&td);
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        td.MiscFlags = 0;
        ComPtr<ID3D11Texture2D> staging;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(g.device->CreateTexture2D(&td, nullptr, &staging)))
        {
            g.context->CopyResource(staging.Get(), back.Get());
            if (SUCCEEDED(g.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m)))
            {
                float mn = 1e30f, mx = 0.0f;
                double sum = 0.0;
                std::FILE *f = std::fopen((std::string(dumpPath) + ".pfm").c_str(), "wb");
                if (f)
                    std::fprintf(f, "PF\n%u %u\n-1.0\n", td.Width, td.Height);
                std::vector<float> row(td.Width * 3u);
                for (int y = static_cast<int>(td.Height) - 1; y >= 0; --y)
                {
                    const uint16_t *src = reinterpret_cast<const uint16_t *>(static_cast<const uint8_t *>(m.pData) + y * m.RowPitch);
                    for (UINT x = 0; x < td.Width; ++x)
                        for (int c = 0; c < 3; ++c)
                        {
                            const float v = halfToFloat(src[x * 4 + c]);
                            row[x * 3 + c] = v;
                            mn = std::min(mn, v);
                            mx = std::max(mx, v);
                            sum += v;
                        }
                    if (f)
                        std::fwrite(row.data(), sizeof(float), row.size(), f);
                }
                if (f)
                    std::fclose(f);
                g.context->Unmap(staging.Get(), 0);
                DXGI_COLOR_SPACE_TYPE outCs = DXGI_COLOR_SPACE_RESERVED;
                float outPeak = 0.0f;
                ComPtr<IDXGIOutput> out;
                ComPtr<IDXGIOutput6> out6;
                DXGI_OUTPUT_DESC1 od{};
                if (SUCCEEDED(g.swapChain->GetContainingOutput(&out)) && SUCCEEDED(out.As(&out6)) && SUCCEEDED(out6->GetDesc1(&od)))
                {
                    outCs = od.ColorSpace;
                    outPeak = od.MaxLuminance;
                }
                if (std::FILE *t = std::fopen((std::string(dumpPath) + ".txt").c_str(), "w"))
                {
                    std::fprintf(t,
                                 "swap chain %ux%u R16G16B16A16_FLOAT colour space G10_NONE_P709 (scRGB)\n"
                                 "output colour space %d (12 = HDR10 / Windows HDR on, 0 = SDR), max luminance %.0f nits\n"
                                 "values (scRGB, 1.0 = 80 nits): min %.4f max %.4f mean %.4f -> max %.0f nits\n",
                                 td.Width, td.Height, static_cast<int>(outCs), outPeak, mn, mx,
                                 sum / (static_cast<double>(td.Width) * td.Height * 3.0), mx * 80.0f);
                    std::fclose(t);
                }
            }
        }
    }

    // The HDR swap chain sits in a child window that Windows composes with the game window, so it cannot
    // tear; waiting for vblank in Present there lands on every second refresh (30 fps on a 60 Hz screen).
    // Presenting at once and letting the frame limiter pace the loop keeps the full refresh rate.
    static const bool s_syncInterval = [] { const char *e = std::getenv("PS2X_HDR_PRESENT_VSYNC"); return e && e[0] == '1'; }();
    // With vsync on, sync interval 0 without the tearing flag: the flip still lands on a vblank (no tear),
    // a newer frame replaces a queued one, and Present returns at once.
    const bool waitVblank = vsync && s_syncInterval;
    const UINT flags = (!vsync && g.tearing) ? DXGI_PRESENT_ALLOW_TEARING : 0u;
    const HRESULT hr = g.swapChain->Present(waitVblank ? 1u : 0u, flags);
    if (s_timeLog)
    {
        const auto t2 = std::chrono::steady_clock::now();
        s_unlockMs += std::chrono::duration<double, std::milli>(t1 - t0).count();
        s_presentMs += std::chrono::duration<double, std::milli>(t2 - t1).count();
        if (++s_frames >= 300u)
        {
            std::fprintf(stderr, "[hdr] ms per frame: unlock (GL finishes) %.2f, copy+present %.2f (vsync %d)\n", s_unlockMs / s_frames,
                         s_presentMs / s_frames, vsync ? 1 : 0);
            s_unlockMs = s_presentMs = 0.0;
            s_frames = 0u;
        }
    }
    static HRESULT s_lastHr = S_OK;
    if (hr != s_lastHr)
    {
        // e.g. DXGI_STATUS_OCCLUDED (0x087a0001): the HDR window is not on screen.
        std::fprintf(stderr, "[hdr] present result 0x%08lx\n", static_cast<unsigned long>(hr));
        s_lastHr = hr;
    }
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
    {
        std::fprintf(stderr, "[hdr] device lost (0x%08lx), back to SDR\n", static_cast<unsigned long>(hr));
        deactivate();
        g.device.Reset();
        g.context.Reset();
        g.interopDevice = nullptr;
        g.reason = kReasonPresentFailed;
        return false;
    }
    return true;
}
}

#else

namespace mokhdr
{
Detect detect(void *) { return Detect{}; }
bool activate(void *, int, int) { return false; }
void deactivate() {}
bool active() { return false; }
int lastReason() { return kReasonNoDxgi; }
int width() { return 0; }
int height() { return 0; }
bool resize(int, int) { return false; }
unsigned lockTarget() { return 0; }
uint32_t targetGeneration() { return 0; }
bool unlockAndPresent(bool, const char *) { return false; }
}

#include "runtime/mok_presets.h"
mokpreset::Pc mokpreset::queryPc(int) { return {}; }

#endif
