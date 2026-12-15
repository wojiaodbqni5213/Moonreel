import importlib.util, sys, struct
spec = importlib.util.spec_from_file_location('cpz', r'G:\VGEmu\tools\cpz_unpack.py')
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)

d = bytearray(open(sys.argv[1], 'rb').read())
p = m.read_header(d)
raw = bytes(d[0x40:0x40 + p['IndexSize']])
print('DirCount', p['DirCount'], 'DirSize', p['DirEntriesSize'], 'FileSize', p['FileEntriesSize'], 'MK 0x%08X' % p['MasterKey'])
print('raw index[0:24]', raw[:24].hex())

for v in m._VAR:
    cmvs = m.cmvs_md5(p['CmvsMd5'], v)
    idx = bytearray(raw)
    MK = p['MasterKey']
    m.decrypt_index_stage1(idx, MK ^ 0x3795B39A, len(idx))
    after1 = bytes(idx[:16]).hex()
    dec = m.Decoder(MK, cmvs[1])
    dec.decode(idx, 0, p['DirEntriesSize'], 0x3A)
    after2 = bytes(idx[:16]).hex()
    key = [cmvs[0] ^ ((MK + 0x76A3BF29) & m.M), cmvs[1] ^ MK,
           cmvs[2] ^ ((MK + 0x10000000) & m.M), cmvs[3] ^ MK]
    m.decrypt_index_directory(idx, p['DirEntriesSize'], key, 0)
    ds = struct.unpack_from('<i', idx, 0)[0]
    print(f"{v:<8} stage1={after1} dec={after2} dir_size={ds:<12} hex={bytes(idx[:24]).hex()}")
