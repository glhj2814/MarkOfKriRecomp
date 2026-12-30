// The launcher's window: Direct3D 11, the look of its pages, its fonts, title and background. Also used by the setup
// (installer/setup/setup_look.cpp), so that both look the same.
#pragma once

#include "launcher_look.h"
#include "launcher_ui.h"

#include <filesystem>
#include <string>
#include <vector>

namespace mokl
{
extern ID3D11Device *g_device;
extern ID3D11DeviceContext *g_context;
extern IDXGISwapChain *g_swapChain;
extern bool g_occluded;
extern float g_dpiScale;
extern bool g_anySize; // hidden test windows may be larger than the screen
extern bool (*g_keyFilter)(HWND, UINT, WPARAM, LPARAM); // sees messages before Dear ImGui does; true = swallowed

bool createDevice(HWND hwnd);
void cleanupDevice();
LRESULT WINAPI wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
void followWindow(); // before each frame: a new size or display scale
void drawFrame();    // after the last control: everything into the back buffer
bool saveBackBuffer(const fs::path &file); // a 32-bit BMP

// Colours of the title screen: slate blue mist, pale lettering, and the blue to cyan of the logo. Those of text change
// with what lies under it (launcher_ui.h).
inline const ImVec4 &kAccent = ui::ink.accent; // the logo's bright edges
inline const ImVec4 &kGood = ui::ink.good;
inline const ImVec4 &kBad = ui::ink.bad;
inline const ImVec4 &kDim = ui::ink.dim;
inline const ImVec4 &kPale = ui::ink.pale;

void applyStyle(float scale);
void loadFonts(bool more = false); // more: only the characters missing from the font added last
extern ImFont *g_gameFont;         // the game's own letters, once the disc image is known. Null: the launcher's own look
bool showGameLook(GameLook &look); // from now on, with the pictures and letters of loadGameLook(). Once.
bool newDevice(HWND hwnd);         // after the graphics driver was restarted; then showGameLook() again
void headingText(const char *text);
void drawBackground(const ImVec2 &at, const ImVec2 &size, float em); // behind everything, in either look
void drawTitle(const char *what); // the logo, or the name in letters like it, with a small line of text

// For tests: one of the keys every six frames, held for three.
void pressKeys(const std::vector<std::string> &keys, int frame);
} // namespace mokl
