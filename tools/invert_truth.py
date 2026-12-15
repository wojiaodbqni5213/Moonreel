import importlib.util, struct
spec = importlib.util.spec_from_file_location('cpz', r'G:\VGEmu\tools\cpz_unpack.py')
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)

M = 0xFFFFFFFF
d = bytearray(open(r'D:\幸福噩梦\ハピメア\data\pack\bg.cpz', 'rb').read())
p = m.read_header(d)
MK = p['MasterKey']
cmvs = m.cmvs_md5(p['CmvsMd5'], 'B')
print('cmvs:', ['0x%08X' % x for x in cmvs])

truth = open(r'G:\VGEmu\out\dir_dump.bin', 'rb').read()[:24]
print('truth:', truth.hex())

# ---- 反推 step3：decrypt_index_directory ----
key = [cmvs[0] ^ ((MK + 0x76A3BF29) & M), cmvs[1] ^ MK,
       cmvs[2] ^ ((MK + 0x10000000) & M), cmvs[3] ^ MK]
# forward: out = rotl((in ^ key[i&3]) - 0x4A91C262, 3) - seed ; seed += 0x10FB562A
inv = bytearray(truth)
seed = 0x76548AEF
for n in range(6):
    o = n * 4
    v = struct.unpack_from('<I', inv, o)[0]
    v = (m.rotr((v + seed) & M, 3) + 0x4A91C262) & M
    v ^= key[n & 3]
    struct.pack_into('<I', inv, o, v)
    seed = (seed + 0x10FB562A) & M
print('after-decode (inverted dir decrypt):', bytes(inv).hex())

# ---- 反推 step2：decoder table ----
dec = m.Decoder(MK, cmvs[1])
table = dec.table
invtable = bytearray(256)
for i in range(256):
    invtable[table[i]] = i
stage1_true = bytes(invtable[0x3A ^ b] for b in inv)

print('stage1_true :', stage1_true.hex())

# ---- 我们的 stage1 ----
idx = bytearray(d[0x40:0x40 + p['IndexSize']])
m.decrypt_index_stage1(idx, MK ^ 0x3795B39A, len(idx))
stage1_ours = bytes(idx[:24])
print('stage1_ours :', stage1_ours.hex())
print('same?', stage1_ours == stage1_true)

# ---- 对比每 dword ----
print('\n逐 dword 对比:')
for n in range(6):
    o = n * 4
    a = struct.unpack_from('<I', stage1_ours, o)[0]
    b = struct.unpack_from('<I', stage1_true, o)[0]
    print(f'  d{n}: ours={a:08X} true={b:08X} {"OK" if a==b else "XX"}')
