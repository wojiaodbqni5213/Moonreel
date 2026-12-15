# 截取 vgplayer 窗口区域到 BMP（ctypes + GDI）
# 用法: python tools/shot_player.py out.bmp
import ctypes
import struct
import sys
from ctypes import wintypes

user32 = ctypes.windll.user32
gdi32 = ctypes.windll.gdi32
user32.SetProcessDPIAware()
hwnd = user32.FindWindowW("VGEmuPlayer", None)
if not hwnd:
    print("window not found")
    sys.exit(1)
rc = wintypes.RECT()
user32.GetWindowRect(hwnd, ctypes.byref(rc))
x0, y0 = rc.left, rc.top
w, h = rc.right - rc.left, rc.bottom - rc.top
hdc = user32.GetDC(0)
memdc = gdi32.CreateCompatibleDC(hdc)
bmp = gdi32.CreateCompatibleBitmap(hdc, w, h)
gdi32.SelectObject(memdc, bmp)
gdi32.BitBlt(memdc, 0, 0, w, h, hdc, x0, y0, 0x00CC0020)


class BITMAPINFOHEADER(ctypes.Structure):
    _fields_ = [
        ("biSize", wintypes.DWORD), ("biWidth", wintypes.LONG), ("biHeight", wintypes.LONG),
        ("biPlanes", wintypes.WORD), ("biBitCount", wintypes.WORD), ("biCompression", wintypes.DWORD),
        ("biSizeImage", wintypes.DWORD), ("biXPelsPerMeter", wintypes.LONG), ("biYPelsPerMeter", wintypes.LONG),
        ("biClrUsed", wintypes.DWORD), ("biClrImportant", wintypes.DWORD),
    ]


bi = BITMAPINFOHEADER()
bi.biSize = ctypes.sizeof(BITMAPINFOHEADER)
bi.biWidth = w
bi.biHeight = h
bi.biPlanes = 1
bi.biBitCount = 32
bi.biCompression = 0
buf = ctypes.create_string_buffer(w * h * 4)
gdi32.GetDIBits(memdc, bmp, 0, h, buf, ctypes.byref(bi), 0)
out = sys.argv[1] if len(sys.argv) > 1 else "player.bmp"
with open(out, "wb") as f:
    f.write(b"BM" + struct.pack("<IHHI", 14 + 40 + len(buf.raw), 0, 0, 54))
    f.write(bytes(bi))
    f.write(buf.raw)
gdi32.DeleteObject(bmp)
gdi32.DeleteDC(memdc)
user32.ReleaseDC(0, hdc)
print("saved %s %dx%d" % (out, w, h))
