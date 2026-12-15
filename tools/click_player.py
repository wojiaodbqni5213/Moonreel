# 在 vgplayer 窗口内模拟一次鼠标左键点击（ctypes，无第三方依赖）
# 用法: python tools/click_player.py [x_frac y_frac]  例如 0.5 0.5 表示窗口中心
import ctypes
import sys
import time
from ctypes import wintypes

user32 = ctypes.windll.user32
user32.SetProcessDPIAware()
hwnd = user32.FindWindowW("VGEmuPlayer", None)
if not hwnd:
    print("window not found")
    sys.exit(1)
pt = wintypes.POINT(0, 0)
user32.ClientToScreen(hwnd, ctypes.byref(pt))
rc = wintypes.RECT()
user32.GetClientRect(hwnd, ctypes.byref(rc))
fx = float(sys.argv[1]) if len(sys.argv) > 1 else 0.5
fy = float(sys.argv[2]) if len(sys.argv) > 2 else 0.5
cx = pt.x + int((rc.right - rc.left) * fx)
cy = pt.y + int((rc.bottom - rc.top) * fy)
user32.SetCursorPos(cx, cy)
time.sleep(0.1)
# 触发 WM_MOUSEMOVE（相对移动 1px 再回来）
user32.mouse_event(0x0001, 1, 0, 0, 0)
user32.mouse_event(0x0001, -1, 0, 0, 0)
time.sleep(0.1)
user32.mouse_event(0x0002, 0, 0, 0, 0)  # LEFTDOWN
time.sleep(0.08)
user32.mouse_event(0x0004, 0, 0, 0, 0)  # LEFTUP
print("clicked at", cx, cy)
