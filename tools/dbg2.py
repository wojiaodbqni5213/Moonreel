import importlib.util, struct
spec = importlib.util.spec_from_file_location('cpz', r'G:\VGEmu\tools\cpz_unpack.py')
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)

d = bytearray(open(r'D:\幸福噩梦\ハピメア\data\pack\bg.cpz', 'rb').read())
p = m.read_header(d)
MK = p['MasterKey']
raw = bytes(d[0x40:0x40 + p['IndexSize']])
print('DirSize=%d FileSize=%d MK=0x%08X' % (p['DirEntriesSize'], p['FileEntriesSize'], MK))
print('真值: dir_size=24 files=173 dir_key=0x0806E5C8')

for vname in ('B', 'Mirai'):
    cmvs = m.cmvs_md5(p['CmvsMd5'], vname)
    idx = bytearray(raw)
    m.decrypt_index_stage1(idx, MK ^ 0x3795B39A, len(idx))
    a1 = bytes(idx[:24]).hex()
    dec = m.Decoder(MK, cmvs[1])
    dec.decode(idx, 0, p['DirEntriesSize'], 0x3A)
    a2 = bytes(idx[:24]).hex()
    key = [cmvs[0] ^ ((MK + 0x76A3BF29) & m.M), cmvs[1] ^ MK,
           cmvs[2] ^ ((MK + 0x10000000) & m.M), cmvs[3] ^ MK]
    m.decrypt_index_directory(idx, p['DirEntriesSize'], key, 0)
    ds = struct.unpack_from('<i', idx, 0)[0]
    fc = struct.unpack_from('<i', idx, 4)[0]
    eo = struct.unpack_from('<i', idx, 8)[0]
    dk = struct.unpack_from('<I', idx, 0xC)[0]
    print(f"\n--- variant {vname} cmvs={['0x%08X'%x for x in cmvs]}")
    print('  stage1 :', a1)
    print('  decode :', a2)
    print('  dircty :', bytes(idx[:24]).hex())
    print(f'  => dir_size={ds} files={fc} ent_off={eo} dir_key=0x{dk:08X}')
