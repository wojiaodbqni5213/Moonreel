import importlib.util, struct
spec = importlib.util.spec_from_file_location('cpz', r'G:\VGEmu\tools\cpz_unpack.py')
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)

path = r'D:\幸福噩梦\ハピメア\data\pack\bg.cpz'
d = bytearray(open(path, 'rb').read())
p = m.read_header(d)
print('bg.cpz: DirSize=%d FileSize=%d IndexSize=%d MK=0x%08X' % (
    p['DirEntriesSize'], p['FileEntriesSize'], p['IndexSize'], p['MasterKey']))

truth = open(r'G:\VGEmu\out\dir_dump.bin', 'rb').read()
print('truth[0:24] :', truth[:24].hex())

raw = bytes(d[0x40:0x40 + 24])
print('raw  [0:24] :', raw.hex())

for vname in ('Mirai',):
    cmvs = m.cmvs_md5(p['CmvsMd5'], vname)
    idx = bytearray(d[0x40:0x40 + p['IndexSize']])
    MK = p['MasterKey']
    m.decrypt_index_stage1(idx, MK ^ 0x3795B39A, len(idx))
    after1 = bytes(idx[:24])
    dec = m.Decoder(MK, cmvs[1])
    dec.decode(idx, 0, p['DirEntriesSize'], 0x3A)
    after2 = bytes(idx[:24])
    key = [cmvs[0] ^ ((MK + 0x76A3BF29) & m.M), cmvs[1] ^ MK,
           cmvs[2] ^ ((MK + 0x10000000) & m.M), cmvs[3] ^ MK]
    m.decrypt_index_directory(idx, p['DirEntriesSize'], key, 0)
    after3 = bytes(idx[:24])
    print(f'{vname} cmvs={["0x%08X"%x for x in cmvs]}')
    print('stage1 后 :', after1.hex())
    print('decode 后 :', after2.hex())
    print('dircty 后 :', after3.hex())
    print('期望      :', truth[:24].hex())

    # 逐字节 XOR 差
    print('XOR 差(期望^dircty):', bytes(a ^ b for a, b in zip(truth[:24], after3)).hex())
    # stage1 后与期望的差
    print('XOR 差(期望^stage1):', bytes(a ^ b for a, b in zip(truth[:24], after1)).hex())
