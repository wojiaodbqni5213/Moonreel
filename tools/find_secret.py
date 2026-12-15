import struct, sys

path = r'D:\幸福噩梦\ハピメア\cmvs64.exe'
d = open(path, 'rb').read()
print('size', len(d))

def find_all(pat, name):
    out = []
    i = 0
    while True:
        j = d.find(pat, i)
        if j < 0:
            break
        out.append(j)
        i = j + 1
        if len(out) > 20:
            break
    print(f"{name:<28} {len(out)} hits: {[hex(x) for x in out[:10]]}")
    return out

# GARbro 的 DefaultCpz5Secret 前 4 个值
garbo_sec = [0xCD90F089, 0xE982B782, 0xA282AB88, 0xCD82718E]
head = b''.join(struct.pack('<I', v) for v in garbo_sec)
find_all(head, 'GARbro secret[0..3] 连续')

# 逐个值找
for idx, v in enumerate(garbo_sec):
    find_all(struct.pack('<I', v), f"  secret[{idx}] 0x{v:08X}")

# 其他关键常量
for name, v in [('Stage1 0x3795B39A', 0x3795B39A), ('IndexAddend 0x784C5962', 0x784C5962),
                ('DecoderFactor 0x1A743125', 0x1A743125), ('EntryInitKey 0x2547A39E', 0x2547A39E),
                ('IndexSeed 0x2A65CB4E', 0x2A65CB4E), ('EntrySubKey 0x5C29E87B', 0x5C29E87B),
                ('key0add 0x76A3BF29', 0x76A3BF29), ('dirseed 0x76548AEF', 0x76548AEF),
                ('seedinc 0x10FB562A', 0x10FB562A), ('dirsub 0x4A91C262', 0x4A91C262),
                ('entryadd 0x37A19E8B', 0x37A19E8B), ('entrydec 0x139FA9B', 0x139FA9B)]:
    find_all(struct.pack('<I', v), name)

# 在 0x5DF00 - 0x5E100 打印 32 位序列，人工看是否像 secret 数组
print("\n--- 0x5D600..0x5D700 ---")
for i in range(0x5D600, 0x5D700, 4):
    v = struct.unpack_from('<I', d, i)[0]
    print(f"  {i:X}: {v:08x}")
