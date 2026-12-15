import importlib.util, sys, struct
spec = importlib.util.spec_from_file_location('cpz', r'G:\VGEmu\tools\cpz_unpack.py')
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)

d = bytearray(open(sys.argv[1], 'rb').read())
p = m.read_header(d)
raw = bytes(d[0x40:0x40 + p['IndexSize']])
MK = p['MasterKey']
DirSize = p['DirEntriesSize']
M = m.M

def stage1(data, key, i_start, shift):
    sk = [(m.SECRET[i] - key) & M for i in range(24)]
    n4 = len(data) // 4
    i = i_start
    for n in range(n4):
        o = n * 4
        v = struct.unpack_from('<I', data, o)[0]
        v = (( (((sk[i] ^ v) + m.INDEX_ADDEND) & M) >> shift) | ((((sk[i] ^ v) + m.INDEX_ADDEND) & M) << (32 - shift)) ) & M
        v = (v + 0x01010101) & M
        struct.pack_into('<I', data, o, v)
        i = (i + 1) % 24

print('DirSize', DirSize, 'FileSize', p['FileEntriesSize'], 'MK 0x%08X' % MK)
target = struct.pack('<i', DirSize)

for vname in m._VAR:
    cmvs = m.cmvs_md5(p['CmvsMd5'], vname)
    dec = m.Decoder(MK, cmvs[1])
    table = dec.table
    for i0 in range(24):
        for shift in range(0, 32):
            idx = bytearray(raw)
            stage1(idx, MK ^ 0x3795B39A, i0, shift)
            ok = True
            for k in range(4):
                got = table[0x3A ^ idx[k]]
                if got != target[k]:
                    ok = False; break
            if ok:
                fc = struct.unpack('<i', bytes(table[0x3A ^ idx[4+k]] for k in range(4)))[0]
                print(f"HIT variant={vname} i0={i0} shift={shift} file_count={fc}")
