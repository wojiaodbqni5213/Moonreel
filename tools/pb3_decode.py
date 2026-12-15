#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
PB3 (Purple Software / CMVS 图像格式) 解码器 —— GARbro ArcFormats/Cmvs/ImagePB3.cs 的 Python 移植
支持 Type 1 / 2 / 3 / 5 / 6 / 8（本作 ハピメア 用到 1,2,3,5,6）

用法:
    python pb3_decode.py <input.pb3> <output.png> [--flip-alpha]
    python pb3_decode.py --info <input.pb3>
"""
import struct, sys, os, zlib

# ------------------------------------------------------------------ 基础工具
def i32(x):
    x &= 0xFFFFFFFF
    return x - 0x100000000 if x & 0x80000000 else x

def i16(x):
    x &= 0xFFFF
    return x - 0x10000 if x & 0x8000 else x

# ------------------------------------------------------------------ PNG 输出
def write_png(path, width, height, bgra, alpha=True):
    """bgra: 4 字节/像素 BGRA 缓冲（长度 = width*height*4）。alpha=False 时强制不透明。"""
    tbl = bytearray(range(256))
    tbl[0], tbl[2] = 2, 0  # B<->R
    rgba = bytearray(bgra.translate(bytes(tbl)))
    if not alpha:
        rgba[3::4] = b'\xff' * (width * height)
    stride = width * 4
    raw = bytearray()
    for y in range(height):
        raw.append(0)
        raw += rgba[y * stride:(y + 1) * stride]
    def chunk(tag, data):
        return struct.pack('>I', len(data)) + tag + data + struct.pack('>I', zlib.crc32(tag + data) & 0xFFFFFFFF)
    png = b'\x89PNG\r\n\x1a\n'
    png += chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 6, 0, 0, 0))
    png += chunk(b'IDAT', zlib.compress(bytes(raw), 6))
    png += chunk(b'IEND', b'')
    with open(path, 'wb') as f:
        f.write(png)

# ------------------------------------------------------------------ 元数据
def read_meta(d):
    if len(d) < 0x34 or d[:4] != b'PB3B':
        raise ValueError('not PB3B')
    input_size = struct.unpack_from('<i', d, 4)[0]
    subtype = struct.unpack_from('<i', d, 0x18)[0]
    typ, width, height, bpp = struct.unpack_from('<4H', d, 0x1C)
    return {'input_size': input_size, 'subtype': subtype, 'type': typ,
            'width': width, 'height': height, 'bpp': bpp}

# ------------------------------------------------------------------ LZSS（PB3 变体）
def lzss_unpack(inp, bit_src, data_src, output_size):
    frame = bytearray(0x800)       # LzssResetFrame: 前 0x7DE 清零，其余本来也是 0
    out = bytearray(output_size)
    dst = 0
    bit_mask = 0x80
    frame_offset = 0x7DE
    while dst < output_size:
        if bit_mask == 0:
            bit_mask = 0x80
            bit_src += 1
        if bit_mask & inp[bit_src]:
            v = inp[data_src] | (inp[data_src + 1] << 8)
            data_src += 2
            count = (v & 0x1F) + 3
            offset = v >> 5
            for i in range(count):
                b = frame[(i + offset) & 0x7FF]
                out[dst] = b; dst += 1
                frame[frame_offset] = b
                frame_offset = (frame_offset + 1) & 0x7FF
        else:
            b = inp[data_src]; data_src += 1
            out[dst] = b; dst += 1
            frame[frame_offset] = b
            frame_offset = (frame_offset + 1) & 0x7FF
        bit_mask >>= 1
    return out

# ------------------------------------------------------------------ Type 1
def unpack_v1(inp, meta):
    w, h, bpp = meta['width'], meta['height'], meta['bpp']
    channels = bpp // 8
    stride = 4 * w
    out = bytearray(stride * h)
    x_blocks = (w + 15) >> 4
    y_blocks = (h + 15) >> 4
    data1, data2 = struct.unpack_from('<2i', inp, 0x2C)
    for channel in range(channels):
        channel_offset = 4 * channels
        for i in range(channel):
            channel_offset += struct.unpack_from('<i', inp, data1 + 4 * i)[0]
        v21 = data1 + channel_offset
        a, b, channel_size = struct.unpack_from('<3i', inp, v21)
        bit_src = v21 + 12 + a + b
        channel_offset = 4 * channels
        for i in range(channel):
            channel_offset += struct.unpack_from('<i', inp, data2 + 4 * i)[0]
        data_src = data2 + channel_offset
        plane = lzss_unpack(inp, bit_src, data_src, channel_size)

        plane_src = 0
        bit_src = v21 + 12
        bit_mask = 0x80
        data_src = bit_src + a
        v68 = 16
        for y in range(y_blocks):
            row = 16 * y
            v66 = 16
            dst_origin = stride * row + channel
            for x in range(x_blocks):
                dst = dst_origin
                block_width = (w - 16 * x) if v66 > w else 16
                block_height = (h - row) if v68 > h else 16
                if bit_mask == 0:
                    bit_src += 1
                    bit_mask = 0x80
                if bit_mask & inp[bit_src]:
                    bconst = inp[data_src]; data_src += 1
                    for _j in range(block_height):
                        v49 = dst
                        for _i in range(block_width):
                            out[v49] = bconst; v49 += 4
                        dst += stride
                else:
                    for _j in range(block_height):
                        v49 = dst
                        for _i in range(block_width):
                            out[v49] = plane[plane_src]; plane_src += 1
                            v49 += 4
                        dst += stride
                bit_mask >>= 1
                v66 += 16
                dst_origin += 64
            v68 += 16
    return out

# ------------------------------------------------------------------ Type 5
def unpack_v5(inp, meta):
    w, h = meta['width'], meta['height']
    stride = 4 * w
    out = bytearray(stride * h)
    out_len = len(out)
    for i in range(4):
        bit_src = 0x54 + struct.unpack_from('<i', inp, 8 * i + 0x34)[0]
        data_src = 0x54 + struct.unpack_from('<i', inp, 8 * i + 0x38)[0]
        frame = bytearray(0x800)
        frame_offset = 0x7DE
        accum = 0
        bit_mask = 0x80
        dst = i
        while dst < out_len:
            if bit_mask == 0:
                bit_src += 1
                bit_mask = 0x80
            if bit_mask & inp[bit_src]:
                v = inp[data_src] | (inp[data_src + 1] << 8)
                data_src += 2
                count = (v & 0x1F) + 3
                offset = v >> 5
                for k in range(count):
                    b = frame[(k + offset) & 0x7FF]
                    frame[frame_offset] = b
                    frame_offset = (frame_offset + 1) & 0x7FF
                    accum = (accum + b) & 0xFF
                    out[dst] = accum
                    dst += 4
            else:
                b = inp[data_src]; data_src += 1
                frame[frame_offset] = b
                frame_offset = (frame_offset + 1) & 0x7FF
                accum = (accum + b) & 0xFF
                out[dst] = accum
                dst += 4
            bit_mask >>= 1
    return out

# ------------------------------------------------------------------ Type 6/8
NAME_KEY_V6 = [0xA6, 0x75, 0xF3, 0x9C, 0xC5, 0x69, 0x78, 0xA3,
               0x3E, 0xA5, 0x4F, 0x79, 0x59, 0xFE, 0x3A, 0xC7]

def v6_base_name(inp):
    nb = bytearray(0x20)
    for i in range(0x20):
        nb[i] = inp[0x34 + i] ^ NAME_KEY_V6[i & 0xF]
        if nb[i] == 0:
            break
    return bytes(nb).split(b'\0')[0].decode('cp932') + '.pb3'

def unpack_v6(inp, meta, base_bgra):
    """base_bgra: 已解码的底图 BGRA 缓冲（stride = 4*width）"""
    w, h = meta['width'], meta['height']
    stride = 4 * w
    out = bytearray(base_bgra)
    bit_src = 0x20 + struct.unpack_from('<i', inp, 0x0C)[0]
    data_src = bit_src + struct.unpack_from('<i', inp, 0x2C)[0]
    overlay_size = struct.unpack_from('<i', inp, 0x18)[0]
    overlay = lzss_unpack(inp, bit_src, data_src, overlay_size)

    bit_src = 8
    data_src = 8 + struct.unpack_from('<i', overlay, 0)[0]
    bit_mask = 0x80
    x_blocks = (w + 7) >> 3
    y_blocks = (h + 7) >> 3
    hh = 0
    dst_origin = 0
    while y_blocks > 0:
        ww = 0
        for x in range(x_blocks):
            if bit_mask == 0:
                bit_src += 1
                bit_mask = 0x80
            if not (bit_mask & overlay[bit_src]):
                dst = 8 * (dst_origin + 4 * x)
                x_count = min(8, w - ww)
                y_count = min(8, h - hh)
                for _v30 in range(y_count):
                    count = 4 * x_count
                    out[dst:dst + count] = overlay[data_src:data_src + count]
                    data_src += count
                    dst += stride
            bit_mask >>= 1
            ww += 8
        dst_origin += stride
        hh += 8
        y_blocks -= 1
    return out

# ------------------------------------------------------------------ JBP (Type 2/3)
ZIGZAG = [1, 8, 16, 9, 2, 3, 10, 17,
          24, 32, 25, 18, 11, 4, 5, 12,
          19, 26, 33, 40, 48, 41, 34, 27,
          20, 13, 6, 7, 14, 21, 28, 35,
          42, 49, 56, 57, 50, 43, 36, 29,
          22, 15, 23, 30, 37, 44, 51, 58,
          59, 52, 45, 38, 31, 39, 46, 53,
          60, 61, 54, 47, 55, 62, 63, 0]

_REV_BITS = bytes(int(f'{i:08b}'[::-1], 2) for i in range(256))

class JBitStream:
    __slots__ = ('d', 'pos', 'end', 'bits', 'cached')
    def __init__(self, d, offset, length):
        self.d = d; self.pos = offset; self.end = offset + length
        self.bits = 0; self.cached = 0
    def get_bits(self, count):
        d = self.d
        while self.cached < count:
            if self.pos >= self.end:
                raise EOFError('JBitStream out of range')
            self.bits = ((self.bits << 8) | _REV_BITS[d[self.pos]]) & 0xFFFFFFFF
            self.pos += 1
            self.cached += 8
        self.cached -= count
        return (self.bits >> self.cached) & ((1 << count) - 1)
    def next_bit(self):
        return self.get_bits(1)

class HuffmanTree:
    __slots__ = ('base', 'nodes', 'root', 'leaf_count')
    MAXFREQ = 2100000000
    def __init__(self, base, freq):
        self.base = base
        self.leaf_count = len(base)
        nodes = [0] * 0x400
        depth = len(base)
        while True:
            l = -1; mn = self.MAXFREQ - 1
            for i in range(depth):
                if freq[i] < mn:
                    mn = freq[i]; l = i
            r = -1; mn = self.MAXFREQ - 1
            for i in range(depth):
                if i != l and freq[i] < mn:
                    mn = freq[i]; r = i
            if l < 0 or r < 0:
                break
            nodes[depth] = l
            nodes[depth + 0x200] = r
            freq[depth] = (freq[l] + freq[r]) & 0xFFFFFFFF
            depth += 1
            freq[l] = self.MAXFREQ
            freq[r] = self.MAXFREQ
        self.nodes = nodes
        self.root = depth - 1
    def read(self, bits):
        v = self.root
        leaf = self.leaf_count
        nodes = self.nodes
        while v >= leaf:
            v = nodes[v + (bits.next_bit() << 9)]
        return v

CLAMP = bytes([0] * 0x100 + list(range(0x100)) + [0xFF] * 0x100)

def dct(tbl, q):
    # 逐行（列变换）
    p = 0; qq = 0
    for _i in range(8):
        if (tbl[p + 0x08] == 0 and tbl[p + 0x10] == 0 and tbl[p + 0x18] == 0 and
                tbl[p + 0x20] == 0 and tbl[p + 0x28] == 0 and tbl[p + 0x30] == 0 and tbl[p + 0x38] == 0):
            v = i16(tbl[p] * q[qq])
            tbl[p] = tbl[p + 8] = tbl[p + 16] = tbl[p + 24] = tbl[p + 32] = tbl[p + 40] = tbl[p + 48] = tbl[p + 56] = v
        else:
            c = i32(q[qq + 0x10] * tbl[p + 0x10])
            d = i32(q[qq + 0x30] * tbl[p + 0x30])
            x = i32(i32(c + d) * 35467) >> 16
            c = (i32(c * 50159) >> 16) + x
            d = (i32(d * -121094) >> 16) + x
            a = i32(tbl[p] * q[qq])
            b = i32(tbl[p + 0x20] * q[qq + 0x20])
            w = i32(a + b + c)
            x = i32(a + b - c)
            y = i32(a - b + d)
            z = i32(a - b - d)
            c = i32(tbl[p + 0x38] * q[qq + 0x38])
            d = i32(tbl[p + 0x28] * q[qq + 0x28])
            a = i32(tbl[p + 0x18] * q[qq + 0x18])
            b = i32(tbl[p + 0x08] * q[qq + 0x08])
            n = i32(i32(a + b + c + d) * 77062) >> 16
            u = n + (i32(c * 19571) >> 16) + (i32(i32(c + a) * -128553) >> 16) + (i32(i32(c + b) * -58980) >> 16)
            v = n + (i32(d * 134553) >> 16) + (i32(i32(d + b) * -25570) >> 16) + (i32(i32(d + a) * -167963) >> 16)
            t = n + (i32(b * 98390) >> 16) + (i32(i32(d + b) * -25570) >> 16) + (i32(i32(c + b) * -58980) >> 16)
            s = n + (i32(a * 201373) >> 16) + (i32(i32(c + a) * -128553) >> 16) + (i32(i32(d + a) * -167963) >> 16)
            tbl[p] = i16(w + t); tbl[p + 0x38] = i16(w - t)
            tbl[p + 0x08] = i16(y + s); tbl[p + 0x30] = i16(y - s)
            tbl[p + 0x10] = i16(z + v); tbl[p + 0x28] = i16(z - v)
            tbl[p + 0x18] = i16(x + u); tbl[p + 0x20] = i16(x - u)
        p += 1; qq += 1
    # 逐行（行变换）
    p = 0
    for _i in range(8):
        a = tbl[p]; c = tbl[p + 2]; b = tbl[p + 4]; d = tbl[p + 6]
        x = i32(i32(c + d) * 35467) >> 16
        c = (i32(c * 50159) >> 16) + x
        d = (i32(d * -121094) >> 16) + x
        w = i32(a + b + c)
        x = i32(a + b - c)
        y = i32(a - b + d)
        z = i32(a - b - d)
        d = tbl[p + 5]; b = tbl[p + 1]; c = tbl[p + 7]; a = tbl[p + 3]
        n = i32(i32(a + b + c + d) * 77062) >> 16
        s = n + (i32(a * 201373) >> 16) + (i32(i32(a + c) * -128553) >> 16) + (i32(i32(a + d) * -167963) >> 16)
        t = n + (i32(b * 98390) >> 16) + (i32(i32(b + c) * -58980) >> 16) + (i32(i32(b + d) * -25570) >> 16)
        u = n + (i32(c * 19571) >> 16) + (i32(i32(b + c) * -58980) >> 16) + (i32(i32(a + c) * -128553) >> 16)
        v = n + (i32(d * 134553) >> 16) + (i32(i32(b + d) * -25570) >> 16) + (i32(i32(a + d) * -167963) >> 16)
        tbl[p] = i16((w + t) >> 3); tbl[p + 7] = i16((w - t) >> 3)
        tbl[p + 1] = i16((y + s) >> 3); tbl[p + 6] = i16((y - s) >> 3)
        tbl[p + 2] = i16((z + v) >> 3); tbl[p + 5] = i16((z - v) >> 3)
        tbl[p + 3] = i16((x + u) >> 3); tbl[p + 4] = i16((x - u) >> 3)
        p += 8


def jbp_unpack(inp, offset, info):
    """返回 (out_bgra, stride)"""
    data_pos = struct.unpack_from('<i', inp, offset + 4)[0] + offset
    fmt = struct.unpack_from('<I', inp, offset + 8)[0]
    width = struct.unpack_from('<H', inp, offset + 0x10)[0]
    height = struct.unpack_from('<H', inp, offset + 0x12)[0]
    dc_bits = struct.unpack_from('<i', inp, offset + 0x1C)[0]
    ac_bits = struct.unpack_from('<i', inp, offset + 0x20)[0]
    align = (fmt >> 28) & 3
    if align == 0:
        aw = (width + 7) & ~7; ah = (height + 7) & ~7
    elif align == 1:
        aw = (width + 0xF) & ~0xF; ah = (height + 0xF) & ~0xF
    elif align == 2:
        aw = (width + 0x1F) & ~0x1F; ah = (height + 0xF) & ~0xF
    else:
        raise ValueError('bad jbp align')
    bx = aw >> 4; by = ah >> 4
    stride = 4 * aw
    out = bytearray(stride * ah)

    tree_pos = data_pos + 0x80
    tree_data = bytes((inp[tree_pos + i] + 1) & 0xFF for i in range(0x10))
    freq_dc = list(struct.unpack_from('<16I', inp, data_pos)) + [0] * 16
    tree_dc = HuffmanTree(tree_data, freq_dc)
    freq_ac = list(struct.unpack_from('<16I', inp, data_pos + 0x40)) + [0] * 16
    tree_ac = HuffmanTree(tree_data, freq_ac)

    quant_pos = tree_pos + 0x10
    quant_y = [0] * 0x40
    quant_c = [0] * 0x40
    if fmt & 0x8000000:
        for i in range(0x40):
            quant_y[i] = inp[quant_pos + i]
            quant_c[i] = inp[quant_pos + i + 0x40]
    bits_offset = quant_pos + 0x80
    bits_dc = JBitStream(inp, bits_offset, dc_bits)
    bits_ac = JBitStream(inp, bits_offset + dc_bits, ac_bits)

    total = bx * by
    blocks = [0] * (total * 6)
    prev_v = 0
    for i in range(total * 6):
        bc = tree_dc.read(bits_dc)
        if bc == 0:
            v = 0
        else:
            v = bits_dc.get_bits(bc)
            if v < (1 << (bc - 1)):
                v -= (1 << bc) - 1
        prev_v = (prev_v + v) & 0xFFFFFFFF
        blocks[i] = i16(prev_v)

    dct_table = [[0] * 64 for _ in range(6)]
    clamp = CLAMP
    for y in range(by):
        dst1 = y * stride * 16
        dst2 = dst1 + stride * 9
        for x in range(bx):
            for n in range(6):
                dct_table[n] = [0] * 64
            for n in range(6):
                tbl = dct_table[n]
                tbl[0] = blocks[(y * bx + x) * 6 + n]
                i = 0
                while i < 63:
                    bc = tree_ac.read(bits_ac)
                    if bc == 15:
                        break
                    if bc == 0:
                        node_idx = 0
                        while bits_ac.next_bit() != 0:
                            node_idx += 1
                        i += tree_ac.base[node_idx]
                    else:
                        v = bits_ac.get_bits(bc)
                        if v < (1 << (bc - 1)):
                            v -= (1 << bc) - 1
                        tbl[ZIGZAG[i]] = i16(v)
                        i += 1
            for n in (0, 1, 2, 3):
                dct(dct_table[n], quant_y)
            for n in (4, 5):
                dct(dct_table[n], quant_c)

            ycc2rgb(out, stride, dst1, dst1 + stride, dct_table[0], dct_table[4], dct_table[5], 0)
            ycc2rgb(out, stride, dst1 + 32, dst1 + stride + 32, dct_table[1], dct_table[4], dct_table[5], 4)
            ycc2rgb(out, stride, dst2 - stride, dst2, dct_table[2], dct_table[4], dct_table[5], 32)
            ycc2rgb(out, stride, dst2 - stride + 32, dst2 + 32, dct_table[3], dct_table[4], dct_table[5], 36)
            dst1 += 64
            dst2 += 64
    return out, stride


def ycc2rgb(out, stride, dc, ac, dy, dcb, dcr, cbcr_src):
    y_src = 0
    clamp = CLAMP
    for _y in range(4):
        for _x in range(4):
            cb = dcb[cbcr_src]; cr = dcr[cbcr_src]
            r = i32(cr * 0x166F0) >> 16
            g = (i32(cb * 0x5810) >> 16) + (i32(cr * 0xB6C0) >> 16)
            b = i32(cb * 0x1C590) >> 16
            c0 = dy[y_src] + 0x180
            c1 = dy[y_src + 1] + 0x180
            c8 = dy[y_src + 8] + 0x180
            c9 = dy[y_src + 9] + 0x180
            out[dc] = clamp[c0 + b]
            out[ac + 1 - stride] = clamp[c0 - g]
            out[ac + 2 - stride] = clamp[c0 + r]
            out[ac + 4 - stride] = clamp[c1 + b]
            out[ac + 5 - stride] = clamp[c1 - g]
            out[ac + 6 - stride] = clamp[c1 + r]
            out[ac] = clamp[c8 + b]
            out[ac + 1] = clamp[c8 - g]
            out[ac + 2] = clamp[c8 + r]
            out[ac + 4] = clamp[c9 + b]
            out[ac + 5] = clamp[c9 - g]
            out[ac + 6] = clamp[c9 + r]
            y_src += 2
            dc += 8
            ac += 8
            cbcr_src += 1
        dc += stride * 2 - 32
        ac += stride * 2 - 32
        y_src += 8
        cbcr_src += 4

def unpack_jbp(inp, meta):
    """Type 2/3: JBP 解压 + stride 重排 + alpha 解码。返回 (bgra, has_alpha)"""
    w, h = meta['width'], meta['height']
    m_stride = 4 * w
    alpha_pos = struct.unpack_from('<i', inp, 0x2C)[0]
    out, stride = jbp_unpack(inp, 0x34, meta)
    if stride != m_stride:
        src = stride
        dst = m_stride
        for _y in range(1, h):
            out[dst:dst + m_stride] = out[src:src + m_stride]
            src += stride
            dst += m_stride
        del out[m_stride * h:]
    has_alpha = False
    if meta['bpp'] == 32 and alpha_pos > 0:
        has_alpha = True
        dst = 3
        end = m_stride * h
        ap = alpha_pos
        while dst < end:
            alpha = inp[ap]; ap += 1
            if alpha != 0 and alpha != 0xFF:
                out[dst] = alpha; dst += 4
            else:
                count = inp[ap]; ap += 1
                while count > 0:
                    out[dst] = alpha; dst += 4
                    count -= 1
    return out, has_alpha

# ------------------------------------------------------------------ 顶层解码
def decode_pb3(data, base_loader=None):
    """data: 整个 pb3 文件字节（已 decrypt_pb3）。
    base_loader(name) -> bytes（同目录同名 pb3 的原始文件内容），用于 Type 6/8。
    返回 (width, height, bgra_bytes, has_alpha)"""
    meta = read_meta(data)
    typ = meta['type']
    if typ == 1:
        if meta['subtype'] != 0x10:
            raise ValueError('PB3 Type1 subtype != 0x10')
        out = unpack_v1(data, meta)
        return meta['width'], meta['height'], out, meta['bpp'] == 32
    if typ in (2, 3):
        out, has_alpha = unpack_jbp(data, meta)
        return meta['width'], meta['height'], out, has_alpha
    if typ == 5:
        out = unpack_v5(data, meta)
        return meta['width'], meta['height'], out, True
    if typ in (6, 8):
        if base_loader is None:
            raise ValueError('Type 6/8 requires base image loader')
        bname = v6_base_name(data)
        base_raw = base_loader(bname)
        bw, bh, bbuf, _ = decode_pb3(base_raw, base_loader)
        if bw != meta['width'] or bh != meta['height']:
            raise ValueError(f'base size mismatch {bw}x{bh} vs {meta["width"]}x{meta["height"]}')
        out = unpack_v6(data, meta, bbuf)
        return meta['width'], meta['height'], out, True
    raise NotImplementedError(f'PB3 type {typ} not supported')


def make_dir_loader(base_dir):
    cache = {}
    def loader(name):
        if name in cache:
            return cache[name]
        with open(os.path.join(base_dir, name), 'rb') as f:
            b = f.read()
        cache[name] = b
        return b
    return loader


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    if '--info' in sys.argv:
        d = open(args[0], 'rb').read()
        m = read_meta(d)
        print(f"{os.path.basename(args[0])}: type={m['type']} subtype=0x{m['subtype']:x} {m['width']}x{m['height']} {m['bpp']}bpp input_size={m['input_size']} filelen={len(d)}")
        return
    if len(args) < 2:
        print(__doc__); return
    src, dst = args[0], args[1]
    data = open(src, 'rb').read()
    loader = make_dir_loader(os.path.dirname(os.path.abspath(src)))
    w, h, buf, has_alpha = decode_pb3(data, loader)
    write_png(dst, w, h, buf, has_alpha)
    print(f'OK {src} -> {dst}  {w}x{h} alpha={has_alpha}')

if __name__ == '__main__':
    main()
