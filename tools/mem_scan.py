#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""在 cmvs64.exe 的内存里找 CPZ5 解密后的目录表（dir 表结构 + "root"）"""
import ctypes, ctypes.wintypes as w, struct, sys, subprocess

k32 = ctypes.WinDLL('kernel32', use_last_error=True)

PROCESS_VM_READ = 0x0010
PROCESS_QUERY_INFORMATION = 0x0400
MEM_COMMIT = 0x1000
PAGE_GUARD = 0x100
PAGE_NOACCESS = 0x01


class MBI(ctypes.Structure):
    _fields_ = [("BaseAddress", ctypes.c_ulonglong),
                ("AllocationBase", ctypes.c_ulonglong),
                ("AllocationProtect", w.DWORD),
                ("__a1", w.DWORD),
                ("RegionSize", ctypes.c_ulonglong),
                ("State", w.DWORD),
                ("Protect", w.DWORD),
                ("Type", w.DWORD),
                ("__a2", w.DWORD)]


def find_pid(name):
    out = subprocess.run(['tasklist', '/FI', f'IMAGENAME eq {name}', '/FO', 'CSV', '/NH'],
                         capture_output=True, text=True, encoding='gbk', errors='replace').stdout
    for line in out.splitlines():
        parts = [p.strip('"') for p in line.split('","')]
        if len(parts) >= 2 and parts[0].lower() == name.lower():
            return int(parts[1])
    return 0


def main():
    name = sys.argv[1] if len(sys.argv) > 1 else 'cmvs64.exe'
    pid = find_pid(name)
    if not pid:
        print(f"没找到 {name} 进程，先把游戏开起来")
        return
    print(f"pid = {pid}")

    h = k32.OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, False, pid)
    if not h:
        print("OpenProcess 失败:", ctypes.get_last_error())
        return

    addr = 0
    mbi = MBI()
    total = 0
    hits = []
    pat_root = b'root\x00'
    buf = ctypes.create_string_buffer(1 << 20)

    while k32.VirtualQueryEx(ctypes.c_void_p(h), ctypes.c_void_p(addr),
                             ctypes.byref(mbi), ctypes.sizeof(mbi)):
        base = mbi.BaseAddress
        size = mbi.RegionSize
        if (mbi.State == MEM_COMMIT and not (mbi.Protect & PAGE_GUARD)
                and not (mbi.Protect & PAGE_NOACCESS) and size < (1 << 30)):
            off = 0
            while off < size:
                chunk = min(1 << 20, size - off)
                read = ctypes.c_size_t(0)
                ok = k32.ReadProcessMemory(ctypes.c_void_p(h),
                                           ctypes.c_void_p(base + off),
                                           buf, chunk, ctypes.byref(read))
                if ok and read.value:
                    data = buf.raw[:read.value]
                    total += read.value
                    pos = 0
                    while True:
                        j = data.find(pat_root, pos)
                        if j < 0:
                            break
                        pos = j + 1
                        if j < 0x10:
                            continue
                        head = data[j - 0x10:j + 0x08]
                        ds = struct.unpack_from('<i', head, 0)[0]
                        fc = struct.unpack_from('<i', head, 4)[0]
                        eo = struct.unpack_from('<i', head, 8)[0]
                        dk = struct.unpack_from('<I', head, 0xC)[0]
                        if 0x10 <= ds <= 0x200 and 0 <= fc <= 0x1000 and 0 <= eo < 0x10000:
                            hits.append((base + off + j - 0x10, ds, fc, eo, dk, head.hex()))
                off += chunk
        nxt = base + size
        if nxt <= addr:
            break
        addr = nxt

    print(f"扫过 {total/1048576:.1f} MB，命中 {len(hits)} 处")
    for a, ds, fc, eo, dk, hx in hits[:20]:
        print(f"  0x{a:X}  dir_size={ds} files={fc} ent_off={eo} key=0x{dk:08X}")
        print(f"     {hx}")
    if hits:
        best = hits[0]
        with open(r'G:\VGEmu\out\dir_hit.bin', 'wb') as f:
            f.write(bytes.fromhex(best[5]))
        print("已把第一处命中存到 G:\\VGEmu\\out\\dir_hit.bin")

    k32.CloseHandle(ctypes.c_void_p(h))


if __name__ == '__main__':
    main()
