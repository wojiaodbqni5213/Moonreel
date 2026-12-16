#!/usr/bin/env python3
"""0x3b 图像滤镜验证：按 cmvs-rs render/scene.rs 的 filter_rows / filter_color_tail 独立实现一份
Python 参考版（逐行照抄 Rust 语义：uint32 回绕、div_euclid、三角/均匀权重），与 C++ core 的
`vgtest cmvs-img-png ... mode color extra` 输出逐像素比对。

用法：
  python tools/test_image_filter.py <base.png> <cpp_filtered.png> <mode> <color> <extra>
  python tools/test_image_filter.py --gen <base.png> <out_expected.png> <mode> <color> <extra>
"""
import sys

M = 0xFFFFFFFF


def filter_rows_ref(src, w, h, triangular, extra):
    radius = max(extra & 0xFFFF, 1)
    step = max(extra >> 16, 1)
    out = bytearray(w * h * 4)
    if w == 0 or h == 0:
        return bytes(out)

    def range_sum(sums, first, last):
        s = list(sums[last])
        if first >= step:
            b = sums[first - step]
            for c in range(4):
                s[c] = (s[c] - b[c]) & M
        return s

    def weights(first, last):
        count = (last - first) // step + 1
        if last < 0:
            distance = -((first + last) * count) // 2
            # Rust: -(first + last) * count / 2  (trunc toward zero; -(first+last)>0 so same)
        else:
            distance = ((first + last) * count) // 2
        return (count * (radius + 1) - distance) & M

    def samples(x):
        skipped = (max(radius - x, 0) + step - 1) // step
        first = x - radius + skipped * step
        hi = min(x + radius, w - 1)
        diff = hi - first
        if diff >= 0:
            q = diff // step
        else:
            q = -(((-diff) + step - 1) // step)  # div_euclid
        last = first + q * step
        if last < first:
            return None
        left = None
        if first < x:
            left = first + ((x - 1 - first) // step) * step
        return (first, left, last)

    def weight_of(x, at):
        first, left, last = at
        if not triangular:
            return (last - first) // step + 1
        right = (left + step) if left is not None else first
        ww = weights(first - x, left - x) if left is not None else 0
        if right <= last:
            ww = (ww + weights(right - x, last - x)) & M
        return ww

    def eval_pixel(x, plain, indexed, at, ww):
        first, left, last = at
        sums = [0, 0, 0, 0]
        if triangular:
            if left is not None:
                v = range_sum(plain, first, left)
                jv = range_sum(indexed, first, left)
                factor = (radius + 1 - x) & M
                for c in range(4):
                    sums[c] = (factor * v[c] + jv[c]) & M
            right = (left + step) if left is not None else first
            if right <= last:
                v = range_sum(plain, right, last)
                jv = range_sum(indexed, right, last)
                factor = (radius + 1 + x) & M
                for c in range(4):
                    sums[c] = (sums[c] + factor * v[c] - jv[c]) & M
        else:
            sums = range_sum(plain, first, last)
        return [(sums[c] // ww) & 0xFF for c in range(4)]

    for y in range(h):
        row = src[y * w * 4:(y + 1) * w * 4]
        plain = [None] * w
        indexed = [None] * w if triangular else None
        if triangular:
            if step == 1:
                a = [0, 0, 0, 0]
                b = [0, 0, 0, 0]
                for j in range(w):
                    v0, v1, v2, v3 = row[j * 4], row[j * 4 + 1], row[j * 4 + 2], row[j * 4 + 3]
                    a[0] = (a[0] + v0) & M; a[1] = (a[1] + v1) & M; a[2] = (a[2] + v2) & M; a[3] = (a[3] + v3) & M
                    b[0] = (b[0] + v0 * j) & M; b[1] = (b[1] + v1 * j) & M
                    b[2] = (b[2] + v2 * j) & M; b[3] = (b[3] + v3 * j) & M
                    plain[j] = (a[0], a[1], a[2], a[3])
                    indexed[j] = (b[0], b[1], b[2], b[3])
            else:
                first = min(step, w)
                for j in range(first):
                    v0, v1, v2, v3 = row[j * 4], row[j * 4 + 1], row[j * 4 + 2], row[j * 4 + 3]
                    plain[j] = (v0, v1, v2, v3)
                    indexed[j] = ((v0 * j) & M, (v1 * j) & M, (v2 * j) & M, (v3 * j) & M)
                for j in range(first, w):
                    v0, v1, v2, v3 = row[j * 4], row[j * 4 + 1], row[j * 4 + 2], row[j * 4 + 3]
                    pa = plain[j - step]
                    pb = indexed[j - step]
                    plain[j] = ((pa[0] + v0) & M, (pa[1] + v1) & M, (pa[2] + v2) & M, (pa[3] + v3) & M)
                    indexed[j] = ((pb[0] + v0 * j) & M, (pb[1] + v1 * j) & M, (pb[2] + v2 * j) & M,
                                  (pb[3] + v3 * j) & M)
        elif step == 1:
            a = [0, 0, 0, 0]
            for j in range(w):
                v0, v1, v2, v3 = row[j * 4], row[j * 4 + 1], row[j * 4 + 2], row[j * 4 + 3]
                a[0] = (a[0] + v0) & M; a[1] = (a[1] + v1) & M; a[2] = (a[2] + v2) & M; a[3] = (a[3] + v3) & M
                plain[j] = (a[0], a[1], a[2], a[3])
        else:
            first = min(step, w)
            for j in range(first):
                plain[j] = (row[j * 4], row[j * 4 + 1], row[j * 4 + 2], row[j * 4 + 3])
            for j in range(first, w):
                pa = plain[j - step]
                plain[j] = ((pa[0] + row[j * 4]) & M, (pa[1] + row[j * 4 + 1]) & M,
                            (pa[2] + row[j * 4 + 2]) & M, (pa[3] + row[j * 4 + 3]) & M)
        base = y * w * 4
        for x in range(w):
            at = samples(x)
            if at is None:
                continue
            ww = weight_of(x, at)
            if ww == 0:
                continue
            px = eval_pixel(x, plain, indexed, at, ww)
            o = base + x * 4
            out[o] = px[0]; out[o + 1] = px[1]; out[o + 2] = px[2]; out[o + 3] = px[3]
    return bytes(out)


def filter_color_ref(src, w, h, mode, color):
    # src 为 BGRA 顺序（与 core Image::bgra 一致）；color = 0xRRGGBB
    bf = color & 0xFF
    gf = (color >> 8) & 0xFF
    rf = (color >> 16) & 0xFF
    out = bytearray(src)
    for i in range(w * h):
        o = i * 4
        pb, pg, pr, pa = src[o], src[o + 1], src[o + 2], src[o + 3]
        if mode == 1:
            gray = (pr + pg + pb) // 3 + 1
            out[o + 2] = ((gray * rf) >> 8) & 0xFF
            out[o + 1] = ((gray * gf) >> 8) & 0xFF
            out[o] = ((gray * bf) >> 8) & 0xFF
        elif mode == 17:
            gray = (76 * pr + 150 * pg + 29 * pb) >> 8
            out[o + 2] = ((gray * rf) >> 8) & 0xFF
            out[o + 1] = ((gray * gf) >> 8) & 0xFF
            out[o] = ((gray * bf) >> 8) & 0xFF
        else:
            out[o + 2] = min(255, (pr * rf) >> 7)
            out[o + 1] = min(255, (pg * gf) >> 7)
            out[o] = min(255, (pb * bf) >> 7)
        out[o + 3] = pa
    return bytes(out)


def bgra_from_png(path):
    from PIL import Image
    im = Image.open(path).convert("RGBA")
    w, h = im.size
    rgba = im.tobytes()
    ba = bytearray(len(rgba))
    for i in range(0, len(rgba), 4):
        ba[i] = rgba[i + 2]
        ba[i + 1] = rgba[i + 1]
        ba[i + 2] = rgba[i]
        ba[i + 3] = rgba[i + 3]
    return bytes(ba), w, h


def png_from_bgra(path, bgra, w, h):
    from PIL import Image
    rgba = bytearray(len(bgra))
    for i in range(0, len(bgra), 4):
        rgba[i] = bgra[i + 2]
        rgba[i + 1] = bgra[i + 1]
        rgba[i + 2] = bgra[i]
        rgba[i + 3] = bgra[i + 3]
    Image.frombytes("RGBA", (w, h), bytes(rgba)).save(path)


def main():
    if len(sys.argv) < 6:
        print(__doc__)
        return 2
    if sys.argv[1] == "--gen":
        base, out, mode, color, extra = sys.argv[2], sys.argv[3], int(sys.argv[4], 0), int(sys.argv[5], 0), int(sys.argv[6], 0)
        src, w, h = bgra_from_png(base)
        if mode in (256, 512):
            res = filter_rows_ref(src, w, h, mode == 256, extra)
        else:
            res = filter_color_ref(src, w, h, mode, color)
        png_from_bgra(out, res, w, h)
        print("gen ok", out)
        return 0
    base, cpp, mode, color, extra = sys.argv[1], sys.argv[2], int(sys.argv[3], 0), int(sys.argv[4], 0), int(sys.argv[5], 0)
    src, w, h = bgra_from_png(base)
    if mode in (256, 512):
        ref = filter_rows_ref(src, w, h, mode == 256, extra)
    else:
        ref = filter_color_ref(src, w, h, mode, color)
    got, w2, h2 = bgra_from_png(cpp)
    if (w2, h2) != (w, h):
        print("FAIL size", (w2, h2), "!=", (w, h))
        return 1
    if ref == got:
        print(f"OK mode={mode} color={color:#x} extra={extra:#x} {w}x{h} bytes={len(ref)}")
        return 0
    diff = sum(1 for a, b in zip(ref, got) if a != b)
    print(f"FAIL mode={mode} color={color:#x} extra={extra:#x} diff_bytes={diff}")
    for i, (a, b) in enumerate(zip(ref, got)):
        if a != b:
            p = i // 4
            print(f"  first diff at pixel ({p % w},{p // w}) ch={i % 4} ref={a} got={b}")
            break
    return 1


if __name__ == "__main__":
    sys.exit(main())
