import importlib.util, struct, itertools
spec = importlib.util.spec_from_file_location('cpz', r'G:\VGEmu\tools\cpz_unpack.py')
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)

path = r'D:\幸福噩梦\ハピメア\data\pack\bg.cpz'
d = bytearray(open(path, 'rb').read())
p = m.read_header(d)
MK = p['MasterKey']
TARGET_KEY = 0x0806E5C8          # 从内存真值里读到的 dir_key
print('MK=0x%08X DirSize=%d FileSize=%d' % (MK, p['DirEntriesSize'], p['FileEntriesSize']))

raw = bytes(d[0x40:0x40 + p['IndexSize']])
raw16 = bytes(d[0x20:0x30])          # header 里 CmvsMd5 的原始（XOR 前）字节
orig4 = list(struct.unpack('<4I', raw16))
dec4 = p['CmvsMd5']

def md5_of(buf):
    import hashlib
    return list(struct.unpack('<4I', hashlib.md5(buf).digest()))

cands = {}
cands['解密值直用'] = dec4
cands['原始字节直用'] = orig4
for v in m._VAR:
    cands['md5-' + v] = m.cmvs_md5(dec4, v)
    cands['md5orig-' + v] = m.cmvs_md5(orig4, v)
cands['md5(header0x40)'] = md5_of(bytes(d[:0x40]))
cands['md5(header0x20_30)'] = md5_of(raw16)

stage_keys = {
    'MK^0x3795B39A': MK ^ 0x3795B39A,
    'MK': MK,
    'MK^0x3795B39A^0xFFFFFFFF': (MK ^ 0x3795B39A) ^ 0xFFFFFFFF,
}

hits = []
for cname, cmvs in cands.items():
    dec_table_probe = m.Decoder(MK, cmvs[1])
    for skname, sk in stage_keys.items():
        for s1len in (p['IndexSize'],):
            idx = bytearray(raw)
            m.decrypt_index_stage1(idx, sk, s1len)
            dec = m.Decoder(MK, cmvs[1])
            dec.decode(idx, 0, p['DirEntriesSize'], 0x3A)
            key = [cmvs[0] ^ ((MK + 0x76A3BF29) & m.M), cmvs[1] ^ MK,
                   cmvs[2] ^ ((MK + 0x10000000) & m.M), cmvs[3] ^ MK]
            m.decrypt_index_directory(idx, p['DirEntriesSize'], key, 0)
            dk = struct.unpack_from('<I', idx, 0xC)[0]
            ds = struct.unpack_from('<i', idx, 0)[0]
            ok = (dk == TARGET_KEY)
            if ok or ds == 24:
                hits.append((cname, skname, ds, hex(dk)))
                print('HIT', cname, skname, 'dir_size=', ds, 'dir_key=0x%08X' % dk)
    # 仅报告最接近的（dir_size 在合理范围）
print('总候选', len(cands) * len(stage_keys), '命中', len(hits))
