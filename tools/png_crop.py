#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""PNG 裁剪+放大工具（纯标准库）：python tools/png_crop.py in.png out.png x y w h [scale]
透明像素会合成到棋盘格背景上，便于查看图集。"""
import sys
sys.path.insert(0, __file__.rsplit('\\', 1)[0].rsplit('/', 1)[0])
from png_small import read_png, write_png


def main():
    inp, outp = sys.argv[1], sys.argv[2]
    x, y, w, h = [int(v) for v in sys.argv[3:7]]
    scale = int(sys.argv[7]) if len(sys.argv) > 7 else 1
    W, H, rows = read_png(inp)
    out = []
    for j in range(h):
        row = bytearray()
        sy = y + j
        for i in range(w):
            sx = x + i
            if 0 <= sx < W and 0 <= sy < H:
                p = rows[sy][sx * 4:sx * 4 + 4]
                r, g, b, a = p[0], p[1], p[2], p[3]
            else:
                r = g = b = 0
                a = 0
            # composite on checkerboard
            bg = 200 if ((i // 8 + j // 8) % 2 == 0) else 140
            r = (r * a + bg * (255 - a)) // 255
            g = (g * a + bg * (255 - a)) // 255
            b = (b * a + bg * (255 - a)) // 255
            px = bytes([r, g, b, 255]) * scale
            row += px
        for _ in range(scale):
            out.append(bytes(row))
    write_png(outp, w * scale, h * scale, out)
    print('%s -> %s (%dx%d)' % (inp, outp, w * scale, h * scale))


if __name__ == '__main__':
    main()
