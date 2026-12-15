#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""从已运行的进程里 dump 一段内存"""
import ctypes, ctypes.wintypes as w, sys, subprocess

k32 = ctypes.WinDLL('kernel32', use_last_error=True)
PROCESS_VM_READ = 0x0010
PROCESS_QUERY_INFORMATION = 0x0400


def find_pid(name):
    out = subprocess.run(['tasklist', '/FI', f'IMAGENAME eq {name}', '/FO', 'CSV', '/NH'],
                         capture_output=True, text=True, encoding='gbk', errors='replace').stdout
    for line in out.splitlines():
        parts = [p.strip('"') for p in line.split('","')]
        if len(parts) >= 2 and parts[0].lower() == name.lower():
            return int(parts[1])
    return 0


def main():
    name = sys.argv[1]
    addr = int(sys.argv[2], 16)
    size = int(sys.argv[3], 16) if len(sys.argv) > 3 else 0x1000
    out = sys.argv[4] if len(sys.argv) > 4 else r'G:\VGEmu\out\dump.bin'
    pid = find_pid(name)
    h = k32.OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, False, pid)
    if not h:
        print("OpenProcess failed", ctypes.get_last_error()); return
    buf = ctypes.create_string_buffer(size)
    read = ctypes.c_size_t(0)
    ok = k32.ReadProcessMemory(ctypes.c_void_p(h), ctypes.c_void_p(addr), buf, size, ctypes.byref(read))
    print("ok=", bool(ok), "read=", read.value)
    data = buf.raw[:read.value]
    open(out, 'wb').write(data)
    print("saved", out, len(data), "bytes")
    for i in range(0, min(len(data), 512), 16):
        row = data[i:i + 16]
        hexs = ' '.join('%02x' % b for b in row)
        asc = ''.join(chr(b) if 32 <= b < 127 else '.' for b in row)
        print(f"{addr+i:08X}  {hexs:<48} {asc}")
    k32.CloseHandle(ctypes.c_void_p(h))


if __name__ == '__main__':
    main()
