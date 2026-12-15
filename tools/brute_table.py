import ctypes, subprocess, struct
M = 0xFFFFFFFF
k32 = ctypes.WinDLL('kernel32')
out = subprocess.run(['tasklist', '/FI', 'IMAGENAME eq cmvs32.exe', '/FO', 'CSV', '/NH'],
                     capture_output=True, text=True, encoding='gbk', errors='replace').stdout
pid = int(out.split('","')[1])
h = k32.OpenProcess(0x0410, False, pid)

def rd(a, n):
    b = ctypes.create_string_buffer(n); r = ctypes.c_size_t(0)
    k32.ReadProcessMemory(ctypes.c_void_p(h), ctypes.c_void_p(a), b, n, ctypes.byref(r))
    return b.raw[:r.value]

this = 0x28D2AA0
key = struct.unpack('<I', rd(this + 0x2C, 4))[0]
summ = struct.unpack('<I', rd(this + 0x20, 4))[0]
tab = rd(this + 0xB8, 256)
print('this=0x%X key=0x%08X sum=0x%08X tab[:8]=%s perm=%s' % (
    this, key, summ, tab[:8].hex(), sorted(tab) == list(range(256))))

def T(k, s, fac, ror=True):
    t = list(range(256))
    for _ in range(256):
        a = (k >> 16) & 0xff; b = k & 0xff
        t[a], t[b] = t[b], t[a]
        a = (k >> 8) & 0xff; b = (k >> 24) & 0xff
        t[a], t[b] = t[b], t[a]
        rot = ((k >> 2) | (k << 30)) & M if ror else ((k << 2) | (k >> 30)) & M
        k = (s + fac * rot) & M
    return bytes(t)

facs = [0x1A743125, 0x1A74F195, 0x1A74F185, 0x1A743135, 0x1A743175]
found = False
for fac in facs:
    for ror in (True, False):
        for kn, kv in (('MK', key), ('SUM', summ)):
            for sn, sv in (('MK', key), ('CM', summ)):
                if T(kv, sv, fac, ror) == tab:
                    print('MATCH factor=0x%08X ror=%s key=%s sum=%s' % (fac, ror, kn, sn))
                    found = True
print('done, found =', found)
