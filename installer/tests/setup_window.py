"""Drives MokSetup.exe --test, whose window stays off the screen: the tests press its buttons and read its texts by messages."""
import ctypes
import struct
import subprocess
import time
from ctypes import wintypes as w
from pathlib import Path

user, gdi = ctypes.WinDLL('user32'), ctypes.WinDLL('gdi32')
user.SendMessageW.argtypes = [w.HWND, w.UINT, ctypes.c_size_t, ctypes.c_void_p]
user.SendMessageW.restype = ctypes.c_ssize_t
user.GetDlgItem.argtypes, user.GetDlgItem.restype = [w.HWND, ctypes.c_int], w.HWND
user.PostMessageW.argtypes = [w.HWND, w.UINT, ctypes.c_size_t, ctypes.c_ssize_t]
for f in (user.GetDC, gdi.CreateCompatibleDC, gdi.CreateCompatibleBitmap, gdi.SelectObject):
    f.restype = ctypes.c_void_p
user.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))  # real pixels in picture()
PATH, BROWSE, BUILD, PLAY, LOG, BAR, STEP, TEXT, HEAD, LABEL, NOTE, SHORTCUT = range(100, 112)


class Window:
    def __init__(self, exe, *args, env=None):
        self.process = subprocess.Popen([str(exe), '--test', *map(str, args)], env=env)
        self.hwnd = None
        end = time.time() + 15
        while not self.hwnd and time.time() < end:
            time.sleep(0.05)
            self.hwnd = self.find()
        assert self.hwnd, 'the window did not come'

    def find(self):
        found = []

        @ctypes.WINFUNCTYPE(w.BOOL, w.HWND, w.LPARAM)
        def each(hwnd, _):
            pid, name = w.DWORD(), ctypes.create_unicode_buffer(64)
            user.GetWindowThreadProcessId(w.HWND(hwnd), ctypes.byref(pid))
            user.GetClassNameW(w.HWND(hwnd), name, 64)
            if pid.value == self.process.pid and name.value == 'MokSetup':
                found.append(hwnd)
            return True
        user.EnumWindows(each, 0)
        return found[0] if found else None

    def text(self, item):
        buffer = ctypes.create_unicode_buffer(4096)
        user.SendMessageW(user.GetDlgItem(self.hwnd, item), 0x000D, 4096, buffer)  # WM_GETTEXT
        return buffer.value

    def type(self, item, text):
        user.SendMessageW(user.GetDlgItem(self.hwnd, item), 0x000C, 0, ctypes.c_wchar_p(text))  # WM_SETTEXT

    def press(self, item):
        user.SendMessageW(user.GetDlgItem(self.hwnd, item), 0x00F5, 0, None)  # BM_CLICK

    def checked(self, item):
        return user.SendMessageW(user.GetDlgItem(self.hwnd, item), 0x00F0, 0, None) == 1

    def enabled(self, item):
        return bool(user.IsWindowEnabled(w.HWND(user.GetDlgItem(self.hwnd, item))))

    def bar(self):
        return user.SendMessageW(user.GetDlgItem(self.hwnd, BAR), 0x0408, 0, None)  # PBM_GETPOS

    def wait(self, condition, seconds):
        end = time.time() + seconds
        while time.time() < end:
            if condition():
                return True
            time.sleep(0.1)
        return False

    def close(self):
        user.PostMessageW(self.hwnd, 0x0010, 0, 0)  # WM_CLOSE
        return self.process.wait(20)

    def picture(self, file):
        r = w.RECT()
        user.GetWindowRect(w.HWND(self.hwnd), ctypes.byref(r))
        width, height = r.right - r.left, r.bottom - r.top
        screen = ctypes.c_void_p(user.GetDC(None))
        dc = ctypes.c_void_p(gdi.CreateCompatibleDC(screen))
        bitmap = ctypes.c_void_p(gdi.CreateCompatibleBitmap(screen, width, height))
        gdi.SelectObject(dc, bitmap)
        user.PrintWindow(w.HWND(self.hwnd), dc, 2)
        head = struct.pack('<IiiHHIIiiII', 40, width, height, 1, 32, 0, 0, 0, 0, 0, 0)
        pixels = ctypes.create_string_buffer(width * height * 4)
        gdi.GetDIBits(dc, bitmap, 0, height, pixels, ctypes.create_string_buffer(head, 64), 0)
        Path(file).write_bytes(b'BM' + struct.pack('<IHHI', 54 + len(pixels), 0, 0, 54) + head + pixels.raw)
        gdi.DeleteObject(bitmap), gdi.DeleteDC(dc), user.ReleaseDC(None, screen)
