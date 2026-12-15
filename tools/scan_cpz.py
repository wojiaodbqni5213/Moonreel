#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""CPZ5 结构扫描：熵、压缩魔数、单字节 XOR 暴力、恒定字节位置。"""
import sys, math, os
from collections import Counter


def ent(b):
    if not b:
        return 0.0
    c = Counter(b)
    n = len(b)
    return -sum((v / n) * math.log2(v / n) for v in c.values())


MAGICS = {
    "zlib-9c": b"\x78\x9c",
    "zlib-da": b"\x78\xda",
    "zlib-01": b"\x78\x01",
    "lzma": b"\x5d\x00\x00",
    "gzip": b"\x1f\x8b\x08",
    "lz4": b"\x04\x22\x4d\x18",
    "zstd": b"\x28\xb5\x2f\xfd",
    "bzip2": b"BZh",
    "png": b"\x89PNG",
    "ogg": b"OggS",
    "riff": b"RIFF",
}


def main(files):
    heads = {}
    for f in files:
        d = open(f, "rb").read()
        name = os.path.basename(f)
        body = d[12:]
        print(f"== {name}  size={len(d)}  head-{len(d[:12])}={d[:4]!r}  ent(body0-64k)={ent(body[:65536]):.3f}")
        for k, m in MAGICS.items():
            i = d.find(m, 12)
            if i >= 0:
                # 验证能不能解
                ok = ""
                if m.startswith(b"\x78"):
                    try:
                        zlib_out = __import__("zlib").decompressobj().decompress(d[i:])
                        ok = f" (inflate ok, {len(zlib_out)}B)"
                    except Exception as e:
                        ok = f" (inflate fail: {type(e).__name__})"
                print(f"   magic {k} at 0x{i:X}{ok}")
        # 单字节 XOR 找 zlib 头
        hits = []
        for off in range(0x0C, min(len(d), 0x100)):
            for k in range(1, 256):
                if d[off] ^ k == 0x78 and off + 1 < len(d) and (d[off + 1] ^ k) in (0x9C, 0xDA, 0x01):
                    hits.append(f"0x{off:X}^0x{k:02X}")
        if hits:
            print(f"   xor-zlib hits: {hits[:8]}")
        heads[name] = d[:64]

    # 恒定字节位置
    if len(heads) > 1:
        n = min(len(h) for h in heads.values())
        same = [i for i in range(n) if len({h[i] for h in heads.values()}) == 1]
        print("\n== 所有包头部完全相同的字节偏移 ==")
        print("   " + ", ".join(f"0x{i:02X}" for i in same))


if __name__ == "__main__":
    main(sys.argv[1:])
