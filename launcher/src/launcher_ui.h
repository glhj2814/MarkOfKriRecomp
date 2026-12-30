// Mark of Kri launcher: Dear ImGui controls that look like the game's own menus (launcher_art.h).
//
// Until start() has been given the art, every control here is the plain Dear ImGui one, and the launcher looks as it does
// without a disc image. With it: words in the mist, the chosen one bright with light behind it, as in the title menu;
// questions and lists on the title menu's scroll.
#pragma once

#include "launcher_art.h"

#include <windows.h>
#include <d3d11.h>

#include "imgui.h"

namespace mokl::ui
{
// Colours of text, for what lies under it: mist, or the scroll while a dialog or a list is drawn.
struct Ink
{
    ImVec4 accent, good, bad, dim, pale;
};
extern Ink ink;

ID3D11ShaderResourceView *makeTexture(ID3D11Device *device, const std::vector<unsigned char> &rgba, int w, int h, bool changes = false);
void start(ID3D11Device *device, ID3D11DeviceContext *context, GameArt &&art);
void stop();
bool on();
void style(ImGuiStyle &s, float scale); // over the launcher's own; does nothing without the art
HCURSOR pointer();                      // null: Windows' arrow

bool hasSounds();
void sounds(bool wanted);

void frame(bool still); // first in each frame. still: the mist does not move (test pictures)
bool settling();        // the light behind a word is on its way: draw the next frame soon

void background(const ImVec2 &at, const ImVec2 &size, float em);
bool lit(ImGuiID id);   // the one chosen with keys, controller or mouse
void label(const char *text, bool bright);
void heading(const char *text);

bool button(const char *label, const ImVec2 &size = ImVec2(0, 0), bool main = false);
bool smallButton(const char *label);
bool checkbox(const char *label, bool *v);
bool radio(const char *label, bool active);
bool beginCombo(const char *label, const char *preview);
void endCombo();
bool choice(const char *label, bool selected); // in a combo
bool beginTab(const char *label, ImGuiTabItemFlags flags);
void progress(float fraction, const ImVec2 &size, const char *overlay = nullptr);
// A question in the middle of the window. endDialog only after true.
bool beginDialog(const char *title, float width);
void endDialog();
// Which button does what, for the controller in use (ps: with PlayStation signs) or the keyboard. Nothing if it does not fit.
// tabs false: a program without tabs; it has the prompts in its plain look as well.
void prompts(bool controller, bool ps, float room, bool tabs = true);
} // namespace mokl::ui
