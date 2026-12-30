#pragma once

// Zero-copy presentation of the higher-resolution picture (window thread, OpenGL context current).
//
// The GS renderer resolves the displayed buffer into a ring of Direct3D 11 textures it shares
// (gs_hires.h). This module opens that ring on a Direct3D device of its own on the same GPU, registers
// each texture with OpenGL through WGL_NV_DX_interop, and lends the latched one to the presenter.
// The picture never goes through the CPU. When interop is unavailable it stays off and the runtime
// uses the old read-back path.

namespace mokhires
{
    // Once per latched vblank, after the presenter latched its frame: takes the matching picture.
    // Returns false when zero-copy presentation is off (the caller uses the read-back path).
    bool update();
    // The picture to show this frame (GL texture name and size), if any.
    // width/height: the picture; texWidth/texHeight: the texture holding it in its top-left corner.
    bool current(unsigned &glTexture, int &width, int &height, int &texWidth, int &texHeight);
    // Bracket every GL use of the current texture (lock for OpenGL, then unlock and fence).
    bool beginDraw();
    void endDraw();
    // The latched frame has no picture (blank or native frame): stop showing the current one.
    void dropCurrent();
}
