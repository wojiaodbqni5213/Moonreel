#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
CPZ5 (CMVS engine / Purple Software) 解包器
算法移植自 GARbro ArcFormats/Cmvs/{CpzHeader,ArcCPZ,HuffmanDecoder,CmvsMD5}.cs (MIT)
"""
import struct, sys, os, math

M = 0xFFFFFFFF

def u32(b, o): return struct.unpack_from('<I', b, o)[0]
def i32(b, o): return struct.unpack_from('<i', b, o)[0]
def u64(b, o): return struct.unpack_from('<Q', b, o)[0]

def rotr(x, n): n &= 31; return ((x >> n) | (x << (32 - n))) & M
def rotl(x, n): n &= 31; return ((x << n) | (x >> (32 - n))) & M
def rotbyte_r(x, n): n &= 7; return ((x >> n) | (x << (8 - n))) & 0xFF

# ---------------- CMVS 变体 MD5 ----------------
_K = [int(abs(math.sin(i + 1)) * (2 ** 32)) & M for i in range(64)]
_S = [7, 12, 17, 22] * 4 + [5, 9, 14, 20] * 4 + [4, 11, 16, 23] * 4 + [6, 10, 15, 21] * 4

def _rotl32(x, n):
    return ((x << n) | (x >> (32 - n))) & M

def md5_compress(state, block):
    a, b, c, d = state
    w = struct.unpack('<16I', block)
    A, B, C, D = a, b, c, d
    for i in range(64):
        if i < 16:
            f = (B & C) | ((~B & M) & D); g = i
        elif i < 32:
            f = (D & B) | ((~D & M) & C); g = (5 * i + 1) % 16
        elif i < 48:
            f = B ^ C ^ D; g = (3 * i + 5) % 16
        else:
            f = C ^ (B | ((~D) & M)); g = (7 * i) % 16
        f = (f + A + _K[i] + w[g]) & M
        A, D, C = D, C, B
        B = (B + _rotl32(f, _S[i])) & M
    return [(a + A) & M, (b + B) & M, (c + C) & M, (d + D) & M]

_VAR = {
    'Mirai':  ((0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476), lambda s: [s[0], s[1], s[2], s[3]]),
    'A':      ((0xC74A2B01, 0xE7C8AB8F, 0xD8BEDC4E, 0x7302A4C5), lambda s: [s[3], s[1], s[2], s[0]]),
    'Chrono': ((0xC74A2B01, 0xE7C8AB8F, 0xD8BEDC4E, 0x7302A4C5),
               lambda s: [s[2] ^ 0x45A76C2F, (s[1] - 0x5BA17FCB) & M, s[0] ^ 0x79ABE8AD, (s[3] - 0x1C08561B) & M]),
    'B':      ((0x53FE9B2C, 0xF2C93EA8, 0xEE81BA59, 0xA2C8973E),
               lambda s: [s[1] ^ 0x49875325, (s[2] + 0x54F46D7D) & M, s[3] ^ 0xAD7948B7, (s[0] + 0x1D0638AD) & M]),
    'Memoria': ((0xA79463F9, 0xB6E755C5, 0xC696AF21, 0x6983E978), lambda s: [s[1], s[2], s[3], s[0]]),
    'Natsu':  ((0x63FE9A7C, 0xC2B93E98, 0xEF91BA5C, 0x72C9A82E),
               lambda s: [(s[1] + 0x45876329) & M, s[2] ^ 0x54F36D6C, (s[3] + 0x4387A749) & M, s[0] ^ 0xE3F9A742]),
    'Aoi':    ((0xC74A2B02, 0xE7C8AB8F, 0x38BEBC4E, 0x7531A4C3),
               lambda s: [s[2] ^ 0x53A76D2E, (s[1] + 0x5BB17FDA) & M, (s[0] + 0x6853E14D) & M, s[3] ^ 0xF5C6A9A3]),
}

def cmvs_md5(data4, variant='Mirai'):
    init, res = _VAR[variant]
    block = struct.pack('<4I', *data4) + b'\x80' + b'\x00' * 39 + struct.pack('<Q', 128)
    st = md5_compress(init, block)
    return [v & M for v in res(st)]

# ---------------- 方案常量 ----------------
# 从 cmvs32.exe 进程内存 (this+0x44) 实测得到 —— 前 12 个与 GARbro 默认值相同，后 12 个不同
SECRET = [
    0xCD90F089, 0xE982B782, 0xA282AB88, 0xCD82718E, 0x52838A83, 0xA882AA82, 0x7592648E, 0xB582AB82,
    0xE182BF82, 0xDC82A282, 0x4281B782, 0x62838183, 0xA9824981, 0xA282ED82, 0xC682A282, 0xBE8CA982,
    0xC482C182, 0x968BE082, 0xC482B582, 0xB082A082, 0xA282C882, 0xBE82F182, 0xE782A982, 0x49819F82,
]
# 注意：cmvs32.exe 里有多个 CPZ5 方案类（同一套打开流程的 5 份拷贝，vtable 各不相同），
# 其中 4 份的 Init 是 0x54D30（GARbro 那套，乘数 0x1A743125），但本作实际命中最后一份
# （vtable 0x54A300 / ctor 0x566E0 / open 0x56A20）：
#   Init       @ 0x56630  imul eax,eax,0x1A740235   (不是 0x54D30 那套的 0x1A743125)
#   stage1     @ 0x56410  尾部 sub al,0x73          (不是 0x79)
#   entry 解密 @ 0x56500  key=0x2547B39E, 尾部 xor 0xCB (不是 0x2547A39E / 0xBC)
DECODER_FACTOR = 0x1A740235
ENTRY_INIT_KEY = 0x2547B39E
ENTRY_SUB_KEY = 0x5C29E87B
ENTRY_TAIL_KEY = 0xCB
ENTRY_KEY_POS = 9
INDEX_SEED = 0x2A65CB4E
INDEX_ADDEND = 0x784C5962
INDEX_SUB = 0x73
DIR_KEY_ADD = [0, 0x00112233, 0, 0x34258765]

class Decoder:
    def __init__(self, key, summand, factor=DECODER_FACTOR):
        self.factor = factor
        self.init(key, summand)

    def init(self, key, summand):
        t = bytearray(range(256))
        key &= M
        for _ in range(256):
            i0 = (key >> 16) & 0xFF; i1 = key & 0xFF
            t[i0], t[i1] = t[i1], t[i0]
            i0 = (key >> 8) & 0xFF; i1 = (key >> 24) & 0xFF
            t[i0], t[i1] = t[i1], t[i0]
            key = (summand + self.factor * rotr(key, 2)) & M
        self.table = t

    def decode(self, data, off, length, key):
        t = self.table
        for i in range(length):
            data[off + i] = t[key ^ data[off + i]]

def decrypt_index_stage1(data, key, length):
    sk = [(SECRET[i] - key) & M for i in range(24)]
    shift = (((key >> 24) ^ (key >> 16) ^ (key >> 8) ^ key ^ 0xB) & 0xF) + 7
    n4 = length // 4
    i = 5
    for n in range(n4):
        o = n * 4
        v = u32(data, o)
        v = (rotr(((sk[i] ^ v) + INDEX_ADDEND) & M, shift) + 0x01010101) & M
        struct.pack_into('<I', data, o, v)
        i = (i + 1) % 24
    m = length & 3
    for n in range(length & 3):
        o = n4 * 4 + n
        data[o] = ((data[o] ^ ((sk[i] >> (m * 4)) & 0xFF)) - INDEX_SUB) & 0xFF
        i = (i + 1) % 24
        m -= 1

def decrypt_index_directory(data, length, key, arc_key):
    seed = 0x76548AEF
    n4 = length // 4
    i = 0
    for n in range(n4):
        o = n * 4
        v = u32(data, o)
        v = (rotl(((v ^ key[n & 3]) - 0x4A91C262) & M, 3) - seed) & M
        struct.pack_into('<I', data, o, v)
        seed = (seed + (0x10FB562A ^ arc_key)) & M
        i += 1
    for n in range(length & 3):
        o = n4 * 4 + n
        data[o] = ((data[o] ^ (key[i & 3] >> 6)) + 0x37) & 0xFF
        i += 1

def decrypt_index_entry(data, offset, length, key, seed, arc_key):
    n4 = length // 4
    i = 0
    for n in range(n4):
        o = offset + n * 4
        v = u32(data, o)
        v = (rotl(((v ^ key[n & 3]) - seed) & M, 2) + 0x37A19E8B) & M
        struct.pack_into('<I', data, o, v)
        seed = (seed - (0x139FA9B ^ arc_key)) & M
        i += 1
    for n in range(length & 3):
        o = offset + n4 * 4 + n
        data[o] = ((data[o] ^ (key[i & 3] >> 4)) + 5) & 0xFF
        i += 1

def decrypt_ps2(data):
    key = u32(data, 12)
    shift = (key >> 20) % 5 + 1
    key = ((key >> 24) + (key >> 3)) & M
    for i in range(0x30, len(data)):
        data[i] = rotbyte_r(((key ^ ((data[i] - 0x7C) & 0xFF)) & 0xFF), shift)

def unpack_lzss(data):
    frame = bytearray(0x800)
    frame_pos = 0x7DF
    unpacked_size = i32(data, 0x28)
    out = bytearray(0x30 + max(unpacked_size, 0))
    out[0:0x30] = data[0:0x30]
    src, dst, ctl = 0x30, 0x30, 1
    while dst < len(out) and src < len(data):
        if ctl == 1:
            ctl = data[src] | 0x100; src += 1
        if ctl & 1:
            b = data[src]; src += 1
            out[dst] = b; dst += 1
            frame[frame_pos] = b; frame_pos = (frame_pos + 1) & 0x7FF
        else:
            lo = data[src]; hi = data[src + 1]; src += 2
            offset = lo | ((hi & 0xE0) << 3)
            count = (hi & 0x1F) + 2
            for k in range(count):
                b = frame[(offset + k) & 0x7FF]
                out[dst] = b; dst += 1
                frame[frame_pos] = b; frame_pos = (frame_pos + 1) & 0x7FF
        ctl >>= 1
    return out

def decrypt_pb3(data):
    key1 = data[-3]; key2 = data[-2]
    src = len(data) - 0x2F
    for i in range(8, 0x34, 2):
        data[i] = ((data[i] ^ key1) - data[src]) & 0xFF; src += 1
        data[i + 1] = ((data[i + 1] ^ key2) - data[src]) & 0xFF; src += 1

def decrypt_entry(data, md5, seed, dec: Decoder):
    sl = min(len(SECRET), 0x10) * 4
    key = md5[1] >> 2
    kb = bytearray(struct.pack('<16I', *SECRET[:16]))
    t = dec.table
    for i in range(sl):
        kb[i] = (key ^ t[kb[i]]) & 0xFF
    sk = list(struct.unpack('<16I', bytes(kb)))
    for i in range(16):
        sk[i] ^= seed

    k = ENTRY_KEY_POS
    key = ENTRY_INIT_KEY
    n4 = len(data) // 4
    for n in range(n4):
        o = n * 4
        v = u32(data, o)
        v = (md5[key & 3] ^ (((v ^ sk[(key >> 6) & 0xF] ^ (sk[k] >> 1)) - seed) & M)) & M
        struct.pack_into('<I', data, o, v)
        k = (k + 1) & 0xF
        key = (key + seed + v) & M
    for n in range(len(data) & 3):
        o = n4 * 4 + n
        data[o] = t[data[o] ^ ENTRY_TAIL_KEY]

def read_header(d):
    ver = d[3] - ord('0')
    h = bytes(d[:0x40])
    p = {}
    p['ver'] = ver
    p['DirCount'] = (-0x1C5AC27 if ver < 6 else -0x1C5AC26) ^ i32(h, 4)
    p['DirEntriesSize'] = (0x37F298E7 if ver < 6 else 0x37F298E8) ^ i32(h, 8)
    p['FileEntriesSize'] = (0x7A6F3A2C if ver < 6 else 0x7A6F3A2D) ^ i32(h, 0x0C)
    p['MasterKey'] = (0xAE7D39BF if ver < 6 else 0xAE7D39B7) ^ u32(h, 0x30)
    p['IsEncrypted'] = (0xFB73A955 if ver < 6 else 0xFB73A956) ^ u32(h, 0x34)
    p['CmvsMd5'] = [
        (0x43DE7C19 if ver < 6 else 0x43DE7C1A) ^ u32(h, 0x20),
        (0xCC65F415 if ver < 6 else 0xCC65F416) ^ u32(h, 0x24),
        (0xD016A93C if ver < 6 else 0xD016A93D) ^ u32(h, 0x28),
        (0x97A3BA9A if ver < 6 else 0x97A3BA9B) ^ u32(h, 0x2C),
    ]
    p['IndexOffset'] = 0x40
    p['IndexSize'] = p['DirEntriesSize'] + p['FileEntriesSize']
    return p

def try_index(raw_index, p, cmvs, probe_only=True):
    """返回 (dir清单, decoder) 或 None"""
    index = bytearray(raw_index)
    MK = p['MasterKey']
    DirCount = p['DirCount']
    DirSize = p['DirEntriesSize']
    FileSize = p['FileEntriesSize']

    decrypt_index_stage1(index, MK ^ 0x3795B39A, len(index))
    dec = Decoder(MK, cmvs[1])
    dec.decode(index, 0, DirSize, 0x3A)

    key = [cmvs[0] ^ ((MK + 0x76A3BF29) & M),
           cmvs[1] ^ MK,
           cmvs[2] ^ ((MK + 0x10000000) & M),
           cmvs[3] ^ MK]
    decrypt_index_directory(index, DirSize, key, 0)

    ds0 = i32(index, 0)
    if ds0 < 0x11 or ds0 > 0x400:      # 放宽：只要求 dir_size 落在合理区间
        return None
    dec.init(MK, cmvs[2])

    base = p['IndexOffset'] + p['IndexSize']
    dirs = []
    dir_offset = 0
    for di in range(DirCount):
        dir_size = i32(index, dir_offset)
        file_count = i32(index, dir_offset + 4)
        ent_off = i32(index, dir_offset + 8)
        dir_key = u32(index, dir_offset + 0xC)
        name_end = index.find(b'\x00', dir_offset + 0x10, dir_offset + dir_size)
        dir_name = bytes(index[dir_offset + 0x10:name_end]).decode('cp932', 'replace')

        nxt = FileSize if di + 1 == DirCount else i32(index, dir_offset + dir_size + 8)
        cur_size = nxt - ent_off
        cur = DirSize + ent_off
        if cur < 0 or cur_size <= 0 or cur + cur_size > len(index):
            return None
        dec.decode(index, cur, cur_size, 0x7E)
        for j in range(4):
            key[j] = cmvs[j] ^ ((dir_key + DIR_KEY_ADD[j]) & M)
        decrypt_index_entry(index, cur, cur_size, key, INDEX_SEED, 0)

        files = []
        for j in range(file_count):
            esize = i32(index, cur)
            if esize <= 0 or cur + esize > len(index):
                return None
            nend = index.find(b'\x00', cur + 0x18, cur + esize)
            fname = bytes(index[cur + 0x18:nend]).decode('cp932', 'replace')
            files.append({
                'name': fname,
                'dir': dir_name,
                'offset': u64(index, cur + 4) + base,
                'size': u32(index, cur + 0xC),
                'checksum': u32(index, cur + 0x10),
                'ekey': (u32(index, cur + 0x14) + dir_key) & M,
            })
            cur += esize
        dirs.append({'name': dir_name, 'key': dir_key, 'files': files})
        dir_offset += dir_size

    if p['IsEncrypted']:
        dec.init(cmvs[3], MK)
    return dirs, dec, index

def parse(path, dump_dir=None):
    d = bytearray(open(path, 'rb').read())
    p = read_header(d)
    print(f"== {os.path.basename(path)} ver={p['ver']} DirCount={p['DirCount']} "
          f"DirSize={p['DirEntriesSize']} FileSize={p['FileEntriesSize']} "
          f"MK=0x{p['MasterKey']:08X} Enc={p['IsEncrypted']}")
    raw_index = bytes(d[p['IndexOffset']:p['IndexOffset'] + p['IndexSize']])

    picked = None
    for vname in _VAR:
        cmvs = cmvs_md5(p['CmvsMd5'], vname)
        r = try_index(raw_index, p, cmvs)
        print(f"   variant {vname:<8} md5={['0x%08X' % x for x in cmvs]}  -> {'OK' if r else 'fail'}")
        if r:
            picked = (vname, cmvs, r)
            break
    if not picked:
        print("   !! 所有变体都失败")
        return None

    vname, cmvs, (dirs, dec, index) = picked
    print(f"   使用变体 {vname}")
    total = 0
    for dr in dirs:
        print(f"   dir '{dr['name']}'  key=0x{dr['key']:08X}  files={len(dr['files'])}")
        for f in dr['files']:
            total += 1
            print(f"     {f['name']:<28} off=0x{f['offset']:<10X} size={f['size']:<10} chk=0x{f['checksum']:08X}")
    print(f"   合计 {total} 个文件")

    if dump_dir:
        os.makedirs(dump_dir, exist_ok=True)
        for dr in dirs:
            for f in dr['files']:
                data = bytearray(d[f['offset']:f['offset'] + f['size']])
                k = ((p['MasterKey'] ^ f['ekey']) + p['DirCount']) & M
                k = (k - ENTRY_SUB_KEY) & M
                decrypt_entry(data, cmvs, k, dec)
                out = bytes(data)
                if len(out) > 0x30 and out[:4] == b'PS2A':
                    buf = bytearray(out); decrypt_ps2(buf); out = bytes(unpack_lzss(buf))
                elif len(out) > 0x40 and out[:4] == b'PB3B':
                    buf = bytearray(out); decrypt_pb3(buf); out = bytes(buf)
                fn = f['name'].replace('/', '_').replace('\\', '_')
                with open(os.path.join(dump_dir, fn), 'wb') as fh:
                    fh.write(out)
        print(f"   已导出到 {dump_dir}")
    return picked

if __name__ == '__main__':
    parse(sys.argv[1], sys.argv[2] if len(sys.argv) > 2 else None)
