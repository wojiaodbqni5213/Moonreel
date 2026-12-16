#!/usr/bin/env python3
# 用 cmvs-rs format/cpz/write* 的逆向算法生成 CPZ1/2/3、CPZ5(mode 5..9)、CPZ7(带参数) 测试包
import struct, sys, os

def u32(x): return x & 0xffffffff
def p32(x): return struct.pack('<I', u32(x))
def word(b, o=0): return struct.unpack_from('<I', b, o)[0]
def rotr(x, n):
    n &= 31
    return u32((x >> n) | (x << ((32 - n) & 31))) if n else u32(x)
def rotl(x, n):
    n &= 31
    return u32((x << n) | (x >> ((32 - n) & 31))) if n else u32(x)

# ---------------- MD5 compress（cmvs 变体与标准相同压缩函数） ----------------
K = [0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
     0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
     0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
     0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
     0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
     0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
     0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
     0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391]
S1=[7,12,17,22]; S2=[5,9,14,20]; S3=[4,11,16,23]; S4=[6,10,15,21]
def compress(initial, block):
    a,b,c,d = initial
    for i in range(64):
        if i < 16: f = d ^ (b & (c ^ d)); g = i; sh = S1[i & 3]
        elif i < 32: f = c ^ (d & (b ^ c)); g = (5*i+1) & 15; sh = S2[i & 3]
        elif i < 48: f = b ^ c ^ d; g = (3*i+5) & 15; sh = S3[i & 3]
        else: f = c ^ (b | (~d & 0xffffffff)); g = (7*i) & 15; sh = S4[i & 3]
        nxt = u32(rotl(u32(a + f + K[i] + block[g]), sh) + b)
        a, d, c, b = d, c, b, nxt
    return [u32(a+initial[0]), u32(b+initial[1]), u32(c+initial[2]), u32(d+initial[3])]

def custom_digest(input4, init):
    block = [0]*16
    for i in range(4): block[i] = input4[i]
    block[4] = 0x80
    block[14] = 128
    return compress(init, block)

# ---------------- CPZ1/2/3 ----------------
PHRASE1 = bytes([0x88,0xc3,0x8d,0x86,0x82,0xcd,0x82,0xcb,0x81,0x41,0x89,0xf0,0x90,0xcd,0x82,0xb5,0x82,0xbf,0x82,0xe1,0x83,0x5f,0x83,0x81,0x82,0xc8,0x82,0xcc,0x81,0x63,0x82,0xd9,0x82,0xf1,0x82,0xc6,0x82,0xbe,0x82,0xe6,0x81,0xf4,0x82,0xa0,0x82,0xea,0x81,0x41,0x92,0x4e,0x82,0xc9,0x8c,0xbe,0x82,0xc1,0x82,0xc4,0x82,0xe9,0x82,0xcc,0x81,0x48])
PHRASE2 = bytes([0x88,0xc3,0x8d,0x86,0x82,0xcd,0x82,0xcb,0x81,0x41,0x89,0xf0,0x90,0xcd,0x82,0xb5,0x82,0xbf,0x82,0xe1,0x83,0x5f,0x83,0x81,0x82,0xc8,0x82,0xcc,0x81,0x63,0x82,0xd9,0x82,0xf1,0x82,0xc6,0x82,0xbe,0x82,0xe6,0x81,0xf4,0x82,0xa0,0x82,0xea,0x81,0x63,0x92,0x4e,0x82,0xc9,0x8c,0xbe,0x82,0xc1,0x82,0xc4,0x82,0xe9,0x82,0xcc,0x81,0x48])
KEY1 = bytes((b + 10) & 0xff for b in PHRASE1)
TABLE2 = [0]*16
for i in range(64):
    byte = PHRASE2[i] ^ ((55 - (i * 41)) & 0xff)
    TABLE2[i // 4] |= byte << (8 * (i % 4))
TABLE3 = [0x4d0d4a5e,0xb3abf3e1,0x3c37336d,0x86c3f5f3,0x7d4f9b89,0x58d7de11,0x6367778d,0xa5f34629,
          0x067fa4b5,0xed0ae742,0xb19450cc,0xe7204a5a,0xd9af04f5,0x5d3b687f,0xc1c7a6fd,0xfc502289]

def cpz1_crypt(data, encrypt):
    out = bytearray(len(data))
    for i, b in enumerate(data):
        if encrypt: out[i] = ((b + 108) & 0xff) ^ KEY1[i & 63]
        else: out[i] = ((b ^ KEY1[i & 63]) - 108) & 0xff
    return bytes(out)

def cpz2_crypt(data, key, encrypt):
    table = [u32(v + key) for v in TABLE2]
    f = 5
    for n in range(8): f ^= key >> (4*n)
    shift = (f & 15) + 8
    out = bytearray(data)
    n4 = len(data) // 4
    flag = 0
    for n in range(n4):
        w = word(out, n*4)
        if encrypt: v = u32(rotl(w, shift) + 0x0015c3e7) ^ table[flag]
        else: v = rotr(u32((w ^ table[flag]) - 0x0015c3e7), shift)
        struct.pack_into('<I', out, n*4, v)
        flag = (flag + 1) & 15
    for i in range(len(data) & 3):
        o = n4*4 + i; xr = (table[flag] >> (4*i)) & 0xff
        if encrypt: out[o] = ((out[o] - 55) & 0xff) ^ xr
        else: out[o] = ((out[o] ^ xr) + 55) & 0xff
        flag = (flag + 1) & 15
    return bytes(out)

def cpz3_crypt(data, key, encrypt):
    table = [u32(v + key) for v in TABLE3]
    f = 0xfd
    for n in range(8): f ^= key >> (4*n)
    shift = (f & 15) + 8
    out = bytearray(data)
    n4 = len(data) // 4
    tl = len(data) & 3
    flag = 3
    for n in range(n4):
        w = word(out, n*4)
        if encrypt: v = u32(rotr(w, shift) - 0x6e58a5c2) ^ table[flag]
        else: v = rotl(u32((w ^ table[flag]) + 0x6e58a5c2), shift)
        struct.pack_into('<I', out, n*4, v)
        flag = (flag + 1) & 15
    for i in range(tl):
        o = n4*4 + i; xr = (table[flag] >> (4*(tl-i))) & 0xff
        if encrypt: out[o] = ((out[o] - 0x52) & 0xff) ^ xr
        else: out[o] = ((out[o] ^ xr) + 0x52) & 0xff
        flag = (flag + 1) & 15
    return bytes(out)

def cpz3_checksum(b):
    s = 0x78341256
    n4 = len(b)//4
    for i in range(n4): s = u32(s + word(b, i*4))
    for i in range(n4*4, len(b)): s = u32(s + b[i])
    return s

def make_flat(ver, names, contents):
    header_size = 16 if ver == 1 else 20
    index = bytearray()
    recs = []
    for nm in names:
        recs.append(len(index))
        index += struct.pack('<IIIIII', 25 + len(nm), 0, 0, 0, 0, 0) + nm + b'\0'
    data = bytearray()
    for k, (nm, content) in enumerate(zip(names, contents)):
        off = len(data)
        if ver == 1: enc = cpz1_crypt(content, True); sum_ = 0; key_raw = 0
        elif ver == 2: enc = cpz2_crypt(content, 0, True); sum_ = cpz3_checksum(enc); key_raw = 0x796c3afd
        else: enc = cpz3_crypt(content, 0, True); sum_ = cpz3_checksum(enc); key_raw = 0xc7f5da63
        at = recs[k]
        struct.pack_into('<I', index, at+4, len(content))
        struct.pack_into('<I', index, at+8, off)
        struct.pack_into('<I', index, at+16, sum_)
        struct.pack_into('<I', index, at+20, key_raw)
        data += enc
    if ver == 1:
        enc_index = cpz1_crypt(bytes(index), True)
        header = b'CPZ1' + p32(len(names)) + p32(len(index)) + p32(0)
    elif ver == 2:
        enc_index = cpz2_crypt(bytes(index), 0, True)
        header = b'CPZ2' + p32(len(names) ^ 0xe47c59f3) + p32(len(index) ^ 0x3f71de2a) + p32(cpz3_checksum(enc_index)) + p32(0x77777777 ^ 0x37a9f45b)
    else:
        enc_index = cpz3_crypt(bytes(index), 0, True)
        header = b'CPZ3' + p32(len(names) ^ 0x5e9c4f37) + p32(len(index) ^ 0xf32aed17) + p32(cpz3_checksum(enc_index)) + p32(0xdddddddd ^ 0x7bf4a539)
    return header + enc_index + bytes(data)

# ---------------- CPZ5 / CPZ7 ----------------
TABLE_BYTES = bytes([0x89,0xf0,0x90,0xcd,0x82,0xb7,0x82,0xe9,0x88,0xab,0x82,0xa2,0x8e,0x71,0x82,0xcd,0x83,0x8a,0x83,0x52,0x82,0xaa,0x82,0xa8,0x8e,0x64,0x92,0x75,0x82,0xab,0x82,0xb5,0x82,0xbf,0x82,0xe1,0x82,0xa2,0x82,0xdc,0x82,0xb7,0x81,0x42,0x8e,0xf4,0x82,0xed,0x82,0xea,0x82,0xbf,0x82,0xe1,0x82,0xa2,0x82,0xdc,0x82,0xb7,0x82,0xe6,0x81,0x60,0x81,0x41,0x82,0xc6,0x82,0xa2,0x82,0xa4,0x82,0xa9,0x82,0xe0,0x82,0xa4,0x8e,0xf4,0x82,0xc1,0x82,0xbf,0x82,0xe1,0x82,0xa2,0x82,0xdc,0x82,0xb5,0x82,0xbd,0x81,0xf4])
LATE_TABLE = bytes([0x89,0xf0,0x90,0xcd,0x82,0xb7,0x82,0xe9,0x88,0xab,0x82,0xa2,0x8e,0x71,0x82,0xcd,0x83,0x8a,0x83,0x52,0x82,0xaa,0x82,0xa8,0x8e,0x64,0x92,0x75,0x82,0xab,0x82,0xb5,0x82,0xbf,0x82,0xe1,0x82,0xa2,0x82,0xdc,0x82,0xb7,0x81,0x42,0x83,0x81,0x83,0x62,0x81,0x49,0x82,0xa9,0x82,0xed,0x82,0xa2,0x82,0xa2,0x82,0xc6,0x82,0xa9,0x8c,0xbe,0x82,0xc1,0x82,0xc4,0x82,0xe0,0x8b,0x96,0x82,0xb5,0x82,0xc4,0x82,0xa0,0x82,0xb0,0x82,0xc8,0x82,0xa2,0x82,0xf1,0x82,0xbe,0x82,0xa9,0x82,0xe7,0x82,0x9f,0x81,0x49])
M5_INIT = [0xc74a2b01,0xe7c8ab8f,0xd8bedc4e,0x7302a4c5]
M6_INIT = [0xa79463f9,0xb6e755c5,0xc696af21,0x6983e978]
M7_INIT = [0x63fe9a7c,0xc2b93e98,0xef91ba5c,0x72c9a82e]
M8_INIT = [0x64fe9a8c,0xc2f93ea8,0xef81ba5d,0x92c8a72f]
M9_INIT = [0x53fe9b2c,0xf2c93ea8,0xee81ba59,0xa2c8973e]
INIT = {5: M5_INIT, 6: M6_INIT, 7: M7_INIT, 8: M8_INIT, 9: M9_INIT}

def mode_table_bytes(mode): return LATE_TABLE if mode >= 8 else TABLE_BYTES

def mode_keys(mode, header):
    masks = [0x43de7c19, 0xcc65f415, 0xd016a93c, 0x97a3ba9a]
    inp = [word(header, 32 + 4*i) ^ masks[i] for i in range(4)]
    s = custom_digest(inp, INIT[mode])
    if mode == 5: digest = [s[3], s[1], s[2], s[0]]
    elif mode == 6: digest = [s[1], s[2], s[3], s[0]]
    elif mode == 7: digest = [u32(s[1]+0x45876329), s[2]^0x54f36d6c, u32(s[3]+0x4387a749), s[0]^0xe3f9a742]
    elif mode == 8: digest = [s[1]^0x49876325, u32(s[2]+0x54f46d7c), s[3]^0xac7958b7, u32(s[0]+0x1c0638bd)]
    else: digest = [s[1]^0x49875325, u32(s[2]+0x54f46d7d), s[3]^0xad7948b7, u32(s[0]+0x1d0638ad)]
    key = word(header, 48) ^ 0xae7d39bf
    return {'key': key, 'seed': 0, 'digest': digest}

def mode_table(mode, key, seed):
    mult = 0x1a740235 if mode == 9 else 0x1a743125
    table = list(range(256))
    for _ in range(256):
        table[(key >> 16) & 255], table[key & 255] = table[key & 255], table[(key >> 16) & 255]
        table[(key >> 8) & 255], table[(key >> 24) & 255] = table[(key >> 24) & 255], table[(key >> 8) & 255]
        key = u32(rotr(key, 2) * mult + seed)
    return table

def crypto_table(key, seed):
    table = list(range(256))
    for _ in range(256):
        table[(key >> 16) & 255], table[key & 255] = table[key & 255], table[(key >> 16) & 255]
        table[(key >> 8) & 255], table[(key >> 24) & 255] = table[(key >> 24) & 255], table[(key >> 8) & 255]
        key = u32(rotr(key, 2) * 0x1a74f195 + seed)
    return table

def keys7(header, p):
    masks = [0x43de7c1a, 0xcc65f416, 0xd016a93d, 0x97a3ba9b]
    inp = [word(header, 32 + 4*i) ^ masks[i] for i in range(4)]
    st = custom_digest(inp, [0xc74a2b02, 0xe7c8ab8f, 0x38bebc4e, 0x7531a4c3])
    digest = [st[2]^0x53a76d2e, u32(st[1]+0x5bb17fda), u32(st[0]+0x6853e14d), st[3]^0xf5c6a9a3]
    seed = u32(rotr(word(header, 56) ^ 0x37acf832, 5) * 0x7da8f173 + 0x13712765)
    seed = u32(seed + p['seed_add'])
    key = word(header, 48) ^ 0xae7d39b7
    return {'key': key, 'seed': seed, 'digest': digest}

def data_checksum(b):
    s = 0x5a902b7c
    n4 = len(b)//4
    for i in range(n4): s = u32(s + word(b, i*4))
    for i in range(n4*4, len(b)): s = u32(s + b[i])
    return s

def inverse_table(table):
    inv = [0]*256
    for i, v in enumerate(table): inv[v] = i
    return inv

def resource_encrypt(data, table, phrase, keys, initial_key, flag0, xor, seed):
    inv = inverse_table(table)
    kb = bytes((((keys['digest'][1] >> 2) & 0xff) ^ table[phrase[i]]) for i in range(64))
    words = [word(kb, i*4) ^ seed for i in range(16)]
    out = bytearray(data)
    n4 = len(out)//4
    key = initial_key
    flag = flag0
    digest = keys['digest']
    for i in range(n4):
        plain = word(out, i*4)
        mask = (words[flag] >> 1) ^ words[(key >> 6) & 15]
        dg = digest[key & 3]
        enc = u32(u32(plain ^ dg) + seed) ^ mask
        struct.pack_into('<I', out, i*4, enc)
        key = u32(key + seed + plain)
        flag = (flag + 1) & 15
    for i in range(n4*4, len(out)):
        out[i] = inv[out[i]] ^ xor
    return bytes(out)

def encode_directories(keys, data, directory_step):
    out = bytearray(data)
    key = [keys['digest'][0] ^ u32(keys['key'] + 0x76a3bf29), keys['key'] ^ keys['digest'][1],
           keys['digest'][2] ^ u32(keys['key'] + 0x10000000), keys['key'] ^ keys['digest'][3]]
    seed = 0x76548aef; flag = 0
    n4 = len(out)//4
    for n in range(n4):
        w = word(out, n*4)
        v = u32(rotr(u32(w + seed), 3) + 0x4a91c262) ^ key[flag]
        struct.pack_into('<I', out, n*4, v)
        seed = u32(seed + directory_step)
        flag = (flag + 1) & 3
    for i in range(n4*4, len(out)):
        out[i] = ((out[i] - 0x37) & 0xff) ^ ((key[flag] >> 6) & 0xff)
        flag = (flag + 1) & 3
    # inverse_substitute(keys.digest[1], 0x3a)
    table = mode_table_cur
    inv = inverse_table(table)
    for i in range(len(out)):
        out[i] = inv[out[i]] ^ 0x3a
    return bytes(out)

def encode_files(keys, data, directory, file_step, early, table):
    out = bytearray(data)
    d = keys['digest']
    if early:
        key = [directory ^ d[0], u32(directory + 0x00112233) ^ d[1], directory ^ d[2], u32(directory + 0x34258765) ^ d[3]]
        seed = 0x2a65cb4e; sub = 5
    else:
        key = [directory ^ d[0], u32(directory + 0x11003322) ^ d[1], directory ^ d[2], u32(directory + 0x34216785) ^ d[3]]
        seed = 0x2a65cb4f; sub = 3
    flag = 0
    n4 = len(out)//4
    for n in range(n4):
        w = word(out, n*4)
        v = u32(rotr(u32(w - 0x37a19e8b), 2) + seed) ^ key[flag]
        struct.pack_into('<I', out, n*4, v)
        seed = u32(seed - file_step)
        flag = (flag + 1) & 3
    for i in range(n4*4, len(out)):
        out[i] = ((out[i] - sub) & 0xff) ^ ((key[flag] >> 4) & 0xff)
        flag = (flag + 1) & 3
    inv = inverse_table(table)
    for i in range(len(out)):
        out[i] = inv[out[i]] ^ 0x7e
    return bytes(out)

def encode_outer(kind, mode, keys, phrase, data):
    out = bytearray(data)
    key = keys['key'] ^ 0x3795b39a
    table = [u32(word(phrase, i*4) - key) for i in range(24)]
    shift = ((key ^ (key >> 8) ^ (key >> 16) ^ (key >> 24) ^ 0xfffffffb) & 15) + 7
    add = 0x784c5962 if kind == 'cpz5' else 0x784c5062
    flag = 5
    n4 = len(out)//4
    for n in range(n4):
        w = word(out, n*4)
        v = u32(rotl(u32(w - 0x01010101), shift) - add) ^ table[flag]
        struct.pack_into('<I', out, n*4, v)
        flag = (flag + 1) % 24
    if kind == 'cpz5': sub = 0x73 if mode == 9 else 0x79
    else: sub = 0x7d
    length = len(out) - n4*4
    for i in range(length):
        o = n4*4 + i
        sh = length - i
        out[o] = ((out[o] + sub) & 0xff) ^ ((table[flag] >> (4*sh)) & 0xff)
        flag = (flag + 1) % 24
    return bytes(out)

def make_dir_archive(kind, mode, dirs, p7=None):
    """dirs: list of (dirname, [(filename, content), ...])"""
    early = kind == 'cpz5'
    v7 = kind == 'cpz7'
    fixed = 28 if v7 else 24
    hdr_size = 72 if v7 else 64
    dirs_b = bytearray(); files_b = bytearray()
    for dn, files in dirs:
        dirs_b += p32(17 + len(dn)) + p32(len(files)) + p32(len(files_b)) + p32(0) + dn.encode() + b'\0'
        for fn, content in files:
            at = len(files_b)
            files_b += p32(fixed + len(fn) + 1) + bytes(fixed - 4) + fn.encode() + b'\0'
    key_block = bytearray()
    if v7:
        key_block += bytes(28)
        struct.pack_into('<I', key_block, 16, 1024)
    header = bytearray(hdr_size)
    header[0:4] = b'CPZ5' if kind == 'cpz5' else b'CPZ7'
    if kind == 'cpz5':
        struct.pack_into('<I', header, 4, len(dirs) ^ 0xfe3a53d9)
        struct.pack_into('<I', header, 8, len(dirs_b) ^ 0x37f298e7)
        struct.pack_into('<I', header, 12, len(files_b) ^ 0x7a6f3a2c)
        masks = [0x43de7c19, 0xcc65f415, 0xd016a93c, 0x97a3ba9a]
        for i, m in enumerate(masks): struct.pack_into('<I', header, 32 + 4*i, m)
        struct.pack_into('<I', header, 48, 0xae7d39bf)
        struct.pack_into('<I', header, 52, 1 ^ 0xfb73a955)
        keys = mode_keys(mode, header)
        phrase = mode_table_bytes(mode)
        tfun = lambda seed: mode_table(mode, keys['key'], seed)
        res_table = mode_table(mode, keys['digest'][3], keys['key'])
        seed = u32((keys['key'] ^ 0) + len(dirs) + 0xa3d61785)
        res_enc = lambda content: resource_encrypt(content, res_table, phrase, keys,
                                                   0x2547b39e if mode == 9 else 0x2547a39e, 9,
                                                   0xcb if mode == 9 else 0xbc, seed)
    else:
        struct.pack_into('<I', header, 4, len(dirs) ^ 0xfe3a53da)
        struct.pack_into('<I', header, 8, len(dirs_b) ^ 0x37f298e8)
        struct.pack_into('<I', header, 12, len(files_b) ^ 0x7a6f3a2d)
        masks = [0x43de7c1a, 0xcc65f416, 0xd016a93d, 0x97a3ba9b]
        for i, m in enumerate(masks): struct.pack_into('<I', header, 32 + 4*i, m)
        struct.pack_into('<I', header, 48, 0xae7d39b7)
        struct.pack_into('<I', header, 52, 1 ^ 0xfb73a956)
        struct.pack_into('<I', header, 56, 0x37acf832)
        struct.pack_into('<I', header, 64, len(key_block) ^ 0x65ef99f3)
        keys = keys7(header, p7)
        phrase = TABLE_BYTES
        tfun = lambda seed: crypto_table(keys['key'], seed)
        res_table = crypto_table(keys['digest'][3], keys['key'])
        rk = u32(keys['key'] ^ 0) + len(dirs)
        rk ^= p7['resource_seed_xor']
        seed = keys['seed'] ^ u32(rk + 0xa3c61785)
        res_enc = lambda content: resource_encrypt(content, res_table, phrase, keys, 0x2748c39e, 10, 0xae, seed)

    def encode_files(keys, data, directory, file_step, early, inv_table):
        out = bytearray(data)
        d = keys['digest']
        if early:
            key = [directory ^ d[0], u32(directory + 0x00112233) ^ d[1], directory ^ d[2], u32(directory + 0x34258765) ^ d[3]]
            sseed = 0x2a65cb4e; sub = 5
        else:
            key = [directory ^ d[0], u32(directory + 0x11003322) ^ d[1], directory ^ d[2], u32(directory + 0x34216785) ^ d[3]]
            sseed = 0x2a65cb4f; sub = 3
        flag = 0
        n4 = len(out)//4
        for n in range(n4):
            w = word(out, n*4)
            v = u32(rotr(u32(w - 0x37a19e8b), 2) + sseed) ^ key[flag]
            struct.pack_into('<I', out, n*4, v)
            sseed = u32(sseed - file_step); flag = (flag + 1) & 3
        for i in range(n4*4, len(out)):
            out[i] = ((out[i] - sub) & 0xff) ^ ((key[flag] >> 4) & 0xff)
            flag = (flag + 1) & 3
        inv = inverse_table(inv_table)
        for i in range(len(out)): out[i] = inv[out[i]] ^ 0x7e
        return bytes(out)

    def enc_dirs(keys, data, step, inv_table):
        out = bytearray(data)
        key = [keys['digest'][0] ^ u32(keys['key'] + 0x76a3bf29), keys['key'] ^ keys['digest'][1],
               keys['digest'][2] ^ u32(keys['key'] + 0x10000000), keys['key'] ^ keys['digest'][3]]
        sseed = 0x76548aef; flag = 0
        n4 = len(out)//4
        for n in range(n4):
            w = word(out, n*4)
            v = u32(rotr(u32(w + sseed), 3) + 0x4a91c262) ^ key[flag]
            struct.pack_into('<I', out, n*4, v)
            sseed = u32(sseed + step); flag = (flag + 1) & 3
        for i in range(n4*4, len(out)):
            out[i] = ((out[i] - 0x37) & 0xff) ^ ((key[flag] >> 6) & 0xff)
            flag = (flag + 1) & 3
        inv = inverse_table(inv_table)
        for i in range(len(out)): out[i] = inv[out[i]] ^ 0x3a
        return bytes(out)

    dirs_inv_table = tfun(keys['digest'][1])
    files_inv_table = tfun(keys['digest'][2])
    offs = []
    pos = 0
    for dn, files in dirs:
        for fn, content in files:
            offs.append(pos); pos += fixed + len(fn) + 1
    data_b = bytearray()
    idx = 0
    dstep = (p7['directory_step_xor'] ^ 0x10fb562a) if v7 else 0x10fb562a
    fstep = (p7['file_step_xor'] ^ 0x0139fa9b) if v7 else 0x0139fa9b
    for dn, files in dirs:
        if not files: continue
        block_start = offs[idx]
        for fn, content in files:
            at = offs[idx]
            offset = len(data_b)
            enc = res_enc(content)
            data_b += enc
            struct.pack_into('<I', files_b, at + 4, offset & 0xffffffff)
            struct.pack_into('<I', files_b, at + 8, (offset >> 32) & 0xffffffff)
            struct.pack_into('<I', files_b, at + 12, len(content))
            struct.pack_into('<I', files_b, at + (20 if v7 else 16), data_checksum(enc))
            idx += 1
        block_end = offs[idx] if idx < len(offs) else len(files_b)
        files_b[block_start:block_end] = encode_files(keys, bytes(files_b[block_start:block_end]), 0, fstep, early, files_inv_table)
    dirs_enc = enc_dirs(keys, bytes(dirs_b), dstep, dirs_inv_table)
    combined = encode_outer(kind, mode, keys, phrase, dirs_enc + bytes(files_b))
    return bytes(header) + combined + bytes(key_block) + bytes(data_b)

def main(outdir):
    os.makedirs(outdir, exist_ok=True)
    entries = [(b'start.ps3', b'HELLO-START-' + b'x'*37), (b'code/sn001.ps3', b'DATA-ENTRY-ONE-0123456789'), (b'tiny.bin', b'abc')]
    for ver in (1, 2, 3):
        blob = make_flat(ver, [n for n, _ in entries], [c for _, c in entries])
        open(os.path.join(outdir, 'cpz%d.cpz' % ver), 'wb').write(blob)
        print('cpz%d.cpz' % ver, len(blob))
    dirs = [('code', [('main.ps3', b'MAIN-CONTENT-' + bytes(range(60))), ('sub.ps3', b'SUB')]),
            ('empty', []),
            ('pack', [('a.bin', b'A'*130)])]
    for mode in (5, 6, 7, 8, 9):
        blob = make_dir_archive('cpz5', mode, dirs)
        open(os.path.join(outdir, 'cpz5_m%d.cpz' % mode), 'wb').write(blob)
        print('cpz5_m%d.cpz' % mode, len(blob))
    p7 = {'directory_step_xor': 0x11111111, 'file_step_xor': 0x22222222, 'seed_add': 0x33333333, 'resource_seed_xor': 0x44444444}
    blob = make_dir_archive('cpz7', 0, dirs, p7)
    open(os.path.join(outdir, 'cpz7_p.cpz'), 'wb').write(blob)
    print('cpz7_p.cpz', len(blob))
    blob = make_dir_archive('cpz7', 0, dirs, {'directory_step_xor':0,'file_step_xor':0,'seed_add':0,'resource_seed_xor':0})
    open(os.path.join(outdir, 'cpz7_0.cpz'), 'wb').write(blob)
    print('cpz7_0.cpz', len(blob))

if __name__ == '__main__':
    main(sys.argv[1] if len(sys.argv) > 1 else 'C:/Temp/cpztest')
