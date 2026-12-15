import ctypes, ctypes.wintypes as w, sys, subprocess, struct, os, importlib.util

spec = importlib.util.spec_from_file_location('cpz', r'G:\VGEmu\tools\cpz_unpack.py')
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)

PACK = r'D:\幸福噩梦\ハピメア\data\pack'
mks = {}
for f in os.listdir(PACK):
    if f.endswith('.cpz'):
        p = m.read_header(bytearray(open(os.path.join(PACK, f), 'rb').read()))
        mks[f] = p['MasterKey']
        print(f"{f:<14} MK=0x{p['MasterKey']:08X} cmvs_in={['0x%08X'%x for x in p['CmvsMd5']]}")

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
if not pid:
    print('进程不在'); sys.exit()
h = k32.OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, False, pid)
pat = {v: k for k, v in mks.items()}
pats = {v: bytes.fromhex('%02x%02x%02x%02x' % (v & 0xFF, (v >> 8) & 0xFF, (v >> 16) & 0xFF, (v >> 24) & 0xFF)) for v in mks.values()}
addr = 0
mbi = MBI()
buf = ctypes.create_string_buffer(1 << 20)
hits = []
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
                for v, p in pats.items():
                    j = data.find(p)
                    if j >= 0:
                        hits.append((base + off + j, v, pat[v]))
            off += chunk
    nxt = base + size
    if nxt <= addr:
        break
    addr = nxt

print('\n=== MasterKey 命中 ===')
for a, v, name in hits[:12]:
    print(f"0x{a:X}  {name} MK=0x{v:08X}")
    # 读上下文
    ctx = ctypes.create_string_buffer(96)
    rr = ctypes.c_size_t(0)
    if k32.ReadProcessMemory(ctypes.c_void_p(h), ctypes.c_void_p(a - 0x40), ctx, 96, ctypes.byref(rr)):
        d2 = ctx.raw[:rr.value]
        print('   前0x40:', ' '.join('%02x' % b for b in d2[:0x40]))
        print('   MK..:', ' '.join('%02x' % b for b in d2[0x40:0x70]))
        vals = struct.unpack_from('<12I', d2, 0x20)
        print('   附近uint32:', ' '.join('%08X' % x for x in vals))
k32.CloseHandle(ctypes.c_void_p(h))
