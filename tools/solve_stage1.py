import importlib.util, struct
spec = importlib.util.spec_from_file_location('cpz', r'G:\VGEmu\tools\cpz_unpack.py')
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
M = 0xFFFFFFFF

d = bytearray(open(r'D:\幸福噩梦\ハピメア\data\pack\bg.cpz', 'rb').read())
p = m.read_header(d)
MK = p['MasterKey']
cmvs = m.cmvs_md5(p['CmvsMd5'], 'B')
key = MK ^ 0x3795B39A

# 已知的 stage1 输入（密文 index 前 24 字节，dword 数组）
inp = list(struct.unpack_from('<6I', d, 0x40))
# 已知的 stage1 输出（上一轮反推得到）
true_out = list(struct.unpack_from('<6I', bytes.fromhex('a146d8af0800b70ee48fc15e6301d7fb12b6aee508e323a2'), 0))

sec = list(m.SECRET)
for sign in ('minus', 'plus'):
    sk = [((s - key) if sign == 'minus' else (s + key)) & M for s in sec]
    for i0 in range(24):
        for shift in range(32):
            # 用 dword0 求 ADD
            x = (true_out[0] - 0x01010101) & M
            y = (inp[0] ^ sk[i0]) & M
            ADD = (m.rotl(x, shift) - y) & M
            ok = True
            for n in range(1, 6):
                i = (i0 + n) % 24
                v = (m.rotr((true_out[n] - 0x01010101) & M, shift) + ADD) & M
                if (v ^ inp[n]) != sk[i]:
                    ok = False
                    break
            if ok:
                print(f"HIT sign={sign} i0={i0} shift={shift} ADD=0x{ADD:08X}")
print("done")
