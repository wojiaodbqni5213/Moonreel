#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""CPZ5 header 解析 + checksum + index MD5 验证（移植自 GARbro CpzHeader.cs）"""
import struct, hashlib, sys

INIT_CHECKSUM = 0x923A564C

def u32(b, o): return struct.unpack_from('<I', b, o)[0]
def i32(b, o): return struct.unpack_from('<i', b, o)[0]

def checksum(data, index, length, crc):
    dwords = length // 4
    for i in range(dwords):
        crc = (crc + u32(data, index + i * 4)) & 0xFFFFFFFF
    index += length & ~3
    for i in range(length & 3):
        crc = (crc + data[index + i]) & 0xFFFFFFFF
    return crc

def parse(path):
    d = open(path, 'rb').read()
    ver = d[3] - ord('0')
    h = d[:0x40]
    print(f"\n=== {path}  ver={ver}  size={len(d)}")
    p = {
        'DirCount':        (-0x1C5AC27 if ver < 6 else -0x1C5AC26) ^ i32(h, 4),
        'DirEntriesSize':  (0x37F298E7 if ver < 6 else 0x37F298E8) ^ i32(h, 8),
        'FileEntriesSize': (0x7A6F3A2C if ver < 6 else 0x7A6F3A2D) ^ i32(h, 0x0C),
        'MasterKey':       (0xAE7D39BF if ver < 6 else 0xAE7D39B7) ^ u32(h, 0x30),
        'IsEncrypted':     (0xFB73A955 if ver < 6 else 0xFB73A956) ^ u32(h, 0x34),
        'Checksum':        u32(h, 0x3C),
    }
    print("   DirCount       =", p['DirCount'])
    print("   DirEntriesSize =", p['DirEntriesSize'])
    print("   FileEntriesSize=", p['FileEntriesSize'])
    print("   MasterKey      = 0x%08X" % p['MasterKey'])
    print("   IsEncrypted    = 0x%08X (%s)" % (p['IsEncrypted'], bool(p['IsEncrypted'])))
    calc = checksum(h, 0, 0x3C, INIT_CHECKSUM)
    print("   Checksum       = 0x%08X  calc=0x%08X  %s" % (p['Checksum'], calc, "OK" if calc == p['Checksum'] else "MISMATCH"))
    idx_md5 = h[0x10:0x20]
    off, size = 0x40, p['DirEntriesSize'] + p['FileEntriesSize']
    index = d[off:off + size]
    real = hashlib.md5(index).digest()
    print("   Index          = off=0x%X size=%d (%d bytes read)" % (off, size, len(index)))
    print("   IndexMd5       = %s" % idx_md5.hex())
    print("   md5(index)     = %s  %s" % (real.hex(), "OK" if real == idx_md5 else "MISMATCH"))
    return p, index

for f in sys.argv[1:]:
    parse(f)
