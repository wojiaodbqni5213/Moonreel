import importlib.util, struct
spec = importlib.util.spec_from_file_location('cpz', r'G:\VGEmu\tools\cpz_unpack.py')
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
M = 0xFFFFFFFF

d = bytearray(open(r'D:\幸福噩梦\ハピメア\data\pack\bg.cpz', 'rb').read())
p = m.read_header(d)
MK = p['MasterKey']
cmvs = m.cmvs_md5(p['CmvsMd5'], 'B')
tab = open(r'G:\VGEmu\out\table_bg.bin', 'rb').read()
print('table from memory, perm=', sorted(tab) == list(range(256)))

idx = bytearray(d[0x40:0x40 + p['IndexSize']])
m.decrypt_index_stage1(idx, MK ^ 0x3795B39A, len(idx))
# 用内存表替换算法生成的表
for i in range(p['DirEntriesSize']):
    idx[i] = tab[0x3A ^ idx[i]]
key4 = [cmvs[0] ^ ((MK + 0x76A3BF29) & M), cmvs[1] ^ MK,
        cmvs[2] ^ ((MK + 0x10000000) & M), cmvs[3] ^ MK]
m.decrypt_index_directory(idx, p['DirEntriesSize'], key4, 0)
ds = struct.unpack_from('<i', idx, 0)[0]
fc = struct.unpack_from('<i', idx, 4)[0]
eo = struct.unpack_from('<i', idx, 8)[0]
dk = struct.unpack_from('<I', idx, 0xC)[0]
print('dir_size=%d files=%d ent_off=%d dir_key=0x%08X' % (ds, fc, eo, dk))
print('expect : dir_size=24 files=173 ent_off=0 dir_key=0x0806E5C8')
print('hex:', bytes(idx[:24]).hex())
print('truth:', open(r'G:\VGEmu\out\dir_dump.bin','rb').read()[:24].hex())
