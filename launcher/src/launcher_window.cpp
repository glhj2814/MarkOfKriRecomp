// The launcher's window and the look of its pages. See launcher_window.h.
#include "launcher_window.h"
#include "launcher_core.h"

#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"
#include "imgui_internal.h"

#include <algorithm>
#include <cstdio>
#include <fstream>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace mokl
{
namespace
{
ID3D11RenderTargetView *g_rtv = nullptr;
UINT g_resizeW = 0, g_resizeH = 0;
bool g_dpiChanged = false;
} // namespace
ID3D11Device *g_device = nullptr;
ID3D11DeviceContext *g_context = nullptr;
IDXGISwapChain *g_swapChain = nullptr;
bool g_occluded = false;
float g_dpiScale = 1.0f;
bool g_anySize = false; // hidden test windows may be larger than the screen

namespace
{
void createRenderTarget()
{
    ID3D11Texture2D *back = nullptr;
    g_swapChain->GetBuffer(0, IID_PPV_ARGS(&back));
    if (back)
    {
        g_device->CreateRenderTargetView(back, nullptr, &g_rtv);
        back->Release();
    }
}
void cleanupRenderTarget()
{
    if (g_rtv)
    {
        g_rtv->Release();
        g_rtv = nullptr;
    }
}
} // namespace

bool createDevice(HWND hwnd)
{
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
    D3D_FEATURE_LEVEL got;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2, D3D11_SDK_VERSION,
                                               &sd, &g_swapChain, &g_device, &got, &g_context);
    if (FAILED(hr)) // no usable GPU driver: software rendering still shows the launcher
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &sd,
                                           &g_swapChain, &g_device, &got, &g_context);
    if (FAILED(hr))
        return false;
    IDXGIFactory *f = nullptr;
    if (SUCCEEDED(g_swapChain->GetParent(IID_PPV_ARGS(&f))))
    {
        f->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
        f->Release();
    }
    createRenderTarget();
    return true;
}
void cleanupDevice()
{
    cleanupRenderTarget();
    if (g_swapChain)
        g_swapChain->Release();
    if (g_context)
        g_context->Release();
    if (g_device)
        g_device->Release();
    g_swapChain = nullptr;
    g_context = nullptr;
    g_device = nullptr;
}

// Sees keyboard messages before Dear ImGui does; true = swallowed (press-to-bind).
bool (*g_keyFilter)(HWND, UINT, WPARAM, LPARAM) = nullptr;

LRESULT WINAPI wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_SETCURSOR && LOWORD(lp) == HTCLIENT && ui::pointer())
    {
        SetCursor(ui::pointer());
        return TRUE;
    }
    if (g_keyFilter && g_keyFilter(hwnd, msg, wp, lp))
        return 0;
    if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp))
        return true;
    switch (msg)
    {
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED)
        {
            g_resizeW = LOWORD(lp);
            g_resizeH = HIWORD(lp);
        }
        return 0;
    case WM_GETMINMAXINFO:
    {
        auto *mm = reinterpret_cast<MINMAXINFO *>(lp);
        MONITORINFO screen = {};
        screen.cbSize = sizeof(screen);
        GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &screen);
        // Never larger than the screen: at 200 % a small one has less room than that.
        mm->ptMinTrackSize.x = std::min(static_cast<LONG>(640 * g_dpiScale), screen.rcWork.right - screen.rcWork.left);
        mm->ptMinTrackSize.y = std::min(static_cast<LONG>(560 * g_dpiScale), screen.rcWork.bottom - screen.rcWork.top);
        if (g_anySize)
            mm->ptMaxTrackSize.x = mm->ptMaxTrackSize.y = 8192;
        return 0;
    }
    case WM_DPICHANGED:
    {
        g_dpiScale = HIWORD(wp) / 96.0f;
        g_dpiChanged = true;
        const RECT *r = reinterpret_cast<const RECT *>(lp);
        SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_SYSCOMMAND:
        if ((wp & 0xfff0) == SC_KEYMENU) // no ALT menu
            return 0;
        break;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Saves the current back buffer as a 32-bit BMP (used by --snapshot to check the look headlessly).
bool saveBackBuffer(const fs::path &file)
{
    ID3D11Texture2D *back = nullptr;
    g_swapChain->GetBuffer(0, IID_PPV_ARGS(&back));
    if (!back)
        return false;
    D3D11_TEXTURE2D_DESC d;
    back->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    ID3D11Texture2D *staging = nullptr;
    bool ok = false;
    if (SUCCEEDED(g_device->CreateTexture2D(&d, nullptr, &staging)))
    {
        g_context->CopyResource(staging, back);
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(g_context->Map(staging, 0, D3D11_MAP_READ, 0, &m)))
        {
            std::ofstream o(file, std::ios::binary | std::ios::trunc);
            BITMAPFILEHEADER fh = {};
            BITMAPINFOHEADER ih = {};
            ih.biSize = sizeof(ih);
            ih.biWidth = static_cast<LONG>(d.Width);
            ih.biHeight = -static_cast<LONG>(d.Height); // top-down
            ih.biPlanes = 1;
            ih.biBitCount = 32;
            fh.bfType = 0x4d42;
            fh.bfOffBits = sizeof(fh) + sizeof(ih);
            fh.bfSize = fh.bfOffBits + d.Width * d.Height * 4;
            o.write(reinterpret_cast<const char *>(&fh), sizeof(fh));
            o.write(reinterpret_cast<const char *>(&ih), sizeof(ih));
            std::vector<unsigned char> row(d.Width * 4);
            for (UINT y = 0; y < d.Height; ++y)
            {
                const unsigned char *src = static_cast<const unsigned char *>(m.pData) + y * m.RowPitch;
                for (UINT x = 0; x < d.Width; ++x) // RGBA -> BGRA
                {
                    row[x * 4 + 0] = src[x * 4 + 2];
                    row[x * 4 + 1] = src[x * 4 + 1];
                    row[x * 4 + 2] = src[x * 4 + 0];
                    row[x * 4 + 3] = 255;
                }
                o.write(reinterpret_cast<const char *>(row.data()), static_cast<std::streamsize>(row.size()));
            }
            ok = static_cast<bool>(o);
            g_context->Unmap(staging, 0);
        }
        staging->Release();
    }
    back->Release();
    return ok;
}

void followWindow()
{
    if (g_resizeW != 0 && g_resizeH != 0)
    {
        cleanupRenderTarget();
        g_swapChain->ResizeBuffers(0, g_resizeW, g_resizeH, DXGI_FORMAT_UNKNOWN, 0);
        g_resizeW = g_resizeH = 0;
        createRenderTarget();
    }
    if (g_dpiChanged)
    {
        g_dpiChanged = false;
        applyStyle(g_dpiScale);
    }
}

void drawFrame()
{
    ImGui::Render();
    const float clear[4] = {0.17f, 0.17f, 0.24f, 1.0f};
    g_context->OMSetRenderTargets(1, &g_rtv, nullptr);
    g_context->ClearRenderTargetView(g_rtv, clear);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
}

// ---------------------------------------------------------------------------------------------
// Look
// ---------------------------------------------------------------------------------------------
namespace
{
const ImVec4 kLogo(0.36f, 0.76f, 0.93f, 1.0f);
const ImVec4 kLogoDark(0.04f, 0.09f, 0.30f, 1.0f);
const ImVec4 kMist(0.17f, 0.17f, 0.24f, 1.0f);
ID3D11ShaderResourceView *g_logo = nullptr;
ImVec2 g_logoSize;
} // namespace
ImFont *g_gameFont = nullptr;

void applyStyle(float scale)
{
    ImGuiStyle s;
    ImGui::StyleColorsDark(&s);
    s.WindowRounding = 0.0f;
    s.FrameRounding = 2.0f;
    s.PopupRounding = 2.0f;
    s.GrabRounding = 2.0f;
    s.WindowPadding = ImVec2(44, 20); // the border is drawn in it
    s.FramePadding = ImVec2(12, 5);
    s.ItemSpacing = ImVec2(12, 8);
    s.ItemInnerSpacing = ImVec2(8, 6);
    s.WindowBorderSize = 0.0f;
    s.PopupBorderSize = 1.0f; s.FrameBorderSize = 1.0f;
    s.SeparatorTextBorderSize = 2.0f;
    s.SeparatorTextPadding = ImVec2(0, 4);
    ImVec4 *c = s.Colors;
    c[ImGuiCol_WindowBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_PopupBg] = ImVec4(0.13f, 0.13f, 0.20f, 0.98f);
    c[ImGuiCol_ChildBg] = ImVec4(0.05f, 0.05f, 0.10f, 0.35f);
    c[ImGuiCol_Text] = kPale;
    c[ImGuiCol_TextDisabled] = ImVec4(0.47f, 0.48f, 0.60f, 1.00f);
    c[ImGuiCol_FrameBg] = ImVec4(0.11f, 0.12f, 0.20f, 1.00f);
    c[ImGuiCol_FrameBgHovered] = ImVec4(0.14f, 0.27f, 0.50f, 1.00f);
    c[ImGuiCol_FrameBgActive] = ImVec4(0.15f, 0.35f, 0.62f, 1.00f);
    c[ImGuiCol_Button] = ImVec4(0.24f, 0.25f, 0.36f, 1.00f);
    c[ImGuiCol_ButtonHovered] = ImVec4(0.13f, 0.34f, 0.64f, 1.00f);
    c[ImGuiCol_ButtonActive] = ImVec4(0.15f, 0.45f, 0.76f, 1.00f);
    c[ImGuiCol_Header] = ImVec4(0.11f, 0.29f, 0.60f, 1.00f);
    c[ImGuiCol_HeaderHovered] = ImVec4(0.14f, 0.37f, 0.68f, 1.00f);
    c[ImGuiCol_HeaderActive] = ImVec4(0.16f, 0.47f, 0.78f, 1.00f);
    c[ImGuiCol_Tab] = c[ImGuiCol_Button];
    c[ImGuiCol_TabHovered] = c[ImGuiCol_ButtonHovered];
    c[ImGuiCol_TabSelected] = c[ImGuiCol_Header];
    c[ImGuiCol_TabSelectedOverline] = kAccent;
    c[ImGuiCol_CheckMark] = kAccent;
    c[ImGuiCol_Separator] = ImVec4(0.24f, 0.42f, 0.64f, 1.00f);
    c[ImGuiCol_PlotHistogram] = ImVec4(0.15f, 0.45f, 0.76f, 1.00f);
    c[ImGuiCol_NavCursor] = kAccent;
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0.01f, 0.01f, 0.04f, 0.65f);
    c[ImGuiCol_Border] = ImVec4(0.30f, 0.42f, 0.62f, 0.75f);
    c[ImGuiCol_TitleBg] = ImVec4(0.08f, 0.16f, 0.38f, 1.00f);
    c[ImGuiCol_TitleBgActive] = ImVec4(0.10f, 0.26f, 0.56f, 1.00f);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0.05f, 0.05f, 0.10f, 0.40f);
    c[ImGuiCol_ScrollbarGrab] = ImVec4(0.20f, 0.36f, 0.58f, 1.00f);
    c[ImGuiCol_ScrollbarGrabHovered] = kAccent;
    c[ImGuiCol_ScrollbarGrabActive] = kAccent;
    c[ImGuiCol_TableHeaderBg] = ImVec4(0.13f, 0.20f, 0.36f, 1.00f);
    c[ImGuiCol_TableRowBgAlt] = ImVec4(0.40f, 0.44f, 0.65f, 0.08f);
    c[ImGuiCol_TableBorderStrong] = ImVec4(0.24f, 0.28f, 0.42f, 1.00f);
    c[ImGuiCol_TableBorderLight] = ImVec4(0.19f, 0.21f, 0.32f, 1.00f);
    c[ImGuiCol_TextSelectedBg] = ImVec4(0.13f, 0.34f, 0.64f, 1.00f);
    s.ScaleAllSizes(scale);
    s.FontSizeBase = 18.0f;
    s.FontScaleDpi = scale;
    ui::style(s, scale);
    ImGui::GetStyle() = s;
}

void loadFonts(bool more)
{
    ImGuiIO &io = ImGui::GetIO();
    wchar_t win[MAX_PATH] = {};
    GetWindowsDirectoryW(win, MAX_PATH);
    const fs::path fonts = fs::path(win) / "Fonts";
    // Shojumaru (assets/Shojumaru-OFL.txt), a free font close to the lettering of the game, is built into the exe.
    ImFont *f = nullptr;
    if (const HRSRC found = FindResourceW(nullptr, MAKEINTRESOURCEW(101), MAKEINTRESOURCEW(10))) // 10: RT_RCDATA
        if (const HGLOBAL loaded = LoadResource(nullptr, found))
        {
            ImFontConfig own;
            own.FontDataOwnedByAtlas = false;
            own.SizePixels = 0.0f;
            own.MergeMode = more;
            f = io.Fonts->AddFontFromMemoryTTF(LockResource(loaded), static_cast<int>(SizeofResource(nullptr, found)), 0.0f, &own);
        }
    // Windows' font for the characters it lacks, such as those of other alphabets in a path.
    ImFontConfig rest;
    rest.MergeMode = more || f != nullptr;
    for (const wchar_t *name : {L"segoeui.ttf", L"arial.ttf"})
    {
        const fs::path p = fonts / name;
        if (fs::exists(p) && io.Fonts->AddFontFromFileTTF(toUtf8(p).c_str(), 0.0f, &rest) != nullptr)
            return;
    }
    if (!f && !more)
        io.Fonts->AddFontDefault();
}

bool showGameLook(GameLook &look)
{
    if (g_logo)
        return false;
    g_logo = ui::makeTexture(g_device, look.logo, look.logoW, look.logoH);
    g_logoSize = ImVec2(static_cast<float>(look.logoW), static_cast<float>(look.logoH));
    if (!g_gameFont) // it is still there after newDevice()
    {
        static std::vector<unsigned char> kept; // the font atlas reads from it as long as the launcher runs
        kept = std::move(look.font);
        ImGuiIO &io = ImGui::GetIO();
        ImFontConfig own;
        own.FontDataOwnedByAtlas = false;
        ImFont *const plain = io.Fonts->Fonts.empty() ? nullptr : io.Fonts->Fonts[0];
        g_gameFont = io.Fonts->AddFontFromMemoryTTF(kept.data(), static_cast<int>(kept.size()), 0.0f, &own);
        if (g_gameFont)
            loadFonts(true); // for the characters it lacks
        io.FontDefault = g_gameFont ? g_gameFont : plain;
    }
    if (g_gameFont && g_logo && look.native)
    {
        ui::start(g_device, g_context, std::move(look.art));
        applyStyle(g_dpiScale);
    }
    return true;
}

bool newDevice(HWND hwnd)
{
    ui::stop();
    if (g_logo)
        g_logo->Release();
    g_logo = nullptr;
    // Both, because the drawing side takes the window of the other one with it. They are gone already if this failed before.
    if (ImGui::GetIO().BackendRendererUserData)
        ImGui_ImplDX11_Shutdown();
    if (ImGui::GetIO().BackendPlatformUserData)
        ImGui_ImplWin32_Shutdown();
    if (g_context) // Direct3D frees what the window holds only then, and a window has one swap chain at a time
    {
        g_context->ClearState();
        g_context->Flush();
    }
    cleanupDevice();
    if (!createDevice(hwnd))
    {
        cleanupDevice();
        return false;
    }
    if (!ImGui_ImplWin32_Init(hwnd) || !ImGui_ImplDX11_Init(g_device, g_context))
        return false;
    applyStyle(g_dpiScale);
    return true;
}

// A heading, in the game's letters when they are there.
void headingText(const char *text)
{
    ImGui::PushFont(g_gameFont, 0.0f);
    ui::heading(text);
    ImGui::PopFont();
}

namespace
{
// Letters with an edge, as the game's logo has.
void outlinedText(const char *text, const ImVec4 &fill, const ImVec4 &edge)
{
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float e = std::max(1.0f, ImGui::GetFontSize() * 0.045f);
    ImDrawList *d = ImGui::GetWindowDrawList();
    for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x)
            if (x != 0 || y != 0)
                d->AddText(ImVec2(at.x + x * e, at.y + y * e), ImGui::GetColorU32(edge), text);
    ImGui::TextColored(fill, "%s", text);
}
} // namespace

// Slate blue mist like that behind the title menu, with a band of teeth in the logo's blues down the left side. Drawn
// here; none of it is the game's artwork.
void drawBackground(const ImVec2 &at, const ImVec2 &size, float em)
{
    if (ui::on())
    {
        ui::background(at, size, em);
        return;
    }
    ImDrawList *d = ImGui::GetWindowDrawList();
    const ImVec2 to(at.x + size.x, at.y + size.y);
    const auto colour = [](float r, float g, float b, float a) { return ImGui::GetColorU32(ImVec4(r, g, b, a)); };
    d->AddRectFilled(at, to, ImGui::GetColorU32(kMist));
    // Soft bands of lighter and darker mist.
    struct Band { float y, h, r, g, b, a; };
    static const Band kBands[] = {{0.00f, 0.30f, 0.36f, 0.37f, 0.52f, 0.55f}, {0.24f, 0.26f, 0.05f, 0.05f, 0.09f, 0.45f},
                                  {0.46f, 0.30f, 0.30f, 0.32f, 0.47f, 0.50f}, {0.74f, 0.30f, 0.04f, 0.04f, 0.08f, 0.55f}};
    for (const Band &m : kBands)
    {
        const float top = at.y + size.y * m.y, middle = top + size.y * m.h * 0.5f, bottom = std::min(top + size.y * m.h, to.y);
        const ImU32 full = colour(m.r, m.g, m.b, m.a), half = colour(m.r, m.g, m.b, m.a * 0.35f), none = colour(m.r, m.g, m.b, 0.0f);
        d->AddRectFilledMultiColor(ImVec2(at.x, top), ImVec2(to.x, middle), none, none, half, full);
        d->AddRectFilledMultiColor(ImVec2(at.x, middle), ImVec2(to.x, bottom), full, half, none, none);
    }
    const float band = em * 0.55f, tooth = em * 1.3f;
    const auto blue = [&](float y) { // cyan at the top, deep blue at the bottom
        const float t = std::clamp((y - at.y) / std::max(size.y, 1.0f), 0.0f, 1.0f);
        return colour(0.20f - 0.12f * t, 0.58f - 0.40f * t, 0.80f - 0.28f * t, 1.0f);
    };
    for (float y = at.y; y < to.y; y += tooth)
    {
        d->AddRectFilledMultiColor(ImVec2(at.x, y), ImVec2(at.x + band, y + tooth), blue(y), blue(y), blue(y + tooth), blue(y + tooth));
        d->AddTriangleFilled(ImVec2(at.x + band, y), ImVec2(at.x + band + em * 0.65f, y + tooth * 0.5f), ImVec2(at.x + band, y + tooth), blue(y + tooth * 0.5f));
    }
}

void drawTitle(const char *what)
{
    const float em = ImGui::GetFontSize();
    if (g_logo && ui::on()) // large and in the middle, as on the title screen
    {
        const float high = std::clamp(ImGui::GetMainViewport()->WorkSize.y * 0.15f, em * 3.4f, em * 9.0f), wide = high * g_logoSize.x / g_logoSize.y;
        const float left = (ImGui::GetMainViewport()->WorkSize.x - wide) * 0.5f, top = ImGui::GetCursorPosY();
        ImGui::SetCursorPosX(left);
        ImGui::Image(static_cast<ImTextureID>(reinterpret_cast<intptr_t>(g_logo)), ImVec2(wide, high));
        float under = ImGui::GetCursorPosY();
        ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 0.8f);
        // in the free place under the logo's middle
        const float whatW = ImGui::CalcTextSize(what).x;
        const bool fits = whatW < wide * 0.53f; // else below the logo
        if (!fits)
            under += ImGui::GetFontSize();
        ImGui::SetCursorPos(ImVec2(left + (wide - whatW) * 0.5f, top + high - (fits ? ImGui::GetFontSize() : 0.0f)));
        ImGui::TextColored(kDim, "%s", what);
        ImGui::PopFont();
        ImGui::SetCursorPosY(under);
    }
    else if (g_logo)
    {
        const float high = em * 4.2f;
        ImGui::Image(static_cast<ImTextureID>(reinterpret_cast<intptr_t>(g_logo)), ImVec2(high * g_logoSize.x / g_logoSize.y, high));
        ImGui::SameLine();
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + em * 2.4f);
    }
    else
    {
        ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 2.1f);
        outlinedText("MARK OF KRI", kLogo, kLogoDark);
        ImGui::PopFont();
        ImGui::SameLine();
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + em * 0.9f);
    }
    if (!ui::on())
        ImGui::TextColored(kDim, "%s", what);
}

// One of them every six frames, held for three.
void pressKeys(const std::vector<std::string> &keys, int frame)
{
    static const std::pair<const char *, ImGuiKey> kNames[] = {
        {"up", ImGuiKey_UpArrow}, {"down", ImGuiKey_DownArrow}, {"left", ImGuiKey_LeftArrow}, {"right", ImGuiKey_RightArrow}, {"enter", ImGuiKey_Enter}, {"esc", ImGuiKey_Escape},
        {"pad-up", ImGuiKey_GamepadDpadUp}, {"pad-down", ImGuiKey_GamepadDpadDown}, {"pad-left", ImGuiKey_GamepadDpadLeft}, {"pad-right", ImGuiKey_GamepadDpadRight},
        {"pad-a", ImGuiKey_GamepadFaceDown}, {"pad-b", ImGuiKey_GamepadFaceRight}, {"pad-lb", ImGuiKey_GamepadL1}, {"pad-rb", ImGuiKey_GamepadR1}};
    ImGuiIO &io = ImGui::GetIO();
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    const size_t which = static_cast<size_t>(std::max(0, frame - 6) / 6);
    if (frame < 6 || which >= keys.size() || frame % 6 > 3 || frame % 6 == 1 || frame % 6 == 2)
        return;
    const bool down = frame % 6 == 0;
    const std::string &k = keys[which];
    int x = 0, y = 0;
    if (std::sscanf(k.c_str(), "mouse:%d,%d", &x, &y) == 2)
        io.AddMousePosEvent(static_cast<float>(x), static_cast<float>(y));
    else if (k == "click")
        io.AddMouseButtonEvent(0, down);
    for (const auto &[name, key] : kNames)
        if (k == name)
            io.AddKeyEvent(key, down);
}
} // namespace mokl
