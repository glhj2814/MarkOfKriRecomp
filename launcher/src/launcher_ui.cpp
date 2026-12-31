// Mark of Kri launcher: controls that look like the game's own menus. See launcher_ui.h.
#include "launcher_ui.h"

#include "imgui_internal.h"

#include <mmsystem.h>

#include <algorithm>
#include <cmath>

namespace mokl::ui
{
namespace
{
constexpr Ink kMistInk = {{0.38f, 0.74f, 0.92f, 1.0f}, {0.47f, 0.86f, 0.66f, 1.0f}, {1.0f, 0.52f, 0.50f, 1.0f}, {0.65f, 0.66f, 0.78f, 1.0f}, {0.90f, 0.90f, 0.98f, 1.0f}};
constexpr Ink kArtInk = {{0.52f, 0.83f, 0.98f, 1.0f}, {0.52f, 0.90f, 0.70f, 1.0f}, {1.0f, 0.62f, 0.58f, 1.0f}, {0.74f, 0.75f, 0.85f, 1.0f}, {0.93f, 0.93f, 1.0f, 1.0f}};
constexpr Ink kScrollInk = {{0.50f, 0.07f, 0.02f, 1.0f}, {0.08f, 0.27f, 0.06f, 1.0f}, {0.60f, 0.03f, 0.02f, 1.0f}, {0.30f, 0.15f, 0.07f, 1.0f}, {0.17f, 0.05f, 0.02f, 1.0f}};
const ImVec4 kBright(1.0f, 1.0f, 1.0f, 1.0f), kGold(1.0f, 0.80f, 0.16f, 1.0f), kNone(0, 0, 0, 0);

using View = ID3D11ShaderResourceView *;
struct Glow
{
    ImRect at;
    float now = 0.0f, wanted = 0.0f;
};

bool g_on = false, g_wantSounds = false, g_settling = false;
ID3D11DeviceContext *g_context = nullptr;
GameArt g_art;
View g_mist = nullptr, g_sign = nullptr, g_light = nullptr, g_bar = nullptr, g_tick = nullptr, g_buttons[4] = {}, g_scroll[4] = {};
HCURSOR g_pointer = nullptr;
std::vector<Glow> g_glows;
ImGuiID g_lastFocus = 0;
int g_onScroll = 0;

ImTextureID id(View v) { return static_cast<ImTextureID>(reinterpret_cast<intptr_t>(v)); }
ImU32 shade(const ImVec4 &c) { return ImGui::GetColorU32(c); } // with the alpha of what is greyed

void play(const std::vector<unsigned char> &wav)
{
    static const bool muted = GetEnvironmentVariableW(L"MOK_MUTE", nullptr, 0) != 0; // silent test runs
    if (g_wantSounds && !muted && !wav.empty())
        PlaySoundW(reinterpret_cast<const wchar_t *>(wav.data()), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
}
bool chosen(bool pressed)
{
    if (pressed)
        play(g_art.choose);
    return pressed;
}

// Light in the mist behind a word. The game makes its mist brighter there; this lies between the mist and the word.
void glow(const ImRect &at, float strength = 1.0f)
{
    if (g_onScroll)
        return;
    for (Glow &g : g_glows)
        if (std::abs(g.at.Min.x - at.Min.x) < 2.0f && std::abs(g.at.Min.y - at.Min.y) < 2.0f)
        {
            g.at = at, g.wanted = strength;
            return;
        }
    if (g_glows.size() < 16)
        g_glows.push_back({at, 0.0f, strength});
}

// A word with a dark edge, as all letters of the game have. On the scroll the chosen one is gold.
void drawWord(ImVec2 at, const char *text, const char *end, bool bright)
{
    ImDrawList *d = ImGui::GetWindowDrawList();
    const float e = std::max(1.0f, ImGui::GetFontSize() * 0.055f);
    at = ImVec2(std::floor(at.x), std::floor(at.y));
    if (g_onScroll && bright)
        for (const ImVec2 o : {ImVec2(-e, 0), ImVec2(e, 0), ImVec2(0, -e), ImVec2(0, e), ImVec2(-e, -e), ImVec2(e, e), ImVec2(e, -e), ImVec2(-e, e)})
            d->AddText(ImVec2(at.x + o.x, at.y + o.y), shade(ImVec4(0.20f, 0.04f, 0.0f, 1.0f)), text, end);
    else if (!g_onScroll)
        d->AddText(ImVec2(at.x + e, at.y + e), shade(ImVec4(0.0f, 0.0f, 0.03f, 0.55f)), text, end);
    d->AddText(at, shade(g_onScroll ? (bright ? kGold : ink.pale) : bright ? kBright : ink.dim), text, end);
}
void drawWordIn(const ImRect &r, const char *text, bool bright)
{
    const char *end = ImGui::FindRenderedTextEnd(text);
    const ImVec2 size = ImGui::CalcTextSize(text, end);
    drawWord(ImVec2(std::max(r.Min.x, r.Min.x + (r.GetWidth() - size.x) * 0.5f), r.Min.y + (r.GetHeight() - size.y) * 0.5f), text, end, bright);
}
ImRect lastItem() { return ImRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax()); }

void drawScroll(const ImRect &r)
{
    ImDrawList *d = ImGui::GetWindowDrawList();
    d->PushClipRectFullScreen();
    for (size_t i = 0; i < g_art.paper.size();)
    {
        size_t to = i;
        while (to < g_art.paper.size() && g_art.paper[to].part == g_art.paper[i].part)
            ++to;
        d->PushTexture(id(g_scroll[g_art.paper[i].part]));
        d->PrimReserve(static_cast<int>(to - i) * 3, static_cast<int>(to - i) * 3);
        for (; i < to; ++i)
            for (const ScrollCorner &c : g_art.paper[i].corner)
                d->PrimVtx(ImVec2(r.Min.x + c.x * r.GetWidth(), r.Min.y + c.y * r.GetHeight()), ImVec2(c.u, c.v), ImGui::GetColorU32(IM_COL32(c.colour[0], c.colour[1], c.colour[2], 255)));
        d->PopTexture();
    }
    d->PopClipRect();
}

constexpr int kScrollColours = 17;
void beginScroll()
{
    ++g_onScroll;
    ink = kScrollInk;
    const auto push = [](ImGuiCol c, float r, float g, float b, float a) { ImGui::PushStyleColor(c, ImVec4(r, g, b, a)); };
    ImGui::PushStyleColor(ImGuiCol_Text, ink.pale);
    push(ImGuiCol_TextDisabled, 0.36f, 0.22f, 0.12f, 1.0f);
    push(ImGuiCol_ChildBg, 0.25f, 0.12f, 0.03f, 0.16f);
    push(ImGuiCol_FrameBg, 0.25f, 0.12f, 0.03f, 0.20f);
    push(ImGuiCol_FrameBgHovered, 0.25f, 0.12f, 0.03f, 0.34f);
    push(ImGuiCol_FrameBgActive, 0.25f, 0.12f, 0.03f, 0.45f);
    push(ImGuiCol_Border, 0.30f, 0.12f, 0.03f, 0.55f);
    push(ImGuiCol_ScrollbarBg, 0.25f, 0.12f, 0.03f, 0.20f);
    push(ImGuiCol_ScrollbarGrab, 0.40f, 0.12f, 0.03f, 0.75f);
    push(ImGuiCol_ScrollbarGrabHovered, 0.55f, 0.12f, 0.03f, 0.9f);
    push(ImGuiCol_ScrollbarGrabActive, 0.55f, 0.12f, 0.03f, 1.0f);
    push(ImGuiCol_Header, 0, 0, 0, 0);
    push(ImGuiCol_HeaderHovered, 0, 0, 0, 0);
    push(ImGuiCol_HeaderActive, 0, 0, 0, 0);
    push(ImGuiCol_NavCursor, 0.40f, 0.08f, 0.0f, 0.5f);
    push(ImGuiCol_TextSelectedBg, 0.55f, 0.20f, 0.05f, 0.35f);
    push(ImGuiCol_Separator, 0.30f, 0.12f, 0.03f, 0.55f);
}
void endScroll()
{
    ImGui::PopStyleColor(kScrollColours);
    if (--g_onScroll == 0)
        ink = kArtInk;
}

void makePointer(float scale)
{
    if (g_pointer)
        DestroyCursor(g_pointer);
    g_pointer = nullptr;
    const ArtPicture &p = g_art.pointer;
    if (p.w == 0)
        return;
    const int n = std::clamp(static_cast<int>(std::lround(32 * scale)), 32, 128);
    BITMAPV5HEADER h = {};
    h.bV5Size = sizeof(h);
    h.bV5Width = n;
    h.bV5Height = -n;
    h.bV5Planes = 1;
    h.bV5BitCount = 32;
    h.bV5Compression = BI_BITFIELDS;
    h.bV5RedMask = 0xff0000, h.bV5GreenMask = 0xff00, h.bV5BlueMask = 0xff, h.bV5AlphaMask = 0xff000000;
    void *bits = nullptr;
    HDC dc = GetDC(nullptr);
    ICONINFO i = {FALSE, 0, 0, CreateBitmap(n, n, 1, 1, nullptr), CreateDIBSection(dc, reinterpret_cast<BITMAPINFO *>(&h), DIB_RGB_COLORS, &bits, nullptr, 0)};
    ReleaseDC(nullptr, dc);
    if (bits && i.hbmMask)
    {
        const float step = 32.0f / n;
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x)
            {
                const float sx = std::clamp((x + 0.5f) * step - 0.5f, 0.0f, 31.0f), sy = std::clamp((y + 0.5f) * step - 0.5f, 0.0f, 31.0f);
                const int ix = std::min(30, static_cast<int>(sx)), iy = std::min(30, static_cast<int>(sy));
                float sum[4] = {};
                for (int k = 0; k < 4; ++k)
                {
                    const float share = (k & 1 ? sx - ix : 1 - sx + ix) * (k >> 1 ? sy - iy : 1 - sy + iy);
                    const unsigned char *c = &p.rgba[(static_cast<size_t>(iy + (k >> 1)) * 32 + ix + (k & 1)) * 4];
                    const float a = share * c[3] / 255.0f;
                    sum[0] += a * c[0], sum[1] += a * c[1], sum[2] += a * c[2], sum[3] += a * 255.0f;
                }
                const auto whole = [](float v) { return static_cast<uint32_t>(std::clamp(v + 0.5f, 0.0f, 255.0f)); };
                static_cast<uint32_t *>(bits)[y * n + x] = whole(sum[3]) << 24 | whole(sum[0]) << 16 | whole(sum[1]) << 8 | whole(sum[2]);
            }
        g_pointer = static_cast<HCURSOR>(CreateIconIndirect(&i)); // its point is the upper left corner
    }
    if (i.hbmMask)
        DeleteObject(i.hbmMask);
    if (i.hbmColor)
        DeleteObject(i.hbmColor);
}

template <class F> bool wordButton(const char *label, F imgui, bool main)
{
    const bool off = ImGui::GetCurrentContext()->CurrentItemFlags & ImGuiItemFlags_Disabled, bright = !off && lit(ImGui::GetID(label));
    ImGui::PushStyleColor(ImGuiCol_Text, kNone);
    const bool pressed = imgui();
    ImGui::PopStyleColor();
    const ImRect r = lastItem();
    drawWordIn(r, label, bright || (main && !g_onScroll));
    if (bright || (main && !off))
        glow(r, bright ? 1.0f : 0.45f);
    return chosen(pressed);
}
} // namespace

Ink ink = kMistInk;

View makeTexture(ID3D11Device *device, const std::vector<unsigned char> &rgba, int w, int h, bool changes)
{
    if (w <= 0 || h <= 0 || rgba.size() < static_cast<size_t>(w) * h * 4)
        return nullptr;
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = static_cast<UINT>(w);
    d.Height = static_cast<UINT>(h);
    d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.Usage = changes ? D3D11_USAGE_DEFAULT : D3D11_USAGE_IMMUTABLE;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA data = {rgba.data(), static_cast<UINT>(w) * 4u, 0};
    ID3D11Texture2D *texture = nullptr;
    View view = nullptr;
    if (FAILED(device->CreateTexture2D(&d, &data, &texture)))
        return nullptr;
    if (FAILED(device->CreateShaderResourceView(texture, nullptr, &view)))
        view = nullptr;
    texture->Release();
    return view;
}

void start(ID3D11Device *device, ID3D11DeviceContext *context, GameArt &&art)
{
    stop();
    g_art = std::move(art);
    g_context = context;
    const auto load = [&](const ArtPicture &p, bool changes = false) { return makeTexture(device, p.rgba, p.w, p.h, changes); };
    ArtPicture mist, light{64, 64, std::vector<unsigned char>(64 * 64 * 4, 255)};
    makeMist(0.0, mist);
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 64; ++x)
        {
            const float dx = (x - 31.5f) / 32.0f, dy = (y - 31.5f) / 32.0f, ring = std::max(0.0f, 1.0f - dx * dx - dy * dy);
            light.rgba[(static_cast<size_t>(y) * 64 + x) * 4 + 3] = static_cast<unsigned char>(255.0f * ring * ring);
        }
    g_mist = load(mist, true), g_light = load(light), g_sign = load(g_art.sign), g_bar = load(g_art.bar), g_tick = load(g_art.tick);
    g_buttons[0] = load(g_art.cross), g_buttons[1] = load(g_art.circle), g_buttons[2] = load(g_art.triangle), g_buttons[3] = load(g_art.square);
    g_on = g_mist && g_light && g_sign && g_bar && g_tick && g_buttons[0] && g_buttons[1] && g_buttons[2] && g_buttons[3];
    for (size_t i = 0; i < 4; ++i)
    {
        g_scroll[i] = load(g_art.scroll[i]);
        g_on = g_on && g_scroll[i];
    }
    if (!g_on)
    {
        stop();
        return;
    }
    // On the graphics card now.
    for (ArtPicture *p : {&g_art.sign, &g_art.bar, &g_art.tick, &g_art.cross, &g_art.circle, &g_art.triangle, &g_art.square, &g_art.scroll[0], &g_art.scroll[1], &g_art.scroll[2], &g_art.scroll[3]})
        std::vector<unsigned char>().swap(p->rgba);
    ink = kArtInk;
}

void stop()
{
    if (!g_art.move.empty() || !g_art.choose.empty())
        PlaySoundW(nullptr, nullptr, 0); // it reads from the memory freed here
    for (View *v : {&g_mist, &g_light, &g_sign, &g_bar, &g_tick, &g_buttons[0], &g_buttons[1], &g_buttons[2], &g_buttons[3], &g_scroll[0], &g_scroll[1], &g_scroll[2], &g_scroll[3]})
    {
        if (*v)
            (*v)->Release();
        *v = nullptr;
    }
    if (g_pointer)
        DestroyCursor(g_pointer);
    g_pointer = nullptr;
    g_glows.clear();
    g_art = {};
    g_on = false;
    ink = kMistInk;
}

bool on() { return g_on; }
HCURSOR pointer() { return g_pointer; }
bool hasSounds() { return g_on && !g_art.move.empty() && !g_art.choose.empty(); }
void sounds(bool wanted) { g_wantSounds = wanted; }
bool settling() { return g_settling; }

void style(ImGuiStyle &s, float scale)
{
    if (!g_on)
        return;
    makePointer(scale);
    ImVec4 *c = s.Colors;
    s.FrameBorderSize = 0.0f;
    s.FrameRounding = 6.0f * scale;
    s.SeparatorTextBorderSize = 0.0f;
    s.SeparatorTextAlign = ImVec2(0.5f, 0.5f);
    c[ImGuiCol_Text] = ink.pale;
    c[ImGuiCol_TextDisabled] = ImVec4(0.58f, 0.59f, 0.70f, 1.0f);
    c[ImGuiCol_ChildBg] = ImVec4(0.02f, 0.02f, 0.06f, 0.16f);
    c[ImGuiCol_FrameBg] = ImVec4(0.02f, 0.02f, 0.07f, 0.30f);
    c[ImGuiCol_FrameBgHovered] = c[ImGuiCol_FrameBgActive] = ImVec4(0.70f, 0.72f, 1.0f, 0.10f);
    c[ImGuiCol_Button] = ImVec4(0.02f, 0.02f, 0.07f, 0.0f);
    c[ImGuiCol_ButtonHovered] = c[ImGuiCol_ButtonActive] = kNone;
    for (const ImGuiCol t : {ImGuiCol_Tab, ImGuiCol_TabHovered, ImGuiCol_TabSelected, ImGuiCol_TabSelectedOverline, ImGuiCol_TabDimmed, ImGuiCol_TabDimmedSelected, ImGuiCol_TabDimmedSelectedOverline, ImGuiCol_Separator})
        c[t] = kNone;
    c[ImGuiCol_TableHeaderBg] = ImVec4(0.02f, 0.02f, 0.07f, 0.35f);
    c[ImGuiCol_TableBorderStrong] = c[ImGuiCol_TableBorderLight] = ImVec4(0.62f, 0.64f, 0.80f, 0.12f);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0.02f, 0.02f, 0.07f, 0.25f);
    c[ImGuiCol_ScrollbarGrab] = ImVec4(0.62f, 0.64f, 0.80f, 0.40f);
    c[ImGuiCol_ScrollbarGrabHovered] = c[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.90f, 0.90f, 1.0f, 0.75f);
    c[ImGuiCol_NavCursor] = ImVec4(0.90f, 0.90f, 1.0f, 0.30f);
}

void frame(bool still)
{
    if (!g_on)
        return;
    const ImGuiContext &g = *ImGui::GetCurrentContext();
    // A move with keys or the controller.
    if (g.NavId != g_lastFocus)
    {
        if (g_lastFocus != 0 && g.NavId != 0 && g.NavCursorVisible && g.NavHighlightItemUnderNav)
            play(g_art.move);
        g_lastFocus = g.NavId;
    }
    ArtPicture mist;
    makeMist(still ? 0.0 : ImGui::GetTime(), mist);
    ID3D11Resource *texture = nullptr;
    g_mist->GetResource(&texture);
    g_context->UpdateSubresource(texture, 0, nullptr, mist.rgba.data(), static_cast<UINT>(mist.w) * 4u, 0);
    texture->Release();
    const float step = still ? 1.0f : std::min(1.0f, ImGui::GetIO().DeltaTime * 9.0f);
    g_settling = false;
    for (Glow &l : g_glows)
    {
        l.now += std::clamp(l.wanted - l.now, -step, step);
        g_settling = g_settling || std::abs(l.wanted - l.now) > 0.01f;
    }
    std::erase_if(g_glows, [](const Glow &l) { return l.now <= 0.0f && l.wanted <= 0.0f; });
}

void background(const ImVec2 &at, const ImVec2 &size, float em)
{
    ImDrawList *d = ImGui::GetWindowDrawList();
    const ImVec2 to(at.x + size.x, at.y + size.y);
    // As the title screen puts it together: the mist, 128:128:170, over black, half see-through; in it the sign.
    d->AddImage(id(g_mist), at, to, ImVec2(0.5f / 64, 0.5f / 64), ImVec2(63.5f / 64, 63.5f / 64), IM_COL32(104, 104, 138, 255));
    const float wide = std::min(size.x * 1.25f, size.y * 1.45f), high = wide * 0.5f, x = at.x + size.x * 0.5f, y = at.y + size.y * 0.55f;
    d->AddImage(id(g_sign), ImVec2(x - wide * 0.5f, y - high * 0.5f), ImVec2(x + wide * 0.5f, y + high * 0.5f), ImVec2(0, 0), ImVec2(1, 1), IM_COL32(116, 88, 84, 74));
    for (Glow &l : g_glows)
    {
        const ImVec2 c = l.at.GetCenter();
        const float rx = l.at.GetWidth() * 0.62f + em * 1.6f, ry = l.at.GetHeight() * 0.7f + em * 1.0f;
        d->AddImage(id(g_light), ImVec2(c.x - rx, c.y - ry), ImVec2(c.x + rx, c.y + ry), ImVec2(0, 0), ImVec2(1, 1), ImGui::GetColorU32(ImVec4(0.60f, 0.61f, 0.82f, 0.36f * l.now)));
        l.wanted = 0.0f; // asked for again by the word, if it is still the chosen one
    }
}

bool lit(ImGuiID i)
{
    const ImGuiContext &g = *ImGui::GetCurrentContext();
    if (i == 0)
        return false;
    if (g.HoveredIdPreviousFrame != 0 && !g.NavHighlightItemUnderNav)
        return g.HoveredIdPreviousFrame == i;
    return g.NavId == i;
}

void label(const char *text, bool bright)
{
    if (!g_on)
    {
        ImGui::TextUnformatted(text);
        return;
    }
    const ImVec2 size = ImGui::CalcTextSize(text);
    ImGui::PushStyleColor(ImGuiCol_Text, kNone);
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
    const ImRect r = lastItem();
    drawWord(ImVec2(r.Min.x, r.Max.y - size.y), text, nullptr, bright);
}

void heading(const char *text)
{
    ImGui::SeparatorText(text);
}

bool button(const char *text, const ImVec2 &size, bool main)
{
    if (!g_on)
        return ImGui::Button(text, size);
    return wordButton(text, [&] { return ImGui::Button(text, size); }, main);
}
bool smallButton(const char *text)
{
    if (!g_on)
        return ImGui::SmallButton(text);
    return wordButton(text, [&] { return ImGui::SmallButton(text); }, false);
}

namespace
{
template <class F> bool ticked(const char *text, bool set, F imgui)
{
    const bool bright = lit(ImGui::GetID(text));
    ImGui::PushStyleColor(ImGuiCol_CheckMark, kNone);
    ImGui::PushStyleColor(ImGuiCol_Text, bright ? (g_onScroll ? ink.accent : kBright) : g_onScroll ? ink.pale : ink.dim);
    const bool pressed = imgui();
    ImGui::PopStyleColor(2);
    const ImRect r = lastItem();
    const float box = r.GetHeight(), more = box * 0.16f;
    if (set)
        ImGui::GetWindowDrawList()->AddImage(id(g_tick), ImVec2(r.Min.x, r.Min.y - more * 1.6f), ImVec2(r.Min.x + box + more * 2.0f, r.Min.y + box + more * 0.4f), ImVec2(0, 0), ImVec2(1, 1), shade(kBright));
    if (bright)
        glow(r);
    return chosen(pressed);
}
} // namespace

bool checkbox(const char *text, bool *v)
{
    if (!g_on)
        return ImGui::Checkbox(text, v);
    return ticked(text, *v, [&] { return ImGui::Checkbox(text, v); });
}
bool radio(const char *text, bool active)
{
    if (!g_on)
        return ImGui::RadioButton(text, active);
    return ticked(text, active, [&] { return ImGui::RadioButton(text, active); });
}

bool beginCombo(const char *text, const char *preview)
{
    if (!g_on)
        return ImGui::BeginCombo(text, preview);
    const bool bright = lit(ImGui::GetID(text)) && !(ImGui::GetCurrentContext()->CurrentItemFlags & ImGuiItemFlags_Disabled);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, kNone);
    ImGui::PushStyleColor(ImGuiCol_Border, kNone);
    ImGui::PushStyleColor(ImGuiCol_Text, bright ? (g_onScroll ? ink.accent : kBright) : ink.dim);
    const bool open = ImGui::BeginCombo(text, preview);
    ImGui::PopStyleColor(3);
    if (!open)
    {
        if (bright)
            glow(lastItem());
        return false;
    }
    if (ImGui::IsWindowAppearing())
        play(g_art.choose);
    const float em = ImGui::GetFontSize();
    ImRect r(ImGui::GetWindowPos(), ImGui::GetWindowPos());
    r.Max.x += ImGui::GetWindowWidth(), r.Max.y += ImGui::GetWindowHeight();
    drawScroll(ImRect(r.Min.x - em * 0.7f, r.Min.y - em * 0.2f, r.Max.x + em * 0.7f, r.Max.y + r.GetHeight() * 0.12f)); // the paper ends above its curls
    beginScroll();
    ImGui::Indent(em * 0.9f);
    return true;
}
void endCombo()
{
    if (g_on)
        endScroll();
    ImGui::EndCombo();
}
bool choice(const char *text, bool selected)
{
    if (!g_on)
        return ImGui::Selectable(text, selected);
    const bool bright = lit(ImGui::GetID(text));
    ImGui::PushStyleColor(ImGuiCol_Text, kNone);
    const bool pressed = ImGui::Selectable(text, selected);
    ImGui::PopStyleColor();
    const ImRect r = lastItem();
    const ImVec4 kept = ink.pale;
    if (selected)
        ink.pale = ink.accent;
    drawWord(ImVec2(r.Min.x + ImGui::GetStyle().ItemSpacing.x * 0.5f, r.Min.y + (r.GetHeight() - ImGui::GetFontSize()) * 0.5f), text, ImGui::FindRenderedTextEnd(text), bright);
    ink.pale = kept;
    return chosen(pressed);
}

bool beginTab(const char *text, ImGuiTabItemFlags flags)
{
    if (!g_on)
        return ImGui::BeginTabItem(text, nullptr, flags);
    const ImGuiTabBar *bar = ImGui::GetCurrentTabBar();
    const ImGuiID i = ImGui::GetID(text);
    const bool selected = bar && bar->VisibleTabId == i, bright = lit(i);
    ImGui::PushStyleColor(ImGuiCol_Text, selected || bright ? kBright : ink.dim);
    const bool open = ImGui::BeginTabItem(text, nullptr, flags);
    ImGui::PopStyleColor();
    if (selected || bright)
        glow(lastItem(), bright ? 1.0f : 0.75f);
    return open;
}

void progress(float fraction, const ImVec2 &size, const char *overlay)
{
    if (!g_on)
    {
        ImGui::ProgressBar(fraction, size, overlay);
        return;
    }
    const float wide = size.x > 0.0f ? size.x : std::max(4.0f, ImGui::GetContentRegionAvail().x), high = size.y > 0.0f ? size.y : ImGui::GetFrameHeight();
    ImGui::Dummy(ImVec2(wide, high));
    const ImRect r = lastItem();
    ImDrawList *d = ImGui::GetWindowDrawList();
    d->AddRectFilled(r.Min, r.Max, IM_COL32(20, 8, 4, 190));
    const float e = std::max(1.0f, high * 0.08f);
    float from = r.Min.x + e, to = r.Max.x - e;
    if (fraction < 0.0f) // working, no end known: a piece that runs through
    {
        const float piece = (to - from) * 0.3f, at = from - piece + (to - from + piece) * std::fmod(-fraction * 0.5f, 1.0f);
        to = std::min(to, at + piece), from = std::max(from, at);
    }
    else
        to = from + (to - from) * std::min(1.0f, fraction);
    if (to > from)
    {
        d->PushClipRect(ImVec2(from, r.Min.y + e), ImVec2(to, r.Max.y - e), true);
        for (float x = r.Min.x + e; x < to; x += high * 4.0f) // the art is four times as wide as high
            d->AddImage(id(g_bar), ImVec2(x, r.Min.y + e), ImVec2(x + high * 4.0f, r.Max.y - e));
        d->PopClipRect();
    }
    char percent[16];
    if (!overlay && fraction >= 0.0f)
    {
        ImFormatString(percent, sizeof(percent), "%.0f%%", std::min(1.0f, fraction) * 100.0f);
        overlay = percent;
    }
    if (overlay)
    {
        const ImVec2 t = ImGui::CalcTextSize(overlay), at(r.Min.x + (wide - t.x) * 0.5f, r.Min.y + (high - t.y) * 0.5f);
        for (const float o : {-e, e})
            d->AddText(ImVec2(at.x + o, at.y + o), IM_COL32(20, 6, 0, 255), overlay);
        d->AddText(at, IM_COL32(255, 250, 235, 255), overlay);
    }
}

// Dear ImGui ignores Enter and (A) after the mouse was used, until something was moved to. The first button of a new
// dialog is drawn bright, so it has to react at once.
static bool shownWithFocus(bool open)
{
    if (open && ImGui::IsWindowAppearing())
        ImGui::SetNavCursorVisible(true);
    return open;
}

bool beginDialog(const char *title, float width)
{
    const ImGuiViewport *vp = ImGui::GetMainViewport();
    const float em = ImGui::GetFontSize();
    constexpr ImGuiWindowFlags kFixed = ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove;
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (!g_on)
    {
        ImGui::SetNextWindowSize(ImVec2(std::min(vp->WorkSize.x - em * 4.0f, width), 0));
        return shownWithFocus(ImGui::BeginPopupModal(title, nullptr, kFixed));
    }
    ImGui::SetNextWindowSize(ImVec2(std::min(vp->WorkSize.x - em * 1.0f, width + em * 5.0f), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(em * 4.2f, em * 2.4f));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, kNone);
    ImGui::PushStyleColor(ImGuiCol_Border, kNone);
    const bool open = ImGui::BeginPopupModal(title, nullptr, kFixed | ImGuiWindowFlags_NoTitleBar);
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar();
    if (!shownWithFocus(open))
        return false;
    const ImVec2 at = ImGui::GetWindowPos(), size = ImGui::GetWindowSize();
    drawScroll(ImRect(at, ImVec2(at.x + size.x, at.y + size.y * 1.07f))); // the paper ends above its curls
    beginScroll();
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.2f);
    const float wide = ImGui::CalcTextSize(title).x;
    ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), (size.x - wide) * 0.5f));
    ImGui::TextColored(ink.accent, "%s", title);
    ImGui::PopFont();
    ImGui::Spacing();
    return true;
}
void endDialog()
{
    if (g_on)
        endScroll();
    ImGui::EndPopup();
}

void prompts(bool controller, bool ps, float room, bool tabs)
{
    if (!g_on && tabs)
        return;
    struct Prompt { const char *key; int art; ImU32 colour; const char *what; };
    static constexpr Prompt kKeys[] = {{"Enter", -1, 0, "Select"}, {"Esc", -1, 0, "Back"}};
    static constexpr Prompt kPad[] = {{"A", -1, IM_COL32(104, 214, 96, 255), "Select"}, {"B", -1, IM_COL32(240, 90, 84, 255), "Back"}, {"LB", -1, 0, ""}, {"RB", -1, 0, "Tabs"}};
    static constexpr Prompt kPs[] = {{"", 0, 0, "Select"}, {"", 1, 0, "Back"}, {"L1", -1, 0, ""}, {"R1", -1, 0, "Tabs"}};
    static constexpr Prompt kPsWords[] = {{"Cross", -1, 0, "Select"}, {"Circle", -1, 0, "Back"}}; // without the game's pictures
    const Prompt *const list = !controller ? kKeys : !ps ? kPad : g_on ? kPs : kPsWords;
    const int count = controller && tabs ? 4 : 2;
    const auto keyWide = [&](const Prompt &p, float em) { return p.art >= 0 || p.colour ? em * 1.25f : ImGui::CalcTextSize(p.key).x + em * 0.7f; };
    const auto advance = [&](const Prompt &p, float em) { return keyWide(p, em) + em * 0.35f + (*p.what ? ImGui::CalcTextSize(p.what).x + em * 0.9f : 0.0f); };
    const auto all = [&](float em) {
        float w = -em * 0.9f;
        for (int i = 0; i < count; ++i)
            w += advance(list[i], em);
        return w;
    };
    const float full = ImGui::GetFontSize(), smaller = std::min(1.0f, room / all(full) * 0.98f);
    if (smaller < 0.75f)
        return;
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * smaller);
    const float em = ImGui::GetFontSize(), high = em * 1.25f, gap = em * 0.35f, wide = all(em);
    ImDrawList *d = ImGui::GetWindowDrawList();
    ImVec2 at = ImGui::GetCursorScreenPos();
    at.x += (room - wide) * 0.5f, at.y += (full * 1.25f - high) * 0.5f;
    for (int i = 0; i < count; ++i)
    {
        const Prompt &p = list[i];
        const float w = keyWide(p, em);
        const ImVec2 to(at.x + w, at.y + high), middle((at.x + to.x) * 0.5f, (at.y + to.y) * 0.5f);
        if (p.art >= 0) // the game's own picture of the button
            d->AddImage(id(g_buttons[p.art]), at, to);
        else
        {
            if (p.colour)
                d->AddCircleFilled(middle, high * 0.5f, IM_COL32(24, 24, 32, 255));
            else
                d->AddRectFilled(at, to, IM_COL32(24, 24, 32, 255), em * 0.25f), d->AddRect(at, to, IM_COL32(170, 172, 200, 255), em * 0.25f);
            const ImVec2 t = ImGui::CalcTextSize(p.key);
            d->AddText(ImVec2(middle.x - t.x * 0.5f, middle.y - t.y * 0.5f), p.colour ? p.colour : IM_COL32(235, 235, 250, 255), p.key);
        }
        drawWord(ImVec2(to.x + gap, middle.y - em * 0.5f), p.what, nullptr, false);
        at.x += advance(p, em);
    }
    ImGui::PopFont();
}
} // namespace mokl::ui
