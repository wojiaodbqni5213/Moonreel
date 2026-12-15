#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""RAR5 加密头：解析 KDF 参数 -> 验证密码 -> AES-256-CBC 解密头部 -> 列出条目"""
import struct, sys, mmap, hashlib
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes


def vint(b, o):
    v = 0; sh = 0
    while True:
        x = b[o]; o += 1
        v |= (x & 0x7F) << sh
        if not (x & 0x80):
            break
        sh += 7
    return v & 0xFFFFFFFF, o


def parse_blocks(buf, label="", limit=200):
    o = 0
    out = []
    while o < len(buf) - 7 and len(out) < limit:
        try:
            hstart = o + 4
            hsize, p = vint(buf, hstart)
            hend = hstart + hsize
            if hsize <= 0 or hend > len(buf):
                break
            p2 = p
            htype, p2 = vint(buf, p2)
            hflags, p2 = vint(buf, p2)
            extra = data = 0
            if hflags & 1:
                extra, p2 = vint(buf, p2)
            if hflags & 2:
                data, p2 = vint(buf, p2)
            if htype in (2, 3):
                fflags, p2 = vint(buf, p2)
                unp, p2 = vint(buf, p2)
                attr, p2 = vint(buf, p2)
                if fflags & 0x2:
                    p2 += 4
                if fflags & 0x4:
                    p2 += 4
                comp, p2 = vint(buf, p2)
                host, p2 = vint(buf, p2)
                nlen, p2 = vint(buf, p2)
                raw = bytes(buf[p2:p2 + nlen])
                try:
                    name = raw.decode('utf-8'); enc = 'utf-8'
                except UnicodeDecodeError:
                    try:
                        name = raw.decode('cp932'); enc = 'cp932'
                    except UnicodeDecodeError:
                        name = raw.decode('gbk', 'replace'); enc = 'gbk?'
                out.append((name, unp, enc, bool(attr & 0x10), htype))
                if data:
                    o = hend + data
                else:
                    o = hend
                continue
            if htype == 5:
                out.append(("<<END>>", 0, "-", False, 5))
                break
            o = hend + data
        except Exception:
            break
    print(f"--- {label}: {len(out)} blocks ---")
    for name, unp, enc, isdir, t in out:
        tag = "DIR" if isdir else ("SVC" if t == 3 else "   ")
        print(f"  {tag} {name[:72]:<72} {unp:>12} {enc}")
    return out


def main(path, pwd):
    f = open(path, 'rb')
    mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
    print("sig", mm[:8].hex())
    o = 8
    dec_start = None
    while o < len(mm) - 7:
        hstart = o + 4
        hsize, p = vint(mm, hstart)
        hend = hstart + hsize
        p2 = p
        htype, p2 = vint(mm, p2)
        hflags, p2 = vint(mm, p2)
        extra = data = 0
        if hflags & 1:
            extra, p2 = vint(mm, p2)
        if hflags & 2:
            data, p2 = vint(mm, p2)
        print(f"block type={htype} hsize={hsize} flags=0x{hflags:X} at 0x{o:X}")
        if htype == 4:
            ver, p3 = vint(mm, p2)
            cflags, p3 = vint(mm, p3)
            lg2 = None
            if cflags & 1:
                lg2 = mm[p3]; p3 += 1
            salt = bytes(mm[p3:p3 + 16]); p3 += 16
            iv = bytes(mm[p3:p3 + 16]); p3 += 16
            psw = b''
            if cflags & 1:
                psw = bytes(mm[p3:p3 + 8]); p3 += 8
            print(f"  CRYPT ver={ver} flags=0x{cflags:X} lg2={lg2}")
            print(f"  salt={salt.hex()}")
            print(f"  iv  ={iv.hex()}")
            print(f"  pswcheck={psw.hex()}")
            iters = 1 << (lg2 if lg2 is not None else 0)
            key = hashlib.pbkdf2_hmac('sha256', pwd.encode('utf-8'), salt, max(iters, 1), 32)
            calc = hashlib.sha256(key + salt).digest()[:8]
            ok = calc == psw
            print(f"  passkey={key.hex()}")
            print(f"  calc pswcheck={calc.hex()}  -> {'密码正确' if ok else '密码不对'}")
            if not ok:
                return
            dec_start = hend
            break
        o = hend + (data if hflags & 2 else 0)

    if dec_start is None:
        print("没有加密头")
        return
    # 只解密前面一段（文件名都在前面），CBC 必须从头开始
    n = min(len(mm) - dec_start, 1 << 21)
    n -= n % 16
    ct = bytes(mm[dec_start:dec_start + n])
    dec = Cipher(algorithms.AES(key), modes.CBC(iv)).decryptor()
    plain = dec.update(ct) + dec.finalize()
    parse_blocks(plain, "解密后的头部流")


if __name__ == '__main__':
    main(sys.argv[1], sys.argv[2])
