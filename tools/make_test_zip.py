# 构造“老式 Windows 打包”的测试 zip：文件名原始字节用 CP932(Shift-JIS)，不置 UTF-8 标志位，store 不压缩
# 用途：验证 VGEmu zip 模块的 CP932 名称解码、外壳目录识别、__MACOSX/不安全路径过滤
# 用法: python tools/make_test_zip.py <out.zip> <sample_game_dir>
import os
import struct
import sys
import zlib
from datetime import datetime


def dos_time(dt):
    t = (dt.hour << 11) | (dt.minute << 5) | (dt.second // 2)
    d = ((dt.year - 1980) << 9) | (dt.month << 5) | dt.day
    return t, d


def main():
    out_zip = sys.argv[1]
    game_dir = sys.argv[2]
    entries = []  # (name_str, data or None for dir, encoding)
    # 日文外壳目录 + 真实游戏包（CP932 名称，不置 0x800）
    entries.append(("ハピメア/", None, "cp932"))
    entries.append(("ハピメア/data/", None, "cp932"))
    entries.append(("ハピメア/data/pack/", None, "cp932"))
    for rel in ("data/pack/ps.cpz", "data/pack/script.cpz"):
        p = os.path.join(game_dir, rel)
        with open(p, "rb") as f:
            data = f.read()
        name = "ハピメア/" + rel
        entries.append((name, data, "cp932"))
    # 额外：UTF-8 名称的普通文件（置 0x800）
    entries.append(("ハピメア/readme_说明.txt", "说明：测试 UTF-8 名称".encode("utf-8"), "utf8"))
    # 垃圾与恶意路径
    entries.append(("__MACOSX/._junk", b"junk", "ascii"))
    entries.append(("../evil.txt", b"evil", "ascii"))
    entries.append(("ハピメア/.DS_Store", b"ds", "cp932"))

    now = datetime.now()
    dtime, ddate = dos_time(now)
    body = bytearray()
    central = bytearray()
    for name, data, enc in entries:
        is_dir = data is None
        if is_dir and not name.endswith("/"):
            name += "/"
        raw_name = name.encode(enc)
        flags = 0x800 if enc == "utf8" else 0
        payload = b"" if is_dir else data
        crc = zlib.crc32(payload) & 0xFFFFFFFF
        method = 0
        local_ofs = len(body)
        body += struct.pack(
            "<IHHHHHIIIHH", 0x04034B50, 20, flags, method, dtime, ddate, crc,
            len(payload), len(payload), len(raw_name), 0)
        body += raw_name
        body += payload
        central += struct.pack(
            "<IHHHHHHIIIHHHHHII", 0x02014B50, 20, 20, flags, method, dtime, ddate, crc,
            len(payload), len(payload), len(raw_name), 0, 0, 0, 0, 0, local_ofs)
        central += raw_name
    cd_ofs = len(body)
    body += central
    body += struct.pack("<IHHHHIIH", 0x06054B50, 0, 0, len(entries), len(entries), len(central), cd_ofs, 0)
    with open(out_zip, "wb") as f:
        f.write(body)
    print("wrote %s entries=%d size=%d" % (out_zip, len(entries), len(body)))


if __name__ == "__main__":
    main()
