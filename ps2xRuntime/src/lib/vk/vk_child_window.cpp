#include "vk_child_window.h"

#include <windows.h>

namespace mokvk
{
    namespace
    {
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
    }

    void *createChildWindow(void *parentHwnd, int width, int height)
    {
        static bool registered = false;
        const wchar_t *cls = L"MokVkPresenter";
        if (!registered)
        {
            WNDCLASSW wc{};
            wc.lpfnWndProc = childProc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = cls;
            registered = RegisterClassW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
            if (!registered)
                return nullptr;
        }
        HWND parent = static_cast<HWND>(parentHwnd);
        LONG_PTR style = GetWindowLongPtrW(parent, GWL_STYLE);
        SetWindowLongPtrW(parent, GWL_STYLE, style | WS_CLIPCHILDREN);
        HWND child = CreateWindowExW(WS_EX_NOPARENTNOTIFY, cls, L"", WS_CHILD | WS_VISIBLE | WS_DISABLED | WS_CLIPSIBLINGS, 0, 0,
                                     width, height, parent, nullptr, GetModuleHandleW(nullptr), nullptr);
        return child;
    }

    void resizeChildWindow(void *child, int width, int height)
    {
        if (child)
            SetWindowPos(static_cast<HWND>(child), HWND_TOP, 0, 0, width, height, SWP_NOACTIVATE | SWP_NOZORDER);
    }

    void destroyChildWindow(void *child)
    {
        if (child)
            DestroyWindow(static_cast<HWND>(child));
    }
}
