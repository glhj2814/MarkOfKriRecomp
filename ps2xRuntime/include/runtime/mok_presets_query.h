#pragma once

// mokpreset::queryPc for Windows. Include it in exactly one file of a program, one without raylib: mok_hdr.cpp in the game,
// launcher_sys.cpp in the launcher. It only lists adapters and monitors; no graphics device is made.

#include "mok_presets.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi.h>

#include <string>
#include <thread>
#include <vector>

mokpreset::Pc mokpreset::queryPc(int monitor)
{
    Pc pc;
    pc.threads = std::thread::hardware_concurrency();
    // The card: the most memory of its own, as the renderers choose theirs.
    IDXGIFactory1 *factory = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory))))
    {
        IDXGIAdapter1 *adapter = nullptr;
        for (UINT i = 0; SUCCEEDED(factory->EnumAdapters1(i, &adapter)); ++i)
        {
            DXGI_ADAPTER_DESC1 d = {};
            if (SUCCEEDED(adapter->GetDesc1(&d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && (pc.card.empty() || d.DedicatedVideoMemory > pc.memory))
            {
                pc.card.clear();
                for (const wchar_t *c = d.Description; *c; ++c)
                    pc.card += *c < 128 ? static_cast<char>(*c) : '?';
                pc.memory = d.DedicatedVideoMemory;
            }
            adapter->Release();
        }
        factory->Release();
    }
    // The monitor: numbered as the game's window library does it, the main one first; a number too high is the last one.
    std::vector<std::wstring> names;
    DISPLAY_DEVICEW d = {};
    d.cb = sizeof(d);
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &d, 0); ++i)
        if (d.StateFlags & DISPLAY_DEVICE_ACTIVE)
            names.insert(d.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE ? names.begin() : names.end(), d.DeviceName);
    DEVMODEW mode = {};
    mode.dmSize = sizeof(mode);
    if (!names.empty() &&
        EnumDisplaySettingsW(names[static_cast<size_t>(std::clamp(monitor, 0, static_cast<int>(names.size()) - 1))].c_str(), ENUM_CURRENT_SETTINGS, &mode))
    {
        pc.width = mode.dmPelsWidth;
        pc.height = mode.dmPelsHeight;
        pc.hz = mode.dmDisplayFrequency > 1 ? mode.dmDisplayFrequency : 0; // 0 and 1: "the hardware's default"
    }
    return pc;
}
