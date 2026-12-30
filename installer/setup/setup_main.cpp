// MokSetup.exe: the window that asks for the player's copy of the game and shows the build.
//
// It does no work itself: it starts kit\python\python.exe kit\mokbuild.py ... --json and shows the events, one JSON
// object per line. Closing the window stops the build; the next start goes on where it was.
//   MokSetup.exe                      choose a copy and build
//   MokSetup.exe --source <file>      the copy is already chosen
//   MokSetup.exe --test               for the tests: this window, off the screen; it asks nothing
// The setup and the uninstaller start it as well, and tests have more switches: setup_look.h.
//
// The window here is the plain one, for a PC where Direct3D 11 does not work. All others see the one of setup_look.cpp, which
// looks like the launcher.
#include "setup_look.h"
#include "setup_work.h"

#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <uxtheme.h>

#include <algorithm>
#include <string>
#include <thread>

using moksetup::quoted;

namespace
{
    const auto value = moksetup::eventValue;
    constexpr UINT kMsgLine = WM_APP + 1; // lParam: std::string*, one line of the engine
    constexpr UINT kMsgEnd = WM_APP + 2;  // wParam: exit code
    enum Id { IdPath = 100, IdBrowse, IdBuild, IdPlay, IdLog, IdBar, IdStep, IdText, IdHead, IdLabel, IdNote, IdShortcut };

    HWND g_window, g_path, g_browse, g_build, g_play, g_logButton, g_bar, g_step, g_text, g_head, g_label, g_note, g_shortcut;
    HFONT g_font, g_big;
    HANDLE g_process, g_job;
    ITaskbarList3 *g_taskbar;
    std::wstring g_root, g_logFile;
    bool g_running, g_playable, g_failed, g_closing, g_stopped, g_test;

    constexpr COLORREF kMist = RGB(43, 43, 61), kField = RGB(28, 31, 51), kPale = RGB(230, 230, 250), kDim = RGB(150, 152, 182),
                       kDeep = RGB(23, 84, 178), kCyan = RGB(92, 194, 237), kButton = RGB(61, 64, 92), kEdge = RGB(77, 107, 158),
                       kBad = RGB(255, 133, 128);
    HBRUSH g_mist, g_field;
    ULONGLONG g_compileStart;
    int g_compileFrom;

    std::wstring text(HWND window)
    {
        std::wstring s(GetWindowTextLengthW(window) + 1, L'\0');
        s.resize(GetWindowTextW(window, s.data(), int(s.size())));
        return s;
    }

    void setBar(int percent, WPARAM state = PBST_NORMAL)
    {
        SendMessageW(g_bar, PBM_SETBARCOLOR, 0, state == PBST_ERROR ? kBad : kDeep);
        SendMessageW(g_bar, PBM_SETPOS, percent, 0);
        if (g_taskbar)
        {
            g_taskbar->SetProgressState(g_window, state == PBST_ERROR ? TBPF_ERROR : g_running ? TBPF_NORMAL : TBPF_NOPROGRESS);
            g_taskbar->SetProgressValue(g_window, percent, 100);
        }
    }

    // setup.ini, written by the engine: what was chosen before and whether the shortcut was made.
    std::wstring shortcutValue(const wchar_t *key)
    {
        wchar_t out[32768];
        GetPrivateProfileStringW(L"desktop_shortcut", key, L"", out, ARRAYSIZE(out), (g_root + L"setup.ini").c_str());
        return out;
    }

    bool shortcutExists()
    {
        const std::wstring path = shortcutValue(L"path");
        return !path.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
    }

    void showState()
    {
        EnableWindow(g_path, !g_running);
        EnableWindow(g_browse, !g_running);
        const bool haveShortcut = shortcutExists();
        if (haveShortcut)
            SendMessageW(g_shortcut, BM_SETCHECK, BST_CHECKED, 0);
        EnableWindow(g_shortcut, !g_running && !haveShortcut);
        SetWindowTextW(g_build, g_running ? L"Stop" : g_failed ? L"Try again" : L"Build");
        EnableWindow(g_build, g_running || !text(g_path).empty());
        EnableWindow(g_play, !g_running && g_playable);
        EnableWindow(g_logButton, !g_logFile.empty());
    }

    void start()
    {
        const std::wstring source = text(g_path);
        if (source.empty())
            return;
        std::wstring command = quoted(g_root + L"kit\\python\\python.exe") + L" -I -B " + quoted(g_root + L"kit\\mokbuild.py") +
                               L" build --json --root " + quoted(g_root) + L" --source " + quoted(source) +
                               (SendMessageW(g_shortcut, BM_GETCHECK, 0, 0) == BST_CHECKED ? L" --shortcut yes" : L" --shortcut no");
        SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
        HANDLE read = nullptr, write = nullptr;
        if (!CreatePipe(&read, &write, &inherit, 0))
            return;
        SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
        // Everything the engine starts belongs to this job and ends with it.
        g_job = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit{};
        limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(g_job, JobObjectExtendedLimitInformation, &limit, sizeof(limit));
        STARTUPINFOW si{sizeof(si)};
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = si.hStdError = write;
        PROCESS_INFORMATION pi{};
        const BOOL ok = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                                       g_root.c_str(), &si, &pi);
        CloseHandle(write);
        if (!ok)
        {
            CloseHandle(read);
            CloseHandle(g_job);
            SetWindowTextW(g_step, L"The build could not be started");
            SetWindowTextW(g_text, L"A program file is missing or blocked, perhaps by a virus scanner. Run the installer again; saves and settings are kept.");
            return;
        }
        AssignProcessToJobObject(g_job, pi.hProcess);
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        g_process = pi.hProcess;
        g_running = true;
        g_failed = g_stopped = false;
        g_compileStart = 0;
        SetWindowTextW(g_note, L"");
        SetWindowTextW(g_step, L"Starting");
        SetWindowTextW(g_text, L"");
        setBar(0);
        showState();
        std::thread([read, process = pi.hProcess, window = g_window] {
            std::string pending;
            char buffer[4096];
            DWORD got = 0;
            while (ReadFile(read, buffer, sizeof(buffer), &got, nullptr) && got)
            {
                pending.append(buffer, got);
                for (size_t end; (end = pending.find('\n')) != std::string::npos; pending.erase(0, end + 1))
                    PostMessageW(window, kMsgLine, 0, reinterpret_cast<LPARAM>(new std::string(pending.substr(0, end))));
            }
            CloseHandle(read);
            WaitForSingleObject(process, INFINITE);
            DWORD code = 1;
            GetExitCodeProcess(process, &code);
            PostMessageW(window, kMsgEnd, code, 0);
        }).detach();
    }

    std::wstring remaining(int percent)
    {
        if (!g_compileStart)
        {
            g_compileStart = GetTickCount64();
            g_compileFrom = percent;
        }
        const ULONGLONG passed = GetTickCount64() - g_compileStart;
        if (percent - g_compileFrom < 3 || passed < 20000)
            return {};
        const ULONGLONG minutes = passed * (100 - percent) / (percent - g_compileFrom) / 60000 + 1;
        return L", about " + std::to_wstring(minutes) + (minutes == 1 ? L" minute left" : L" minutes left");
    }

    void onLine(const std::string &line)
    {
        if (g_stopped) // lines written before the end
            return;
        const std::wstring event = value(line, "event");
        if (event == L"step")
        {
            SetWindowTextW(g_step, (L"Step " + value(line, "n") + L" of " + value(line, "of") + L": " + value(line, "text")).c_str());
            setBar(0);
        }
        else if (event == L"progress")
        {
            const int percent = _wtoi(value(line, "percent").c_str());
            const std::wstring what = value(line, "text");
            SetWindowTextW(g_text, (what + L": " + std::to_wstring(percent) + L"%" + (what == L"Compiling" ? remaining(percent) : L"")).c_str());
            setBar(percent);
        }
        else if (event == L"warning")
            SetWindowTextW(g_note, value(line, "text").c_str());
        else if (event == L"log")
            g_logFile = value(line, "path");
        else if (event == L"done")
        {
            g_playable = true; // the launcher asks for the disc image when there is none yet
            SetWindowTextW(g_step, L"Finished");
            SetWindowTextW(g_text, value(line, "playable") == L"true" ? L"The game is ready. Choose Play to open the launcher."
                                                                      : L"The game is built. To play, choose your .iso disc image in the launcher.");
            g_running = false;
            setBar(100);
        }
        else if (event == L"error")
        {
            g_failed = true;
            SetWindowTextW(g_step, value(line, "text").c_str());
            SetWindowTextW(g_text, value(line, "hint").c_str());
            setBar(100, PBST_ERROR);
        }
    }

    void onEnd(DWORD code)
    {
        const bool reported = !g_running || g_failed; // "done" or "error" was shown
        CloseHandle(g_process);
        CloseHandle(g_job);
        g_process = g_job = nullptr;
        g_running = false;
        if (code != 0 && !reported)
        {
            g_failed = true;
            SetWindowTextW(g_step, L"The build stopped unexpectedly");
            SetWindowTextW(g_text, L"Choose Try again: finished pieces are kept. If it happens again, report it with the log file.");
            setBar(100, PBST_ERROR);
        }
        showState();
        if (g_closing)
            DestroyWindow(g_window);
    }

    void stop()
    {
        if (!g_test && MessageBoxW(g_window, L"Stop building? Finished pieces are kept, and the next start goes on from there.", L"Mark of Kri setup",
                        MB_YESNO | MB_ICONQUESTION) != IDYES)
        {
            g_closing = false;
            return;
        }
        if (!g_running)
        {
            if (g_closing)
                DestroyWindow(g_window);
            return;
        }
        g_failed = g_stopped = true;
        SetWindowTextW(g_step, L"Stopped");
        SetWindowTextW(g_text, L"Choose Try again to go on. Finished pieces are kept.");
        TerminateJobObject(g_job, 1);
    }

    void browse()
    {
        wchar_t file[32768] = L"";
        OPENFILENAMEW open{sizeof(open)};
        open.hwndOwner = g_window;
        open.lpstrFilter = L"Disc image or game program (*.iso; SCUS_971.40)\0*.iso;SCUS_971.40\0All files\0*.*\0";
        open.lpstrFile = file;
        open.nMaxFile = ARRAYSIZE(file);
        open.lpstrTitle = L"Choose your copy of The Mark of Kri (USA)";
        open.Flags = OFN_FILEMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
        if (GetOpenFileNameW(&open))
            SetWindowTextW(g_path, file);
    }

    void open(const std::wstring &file)
    {
        ShellExecuteW(g_window, L"open", file.c_str(), nullptr, file.substr(0, file.find_last_of(L'\\')).c_str(), SW_SHOWNORMAL);
    }

    int px(int v)
    {
        return MulDiv(v, GetDpiForWindow(g_window), 96);
    }

    void layout()
    {
        RECT r;
        GetClientRect(g_window, &r);
        const int left = px(36), width = r.right - left - px(20), button = px(112), high = px(30);
        int y = px(16);
        const auto row = [&](HWND w, int height, int gap) { MoveWindow(w, left, y, width, height, TRUE); y += height + px(gap); };
        row(g_head, px(34), 10);
        row(g_label, px(84), 8);
        const int edit = px(24); // centred in its frame, which WM_PAINT draws
        MoveWindow(g_path, left + px(6), y + (high - edit) / 2 + px(2), width - button - px(20), edit - px(4), TRUE);
        MoveWindow(g_browse, left + width - button, y, button, high, TRUE);
        y += high + px(10);
        row(g_shortcut, px(24), 14);
        row(g_step, px(44), 4);
        row(g_bar, px(16), 8);
        row(g_text, px(44), 6);
        row(g_note, px(84), 6);
        y = r.bottom - px(16) - high;
        MoveWindow(g_logButton, left, y, button, high, TRUE);
        MoveWindow(g_build, left + width - 2 * button - px(8), y, button, high, TRUE);
        MoveWindow(g_play, left + width - button, y, button, high, TRUE);
        InvalidateRect(g_window, nullptr, TRUE);
    }

    void makeFonts()
    {
        DeleteObject(g_font);
        DeleteObject(g_big);
        LOGFONTW f{};
        f.lfCharSet = DEFAULT_CHARSET;
        f.lfQuality = CLEARTYPE_QUALITY;
        wcscpy_s(f.lfFaceName, L"Shojumaru"); // Windows takes another font for letters it does not have
        f.lfHeight = -px(13);
        g_font = CreateFontIndirectW(&f);
        f.lfHeight = -px(23);
        g_big = CreateFontIndirectW(&f);
        for (HWND w = GetWindow(g_window, GW_CHILD); w; w = GetWindow(w, GW_HWNDNEXT))
            SendMessageW(w, WM_SETFONT, reinterpret_cast<WPARAM>(w == g_head ? g_big : g_font), TRUE);
    }

    COLORREF blend(COLORREF a, COLORREF b, int part, int whole)
    {
        const auto one = [&](int x, int y) { return x + (y - x) * part / std::max(whole, 1); };
        return RGB(one(GetRValue(a), GetRValue(b)), one(GetGValue(a), GetGValue(b)), one(GetBValue(a), GetBValue(b)));
    }

    void frame(HDC dc, const RECT &r, COLORREF fill, COLORREF edge)
    {
        const HGDIOBJ brush = SelectObject(dc, GetStockObject(DC_BRUSH)), pen = SelectObject(dc, GetStockObject(DC_PEN));
        SetDCBrushColor(dc, fill);
        SetDCPenColor(dc, edge);
        Rectangle(dc, r.left, r.top, r.right, r.bottom);
        SelectObject(dc, brush);
        SelectObject(dc, pen);
    }

    // Mist, a band of teeth down the left side as in the launcher, a line below the heading, the frame of the path.
    void paint(HDC dc)
    {
        RECT r;
        GetClientRect(g_window, &r);
        FillRect(dc, &r, g_mist);
        const HGDIOBJ pen = SelectObject(dc, GetStockObject(DC_PEN));
        const int band = px(8), tooth = px(18), tip = px(9);
        for (int y = 0; y < r.bottom; ++y)
        {
            const int at = y % tooth;
            SetDCPenColor(dc, blend(kCyan, kDeep, y, r.bottom));
            MoveToEx(dc, 0, y, nullptr);
            LineTo(dc, band + tip * std::min(at, tooth - at) * 2 / tooth, y);
        }
        SetDCPenColor(dc, kEdge);
        MoveToEx(dc, px(36), px(54), nullptr);
        LineTo(dc, r.right - px(20), px(54));
        SelectObject(dc, pen);
        RECT path, browse;
        GetWindowRect(g_path, &path);
        GetWindowRect(g_browse, &browse);
        MapWindowPoints(nullptr, g_window, reinterpret_cast<POINT *>(&path), 2);
        MapWindowPoints(nullptr, g_window, reinterpret_cast<POINT *>(&browse), 2);
        frame(dc, {px(36), browse.top, path.right + px(6), browse.bottom}, kField, kEdge);
    }

    // Buttons and the check box in our colours; Windows still does everything else (keyboard, focus, screen readers).
    LRESULT drawButton(const NMCUSTOMDRAW &d)
    {
        if (d.dwDrawStage != CDDS_PREPAINT)
            return CDRF_DODEFAULT;
        const HWND w = d.hdr.hwndFrom;
        const bool off = (d.uItemState & CDIS_DISABLED) != 0, hot = (d.uItemState & CDIS_HOT) != 0, down = (d.uItemState & CDIS_SELECTED) != 0;
        const bool main = w == (g_playable && !g_running && !g_failed ? g_play : g_build);
        RECT r = d.rc;
        FillRect(d.hdc, &r, g_mist);
        const std::wstring caption = text(w);
        const HGDIOBJ font = SelectObject(d.hdc, g_font);
        SetBkMode(d.hdc, TRANSPARENT);
        SetTextColor(d.hdc, off ? kDim : kPale);
        if (w == g_shortcut)
        {
            const int side = px(18), top = (r.top + r.bottom - side) / 2;
            const RECT box{r.left, top, r.left + side, top + side};
            frame(d.hdc, box, hot ? kButton : kField, kEdge);
            if (SendMessageW(w, BM_GETCHECK, 0, 0) == BST_CHECKED)
            {
                const HPEN thick = CreatePen(PS_SOLID, px(2), off ? kDim : kCyan);
                const HGDIOBJ old = SelectObject(d.hdc, thick);
                MoveToEx(d.hdc, box.left + px(4), top + px(9), nullptr);
                LineTo(d.hdc, box.left + px(8), top + px(13));
                LineTo(d.hdc, box.left + px(14), top + px(5));
                SelectObject(d.hdc, old);
                DeleteObject(thick);
            }
            r.left += side + px(8);
            DrawTextW(d.hdc, caption.c_str(), -1, &r, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        }
        else
        {
            const COLORREF normal = main ? kDeep : kButton;
            frame(d.hdc, r, off ? blend(kMist, normal, 1, 3) : down ? RGB(38, 115, 194) : hot ? RGB(33, 87, 163) : normal, off ? kButton : kEdge);
            DrawTextW(d.hdc, caption.c_str(), -1, &r, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_NOPREFIX);
        }
        if ((d.uItemState & CDIS_FOCUS) && !(SendMessageW(w, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS))
        {
            InflateRect(&r, -px(3), -px(3));
            DrawFocusRect(d.hdc, &r);
        }
        SelectObject(d.hdc, font);
        return CDRF_SKIPDEFAULT;
    }

    void create(HWND window)
    {
        g_window = window;
        const auto make = [window](const wchar_t *cls, const wchar_t *caption, DWORD style, int id, DWORD ex = 0) {
            return CreateWindowExW(ex, cls, caption, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, window, reinterpret_cast<HMENU>(INT_PTR(id)), nullptr, nullptr);
        };
        g_head = make(L"STATIC", L"Build the game from your own copy", SS_NOPREFIX, IdHead);
        g_label = make(L"STATIC", L"Choose the .iso image of your disc: The Mark of Kri, USA version (SCUS-97140). It is only read, never changed or sent "
                                  L"anywhere. SCUS_971.40 from the disc is enough to build, but not to play.", SS_NOPREFIX, IdLabel);
        g_path = make(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, IdPath);
        SendMessageW(g_path, EM_SETLIMITTEXT, 32767, 0);
        g_browse = make(L"BUTTON", L"Browse...", WS_TABSTOP, IdBrowse);
        g_shortcut = make(L"BUTTON", L"Make a desktop shortcut once the game is built", WS_TABSTOP | BS_AUTOCHECKBOX, IdShortcut);
        // Offered at first; after that, what was chosen. One that was made and then deleted is not offered again by itself.
        const std::wstring chosen = shortcutValue(L"state");
        SendMessageW(g_shortcut, BM_SETCHECK, chosen.empty() || chosen == L"wanted" ? BST_CHECKED : BST_UNCHECKED, 0);
        g_step = make(L"STATIC", L"Ready", SS_NOPREFIX, IdStep);
        g_bar = make(PROGRESS_CLASSW, L"", 0, IdBar);
        SetWindowTheme(g_bar, L"", L""); // the themed bar has fixed colours
        SetWindowLongPtrW(g_bar, GWL_EXSTYLE, GetWindowLongPtrW(g_bar, GWL_EXSTYLE) & ~LONG_PTR(WS_EX_STATICEDGE | WS_EX_CLIENTEDGE));
        SendMessageW(g_bar, PBM_SETBKCOLOR, 0, kField);
        SendMessageW(g_bar, PBM_SETBARCOLOR, 0, kDeep);
        g_text = make(L"STATIC", L"Building happens once and can take a while. You can keep using the PC.", SS_NOPREFIX, IdText);
        g_note = make(L"STATIC", L"", SS_NOPREFIX, IdNote);
        g_logButton = make(L"BUTTON", L"Open log", WS_TABSTOP, IdLog);
        g_build = make(L"BUTTON", L"Build", WS_TABSTOP | BS_DEFPUSHBUTTON, IdBuild);
        g_play = make(L"BUTTON", L"Play", WS_TABSTOP, IdPlay);
        DragAcceptFiles(window, TRUE);
        makeFonts();
        layout();
        g_playable = GetFileAttributesW((g_root + L"app\\mok_game.dll").c_str()) != INVALID_FILE_ATTRIBUTES;
        showState();
    }

    LRESULT CALLBACK proc(HWND window, UINT message, WPARAM w, LPARAM l)
    {
        switch (message)
        {
        case WM_CREATE:
            create(window);
            return 0;
        case WM_SIZE:
            layout();
            return 0;
        case WM_DPICHANGED:
        {
            const RECT *r = reinterpret_cast<const RECT *>(l);
            SetWindowPos(window, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            makeFonts();
            layout();
            return 0;
        }
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLOREDIT:
        {
            const HDC dc = reinterpret_cast<HDC>(w);
            const HWND control = reinterpret_cast<HWND>(l);
            const bool field = control == g_path; // disabled, it comes as a static
            SetTextColor(dc, control == g_head ? kCyan : control == g_step && g_failed ? kBad : control == g_label ? kDim : kPale);
            SetBkColor(dc, field ? kField : kMist);
            return reinterpret_cast<LRESULT>(field ? g_field : g_mist);
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
        {
            PAINTSTRUCT ps;
            paint(BeginPaint(window, &ps));
            EndPaint(window, &ps);
            return 0;
        }
        case WM_NOTIFY:
            if (const auto *n = reinterpret_cast<const NMHDR *>(l); n->code == NM_CUSTOMDRAW && n->hwndFrom != g_bar)
                return drawButton(*reinterpret_cast<const NMCUSTOMDRAW *>(l));
            break;
        case WM_DROPFILES:
        {
            wchar_t file[32768];
            if (!g_running && DragQueryFileW(reinterpret_cast<HDROP>(w), 0, file, ARRAYSIZE(file)))
                SetWindowTextW(g_path, file);
            DragFinish(reinterpret_cast<HDROP>(w));
            return 0;
        }
        case WM_COMMAND:
            switch (LOWORD(w))
            {
            case IdPath:
                if (HIWORD(w) == EN_CHANGE)
                    showState();
                break;
            case IdBrowse:
                browse();
                break;
            case IdBuild:
                g_running ? stop() : start();
                break;
            case IdPlay:
                open(g_root + L"app\\MarkOfKriLauncher.exe");
                DestroyWindow(window);
                break;
            case IdLog:
                ShellExecuteW(window, L"open", L"notepad.exe", quoted(g_logFile).c_str(), nullptr, SW_SHOWNORMAL);
                break;
            }
            return 0;
        case kMsgLine:
        {
            std::string *line = reinterpret_cast<std::string *>(l);
            onLine(*line);
            delete line;
            return 0;
        }
        case kMsgEnd:
            onEnd(DWORD(w));
            return 0;
        case WM_CLOSE:
            if (g_running)
            {
                g_closing = true;
                stop();
                return 0;
            }
            break;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(window, message, w, l);
    }
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int)
{
    int result = 0;
    if (moksetup::run(instance, result))
        return result;
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), DWORD(path.size())));
    g_root = path.substr(0, path.find_last_of(L'\\') + 1);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g_taskbar));
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&controls);
    g_mist = CreateSolidBrush(kMist);
    g_field = CreateSolidBrush(kField);
    if (const HRSRC font = FindResourceW(nullptr, MAKEINTRESOURCEW(101), RT_RCDATA))
    {
        DWORD count = 0;
        AddFontMemResourceEx(LockResource(LoadResource(nullptr, font)), SizeofResource(nullptr, font), nullptr, &count); // this program only
    }
    int argCount = 0;
    std::wstring source;
    if (LPWSTR *args = CommandLineToArgvW(GetCommandLineW(), &argCount))
    {
        for (int i = 1; i < argCount; ++i)
        {
            if (std::wstring(args[i]) == L"--test")
                g_test = true;
            else if (std::wstring(args[i]) == L"--source" && i + 1 < argCount)
                source = args[++i];
        }
        LocalFree(args);
    }
    WNDCLASSW c{};
    c.lpfnWndProc = proc;
    c.hInstance = instance;
    c.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    c.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));
    c.lpszClassName = L"MokSetup";
    RegisterClassW(&c);
    const int dpi = GetDpiForSystem();
    const int width = MulDiv(700, dpi, 96), height = MulDiv(560, dpi, 96);
    HWND window = CreateWindowExW(WS_EX_CONTROLPARENT | (g_test ? WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW : 0), c.lpszClassName, L"Mark of Kri setup",
                                  WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN, g_test ? -30000 : CW_USEDEFAULT,
                                  g_test ? -30000 : CW_USEDEFAULT, width, height, nullptr, nullptr, instance, nullptr);
    // The window may have opened on a screen with another scaling than the main one.
    SetWindowPos(window, nullptr, 0, 0, px(700), px(560), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(window, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
    SetWindowTextW(g_path, source.c_str());
    ShowWindow(window, g_test ? SW_SHOWNOACTIVATE : SW_SHOWNORMAL);
    for (MSG m; GetMessageW(&m, nullptr, 0, 0) > 0;)
        if (!IsDialogMessageW(window, &m))
        {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    return 0;
}
