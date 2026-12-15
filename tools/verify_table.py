import ctypes, ctypes.wintypes as w, subprocess, struct, os, importlib.util
spec = importlib.util.spec_from_file_location('cpz', r'G:\VGEmu\tools\cpz_unpack.py')
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
M = 0xFFFFFFFF
PACK = r'D:\幸福噩梦\ハピメア\data\pack'

def T(key, summand):
    t = list(range(256))
    for _ in range(256):
        a = (key >> 16) & 0xff; b = key & 0xff
        t[a], t[b] = t[b], t[a]
        a = (key >> 8) & 0xff; b = (key >> 24) & 0xff
        t[a], t[b] = t[b], t[a]
        key = (summand + (0x1A743125 * (((key >> 2) | (key << 30)) & M))) & M
    return bytes(t)

k32 = ctypes.WinDLL('kernel32')
h = k32.OpenProcess(0x0410, False, int(subprocess.run(
    ['tasklist','/FI','IMAGENAME eq cmvs32.exe','/FO','CSV','/NH'],
    capture_output=True, text=True, encoding='gbk', errors='replace').stdout.split('","')[1]))

def rd(addr, n):
    b = ctypes.create_string_buffer(n); r = ctypes.c_size_t(0)
    k32.ReadProcessMemory(ctypes.c_void_p(h), ctypes.c_void_p(addr), b, n, ctypes.byref(r))
    return b.raw[:r.value]

# 已知的 MK 命中地址（来自 inspect_struct 输出）
hits = {'bg.cpz': 0x28D2ACC, 'chip.cpz': 0x28D290C, 'script.cpz': 0x28D1E8C,
        'se.cpz': 0x28D204C, 'update.cpz': 0x28D1CCC}

for name, mk_addr in hits.items():
    this = mk_addr - 0x2C
    key = struct.unpack('<I', rd(this + 0x2C, 4))[0]
    summ = struct.unpack('<I', rd(this + 0x20, 4))[0]
    tab = rd(this + 0xB8, 256)
    perm = sorted(tab) == list(range(256))
    calc = T(key, summ)
    print(f"{name:<12} this=0x{this:X} MK=0x{key:08X} sum=0x{summ:08X} perm={perm} match={calc==tab}")
    if not perm:
        print('   first16:', tab[:16].hex())
    else:
        print('   tab :', tab[:16].hex())
        print('   calc:', calc[:16].hex())
