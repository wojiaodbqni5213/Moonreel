#!/usr/bin/env python3
# 与 core/tests/test_core.cpp 的 FNV-1a 64 哈希对齐：输出 "OK w h alpha hash"
import sys, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import pb3_decode as P

def fnv1a(b):
    h = 1469598103934665603
    for x in b:
        h ^= x
        h = (h * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return h

def main():
    for path in sys.argv[1:]:
        data = open(path, 'rb').read()
        loader = P.make_dir_loader(os.path.dirname(os.path.abspath(path)))
        w, h, buf, alpha = P.decode_pb3(data, loader)
        print(f"OK {w} {h} {1 if alpha else 0} {fnv1a(buf):016x}")

if __name__ == '__main__':
    main()
