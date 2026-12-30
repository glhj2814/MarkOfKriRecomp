#pragma once
// Child HWND laid over the raylib/GLFW window's client area for the Vulkan swapchain (same pattern as
// mok_hdr.cpp): WS_CHILD|WS_VISIBLE|WS_DISABLED, HTTRANSPARENT hit testing, so mouse and keyboard input go
// to the parent window.
namespace mokvk
{
    void *createChildWindow(void *parentHwnd, int width, int height); // returns HWND or nullptr
    void resizeChildWindow(void *child, int width, int height);
    void destroyChildWindow(void *child);
}
