import importlib.util, struct
spec = importlib.util.spec_from_file_location('cpz', r'G:\VGEmu\tools\cpz_unpack.py')
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)

d = bytearray(open(r'D:\幸福噩梦\ハピメア\data\pack\ps.cpz', 'rb').read())
p = m.read_header(d)
raw = bytes(d[0x40:0x40 + p['IndexSize']])
MK = p['MasterKey']
DirSize = p['DirEntriesSize']
print('DirSize', DirSize, 'FileSize', p['FileEntriesSize'], 'IndexSize', p['IndexSize'], 'MK 0x%08X' % MK)

combos = []
for s1len in (p['IndexSize'], DirSize):
    for dclen in (DirSize, p['IndexSize']):
        combos.append((s1len, dclen))

for vname in m._VAR:
    cmvs = m.cmvs_md5(p['CmvsMd5'], vname)
    for s1len, dclen in combos:
        idx = bytearray(raw)
        m.decrypt_index_stage1(idx, MK ^ 0x3795B39A, s1len)
        dec = m.Decoder(MK, cmvs[1])
        dec.decode(idx, 0, dclen, 0x3A)
        key = [cmvs[0] ^ ((MK + 0x76A3BF29) & m.M), cmvs[1] ^ MK,
               cmvs[2] ^ ((MK + 0x10000000) & m.M), cmvs[3] ^ MK]
        m.decrypt_index_directory(idx, DirSize, key, 0)
        ds = struct.unpack_from('<i', idx, 0)[0]
        fc = struct.unpack_from('<i', idx, 4)[0]
        flag = '  <<<< HIT' if ds == DirSize else ''
        print(f'{vname:<8} s1={s1len:<4} dc={dclen:<4} dir_size={ds:<12} file_count={fc:<8}{flag}')
