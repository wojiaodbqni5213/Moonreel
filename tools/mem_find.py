#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""在进程内存里搜指定字节序列，报告地址和上下文"""
import ctypes, ctypes.wintypes as w, sys, subprocess, struct

k32 = ctypes.WinDLL('kernel32', use_last_error=True)
PROCESS_VM_READ = 0x0010
PROCESS_QUERY_INFORMATION = 0x0400
MEM_COMMIT = 0x1000
PAGE_GUARD = 0x100
PAGE_NOACCESS = 0x01


class MBI(ctypes.Structure):
    _fields_ = [("BaseAddress", ctypes.c_ulonglong), ("AllocationBase", ctypes.c_ulonglong),
                ("AllocationProtect", w.DWORD), ("__a1", w.DWORD),
                ("RegionSize", ctypes.c_ulonglong), ("State", w.DWORD),
                ("Protect", w.DWORD), ("Type", w.DWORD), ("__a2", w.DWORD)]


def find_pid(name):
    out = subprocess.run(['tasklist', '/FI', f'IMAGENAME eq {name}', '/FO', 'CSV', '/NH'],
                         capture_output=True, text=True, encoding='gbk', errors='replace').stdout
    for line in out.splitlines():
        p = [x.strip('"') for x in line.split('","')]
        if len(p) >= 2 and p[0].lower() == name.lower():
            return int(p[1])
    return 0


def main():
    name = sys.argv[1]
    pats = [(n, bytes.fromhex(h)) for n, h in (a.split('=', 1) for a in sys.argv[2:])]
    pid = find_pid(name)
    if not pid:
        print("进程不在"); return
    h = k32.OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, False, pid)
    addr = 0
    mbi = MBI()
    buf = ctypes.create_string_buffer(1 << 20)
    found = {n: [] for n, _ in pats}
    total = 0
    while k32.VirtualQueryEx(ctypes.c_void_p(h), ctypes.c_void_p(addr), ctypes.byref(mbi), ctypes.sizeof(mbi)):
        base, size = mbi.BaseAddress, mbi.RegionSize
        if (mbi.State == MEM_COMMIT and not (mbi.Protect & PAGE_GUARD)
                and not (mbi.Protect & PAGE_NOACCESS) and size < (1 << 30)):
            off = 0
            while off < size:
                chunk = min(1 << 20, size - off)
                r = ctypes.c_size_t(0)
                if k32.ReadProcessMemory(ctypes.c_void_p(h), ctypes.c_void_p(base + off), buf, chunk, ctypes.byref(r)) and r.value:
                    data = buf.raw[:r.value]
                    total += r.value
                    for n, pat in pats:
                        pos = 0
                        while True:
                            j = data.find(pat, pos)
                            if j < 0:
                                break
                            if len(found[n]) < 8:
                                found[n].append((base + off + j, data[max(0, j - 16):j + len(pat) + 16].hex()))
                            pos = j + 1
                off += chunk
        nxt = base + size
        if nxt <= addr:
            break
        addr = nxt
    print(f"扫过 {total/1048576:.1f} MB")
    for n, _ in pats:
        print(f"--- {n}: {len(found[n])} 处")
        for a, ctx in found[n]:
            print(f"    0x{a:X}  ...{ctx}...")
    k32.CloseHandle(ctypes.c_void_p(h))


if __name__ == '__main__':
    main()
