#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""RAR5 头解析：列出条目名/大小/编码，不做解压。iOS 端将用 unrar，这里只做规格确认。"""
import struct, sys, mmap

def vint(b, o):
    v = 0; sh = 0
    while True:
        x = b[o]; o += 1
        v |= (x & 0x7F) << sh
        if not (x & 0x80):
            break
        sh += 7
    return v, o

def main(path, limit=None):
    f = open(path, 'rb')
    mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
    sig = mm[:8]
    print("sig:", sig.hex(), "-> RAR5" if sig == b'Rar!\x1a\x07\x01\x00' else "-> 非 RAR5")
    o = 8
    total = 0
    rows = []
    while o < len(mm) - 7:
        crc, = struct.unpack_from('<I', mm, o); o += 4
        hstart = o
        hsize, o = vint(mm, o)
        hend = hstart + hsize
        if hsize <= 0 or hend > len(mm):
            break
        htype, o = vint(mm, o)
        hflags, o = vint(mm, o)
        extra = 0; data = 0
        if hflags & 0x1:
            extra, o = vint(mm, o)
        if hflags & 0x2:
            data, o = vint(mm, o)
        if htype == 1:
            print("MAIN block, flags=0x%X" % hflags)
        elif htype == 4:
            print("!! 加密头（文件列表加密），需要密码")
            break
        elif htype == 5:
            print("END block")
            break
        elif htype in (2, 3):
            fflags, o = vint(mm, o)
            unp, o = vint(mm, o)
            attr, o = vint(mm, o)
            if fflags & 0x2:
                o += 4
            if fflags & 0x4:
                o += 4
            comp, o = vint(mm, o)
            host, o = vint(mm, o)
            nlen, o = vint(mm, o)
            raw = bytes(mm[o:o + nlen])
            try:
                name = raw.decode('utf-8')
                enc = 'utf-8'
            except UnicodeDecodeError:
                try:
                    name = raw.decode('cp932')
                    enc = 'cp932'
                except UnicodeDecodeError:
                    name = raw.decode('gbk', 'replace')
                    enc = 'gbk?'
            isdir = bool(attr & 0x10) if host == 0 else False
            rows.append((name, unp, enc, isdir))
            total += 1
            if limit and len(rows) >= limit:
                break
            o = hend + data
            continue
        o = hend + data
    print(f"\n共扫描到 {total} 个条目")
    for name, unp, enc, isdir in rows[:60]:
        t = "DIR " if isdir else "    "
        print(f"  {t}{name[:70]:<70} {unp:>12} {enc}")
    mm.close(); f.close()

if __name__ == '__main__':
    main(sys.argv[1], int(sys.argv[2]) if len(sys.argv) > 2 else None)
