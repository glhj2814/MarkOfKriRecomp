#pragma once

#include <cstdint>

// HDR presentation (see mok_hdr.cpp). Window thread only, with the GL context current.

namespace mokhdr
{
    enum Reason
    {
        kReasonOk = 0,
        kReasonWindowsHdrOff = 1,  // the monitor is not in HDR mode in Windows
        kReasonNoInterop = 2,      // the GL driver cannot share textures with Direct3D 11
        kReasonNoDxgi = 3,         // no DXGI 1.6 output found for the window
        kReasonPresentFailed = 4,  // swap chain creation or presentation failed
    };

    struct Detect
    {
        int reason = kReasonNoDxgi;
        bool windowsHdr = false;
        float monitorPeak = 0.0f;   // nits, from the monitor's EDID via DXGI (0 = unknown)
        float monitorPaper = 0.0f;  // Windows "SDR content brightness" in nits (0 = unknown)
    };

    Detect detect(void *parentHwnd);
    bool activate(void *parentHwnd, int width, int height);
    void deactivate();
    bool active();
    int lastReason();
    int width();
    int height();
    bool resize(int width, int height);
    // Locks the shared texture for GL and returns its GL name (0 on failure).
    unsigned lockTarget();
    // Changes every time the shared texture is released or recreated (resize, HDR off/on). Its GL
    // name can stay the same, so anything attached to it (a framebuffer) must be rebuilt on a change.
    uint32_t targetGeneration();
    // Unlocks, copies to the swap chain and presents. dumpPath: also write <dumpPath>.pfm/.txt.
    bool unlockAndPresent(bool vsync, const char *dumpPath);
}
