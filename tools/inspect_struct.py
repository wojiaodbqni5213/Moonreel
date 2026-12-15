import ctypes, ctypes.wintypes as w, sys, subprocess, struct, os, importlib.util

spec = importlib.util.spec_from_file_location('cpz', r'G:\VGEmu\tools\cpz_unpack.py')
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
PACK = r'D:\幸福噩梦\ハピメア\data\pack'
mks = {}
for f in os.listdir(PACK):
    if f.endswith('.cpz'):
        p = m.read_header(bytearray(open(os.path.join(PACK, f), 'rb').read()))
        mks[f] = p['MasterKey']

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

pid = find_pid('cmvs32.exe')
print('pid', pid)
h = k32.OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, False, pid)

def read(addr, size):
    buf = ctypes.create_string_buffer(size)
    r = ctypes.c_size_t(0)
    if k32.ReadProcessMemory(ctypes.c_void_p(h), ctypes.c_void_p(addr), buf, size, ctypes.byref(r)):
        return buf.raw[:r.value]
    return b''

# 找 MK
pats = {}
for name, v in mks.items():
    pats[v] = name
addr = 0
mbi = MBI()
buf = ctypes.create_string_buffer(1 << 20)
hits = []
while k32.VirtualQueryEx(ctypes.c_void_p(h), ctypes.c_void_p(addr), ctypes.byref(mbi), ctypes.sizeof(mbi)):
    base, size = mbi.BaseAddress, mbi.RegionSize
    if (mbi.State == MEM_COMMIT and not (mbi.Protect & PAGE_GUARD) and not (mbi.Protect & PAGE_NOACCESS) and size < (1 << 30)):
        off = 0
        while off < size:
            chunk = min(1 << 20, size - off)
            r = ctypes.c_size_t(0)
            if k32.ReadProcessMemory(ctypes.c_void_p(h), ctypes.c_void_p(base + off), buf, chunk, ctypes.byref(r)) and r.value:
                data = buf.raw[:r.value]
                for v in mks.values():
                    p4 = struct.pack('<I', v)
                    j = data.find(p4)
                    if j >= 0:
                        hits.append((base + off + j, v))
            off += chunk
    nxt = base + size
    if nxt <= addr: break
    addr = nxt

seen = set()
for a, v in hits[:20]:
    name = pats.get(v, '?')
    if name in seen: continue
    seen.add(name)
    base = a - 0x38
    ptr = struct.unpack('<I', read(base + 8, 4))[0]
    print(f"\n== {name}  hit=0x{a:X} base=0x{base:X} [base+8]=0x{ptr:X}")
    print('  headers:', read(base + 0x18, 0x40).hex())
    tb = read(base + 0xc4, 0x40)
    print('  table:', tb.hex())
    if ptr and ptr > 0x10000:
        dat = read(ptr, 64)
        print('  *ptr:', dat.hex())
k32.CloseHandle(ctypes.c_void_p(h))
