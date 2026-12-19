// VGEmu core — sys35 CG decoders: VSP, PMS (8/16bit), QNT, BMP, PNG/JPEG/WebP
#include "vgemu/sys35.h"

#include <cstring>

#include "vgemu/image_io.h"

#ifndef MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#endif
#include "../third_party/miniz.h"

namespace vgemu {

namespace {
inline uint32_t r16(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }
inline uint32_t r32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

bool decode_vsp(const uint8_t* b, size_t size, Sys35Cg& cg) {
    if (size < 0x3a + 48) return false;
    int x0 = (int)r16(b), y0 = (int)r16(b + 2);
    int xw = (int)r16(b + 4) - x0, yw = (int)r16(b + 6) - y0;
    if (x0 < 0 || x0 > 80 || y0 < 0 || y0 > 400 || xw < 0 || xw > 80 || yw < 0 || yw > 401 || xw == 0 || yw == 0)
        return false;
    cg.kind = Sys35Cg::Indexed;
    cg.fmt = 1;
    cg.x = x0 * 8;
    cg.y = y0;
    cg.w = xw * 8;
    cg.h = yw;
    cg.vsp_bank = b[9];
    cg.pal.assign(256, 0);
    const uint8_t* p = b + 0x0a;
    for (int i = 0; i < 16; ++i) {
        uint8_t bb = p[i * 3 + 0], rr = p[i * 3 + 1], gg = p[i * 3 + 2];
        cg.pal[i] = ((uint32_t)rr * 17 << 16) | ((uint32_t)gg * 17 << 8) | ((uint32_t)bb * 17);
    }
    cg.pic.assign((size_t)cg.w * cg.h, 0);
    std::vector<uint8_t> buf((size_t)yw * 8, 0);
    uint8_t* bc[4];
    uint8_t* bp[4];
    for (int i = 0; i < 4; ++i) {
        bc[i] = buf.data() + (size_t)yw * (i * 2);
        bp[i] = buf.data() + (size_t)yw * (i * 2 + 1);
    }
    const uint8_t* q = b + 0x3a;
    const uint8_t* end = b + size;
    auto rd = [&]() -> int { return q < end ? *q++ : 0; };
    uint8_t mask = 0;
    for (int x = 0; x < xw; ++x) {
        for (int pl = 0; pl < 4; ++pl) {
            int y = 0;
            while (y < yw) {
                int c0 = rd();
                if (c0 >= 0x08) {
                    bc[pl][y] = (uint8_t)c0;
                    y++;
                } else if (c0 == 0x00) {
                    int l = rd() + 1;
                    for (int i = 0; i < l && y < yw; ++i, ++y) bc[pl][y] = bp[pl][y];
                } else if (c0 == 0x01) {
                    int l = rd() + 1;
                    uint8_t b0 = (uint8_t)rd();
                    for (int i = 0; i < l && y < yw; ++i, ++y) bc[pl][y] = b0;
                } else if (c0 == 0x02) {
                    int l = rd() + 1;
                    uint8_t b0 = (uint8_t)rd(), b1 = (uint8_t)rd();
                    for (int i = 0; i < l && y < yw; ++i) {
                        bc[pl][y++] = b0;
                        if (y < yw) bc[pl][y++] = b1;
                    }
                } else if (c0 >= 0x03 && c0 <= 0x05) {
                    int l = rd() + 1;
                    int src = c0 - 3;
                    for (int i = 0; i < l && y < yw; ++i, ++y) bc[pl][y] = (uint8_t)(bc[src][y] ^ mask);
                    mask = 0;
                } else if (c0 == 0x06) {
                    mask = 0xff;
                } else if (c0 == 0x07) {
                    bc[pl][y++] = (uint8_t)rd();
                }
            }
        }
        for (int y = 0; y < yw; ++y) {
            size_t loc = ((size_t)y * xw + x) * 8;
            uint8_t b0 = bc[0][y], b1 = bc[1][y], b2 = bc[2][y], b3 = bc[3][y];
            if (loc + 8 > cg.pic.size()) continue;
            uint8_t* d = cg.pic.data() + loc;
            d[0] = ((b0 >> 7) & 1) | ((b1 >> 6) & 2) | ((b2 >> 5) & 4) | ((b3 >> 4) & 8);
            d[1] = ((b0 >> 6) & 1) | ((b1 >> 5) & 2) | ((b2 >> 4) & 4) | ((b3 >> 3) & 8);
            d[2] = ((b0 >> 5) & 1) | ((b1 >> 4) & 2) | ((b2 >> 3) & 4) | ((b3 >> 2) & 8);
            d[3] = ((b0 >> 4) & 1) | ((b1 >> 3) & 2) | ((b2 >> 2) & 4) | ((b3 >> 1) & 8);
            d[4] = ((b0 >> 3) & 1) | ((b1 >> 2) & 2) | ((b2 >> 1) & 4) | ((b3) & 8);
            d[5] = ((b0 >> 2) & 1) | ((b1 >> 1) & 2) | ((b2) & 4) | ((b3 << 1) & 8);
            d[6] = ((b0 >> 1) & 1) | ((b1) & 2) | ((b2 << 1) & 4) | ((b3 << 2) & 8);
            d[7] = ((b0) & 1) | ((b1 << 1) & 2) | ((b2 << 2) & 4) | ((b3 << 3) & 8);
        }
        for (int i = 0; i < 4; ++i) std::swap(bc[i], bp[i]);
    }
    return true;
}

bool decode_pms8(const uint8_t* b, size_t size, Sys35Cg& cg) {
    if (size < 0x2c) return false;
    int x0 = (int)r32(b + 16), y0 = (int)r32(b + 20), w = (int)r32(b + 24), h = (int)r32(b + 28);
    int dp = (int)r32(b + 32), pp = (int)r32(b + 36), cp = (int)r32(b + 40);
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) return false;
    cg.kind = Sys35Cg::Indexed;
    cg.fmt = 2;
    cg.x = x0;
    cg.y = y0;
    cg.w = w;
    cg.h = h;
    cg.vsp_bank = (int)r16(b + 10);  // pms_bank stored here; caller uses vsp_bank for pms too
    cg.pal.assign(256, 0);
    for (int i = 0; i < 256 && (size_t)pp + i * 3 + 2 < size; ++i)
        cg.pal[i] = ((uint32_t)b[pp + i * 3] << 16) | ((uint32_t)b[pp + i * 3 + 1] << 8) | (uint32_t)b[pp + i * 3 + 2];
    (void)cp;
    cg.pic.assign((size_t)w * h, 0);
    const uint8_t* q = b + dp;
    const uint8_t* end = b + size;
    auto rd = [&]() -> int { return q < end ? *q++ : 0; };
    int scanline = w;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w;) {
            size_t loc = (size_t)y * scanline + x;
            int c0 = rd();
            if (c0 <= 0xf7) {
                cg.pic[loc] = (uint8_t)c0;
                x++;
            } else if (c0 == 0xff) {
                int l = rd() + 3;
                for (int i = 0; i < l && x < w; ++i, ++x) cg.pic[loc + i] = y > 0 ? cg.pic[loc + i - scanline] : 0;
            } else if (c0 == 0xfe) {
                int l = rd() + 3;
                for (int i = 0; i < l && x < w; ++i, ++x) cg.pic[loc + i] = y > 1 ? cg.pic[loc + i - 2 * scanline] : 0;
            } else if (c0 == 0xfd) {
                int l = rd() + 4;
                uint8_t v = (uint8_t)rd();
                for (int i = 0; i < l && x < w; ++i, ++x) cg.pic[loc + i] = v;
            } else if (c0 == 0xfc) {
                int l = (rd() + 3) * 2;
                uint8_t v0 = (uint8_t)rd(), v1 = (uint8_t)rd();
                for (int i = 0; i < l && x < w; i += 2, x += 2) {
                    cg.pic[loc + i] = v0;
                    if (i + 1 < l && x + 1 < w) cg.pic[loc + i + 1] = v1;
                }
            } else {
                cg.pic[loc] = (uint8_t)rd();
                x++;
            }
        }
    }
    return true;
}

bool decode_qnt(const uint8_t* b, size_t size, Sys35Cg& cg) {
    if (size < 48) return false;
    uint32_t rsv0 = r32(b + 4);
    size_t hs;
    int x0, y0, w, h, bpp;
    uint32_t pix_size, alpha_size;
    if (rsv0 == 0) {
        hs = 48;
        x0 = (int)r32(b + 8); y0 = (int)r32(b + 12); w = (int)r32(b + 16); h = (int)r32(b + 20);
        bpp = (int)r32(b + 24);
        pix_size = r32(b + 32); alpha_size = r32(b + 36);
    } else {
        hs = r32(b + 8);
        x0 = (int)r32(b + 12); y0 = (int)r32(b + 16); w = (int)r32(b + 20); h = (int)r32(b + 24);
        bpp = (int)r32(b + 28);
        pix_size = r32(b + 36); alpha_size = r32(b + 40);
    }
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) return false;
    (void)bpp;
    if ((size_t)hs + pix_size > size) return false;
    size_t ew = (size_t)(w + 1) & ~(size_t)1, eh = (size_t)(h + 1) & ~(size_t)1;
    std::vector<uint8_t> raw(ew * eh * 3);
    mz_ulong dlen = raw.size();
    if (mz_uncompress(raw.data(), &dlen, b + hs, pix_size) != MZ_OK) return false;
    cg.kind = Sys35Cg::RGB24;
    cg.x = x0; cg.y = y0; cg.w = w; cg.h = h;
    cg.pic.assign((size_t)w * h * 3, 0);
    std::vector<uint8_t>& pic = cg.pic;
    size_t j = 0;
    for (int i = 2; i >= 0; --i) {
        int y;
        for (y = 0; y < h - 1; y += 2) {
            int x;
            for (x = 0; x < w - 1; x += 2) {
                pic[((size_t)y * w + x) * 3 + i] = raw[j];
                pic[((size_t)(y + 1) * w + x) * 3 + i] = raw[j + 1];
                pic[((size_t)y * w + x + 1) * 3 + i] = raw[j + 2];
                pic[((size_t)(y + 1) * w + x + 1) * 3 + i] = raw[j + 3];
                j += 4;
            }
            if (x != w) {
                pic[((size_t)y * w + x) * 3 + i] = raw[j];
                pic[((size_t)(y + 1) * w + x) * 3 + i] = raw[j + 1];
                j += 4;
            }
        }
        if (y != h) {
            int x;
            for (x = 0; x < w - 1; x += 2) {
                pic[((size_t)y * w + x) * 3 + i] = raw[j];
                pic[((size_t)y * w + x + 1) * 3 + i] = raw[j + 2];
                j += 4;
            }
            if (x != w) {
                pic[((size_t)y * w + x) * 3 + i] = raw[j];
                j += 4;
            }
        }
    }
    if (w > 1) {
        for (int x = 1; x < w; ++x)
            for (int i = 0; i < 3; ++i)
                pic[(size_t)x * 3 + i] = (uint8_t)(pic[(size_t)(x - 1) * 3 + i] - pic[(size_t)x * 3 + i]);
    }
    if (h > 1) {
        for (int y = 1; y < h; ++y) {
            for (int i = 0; i < 3; ++i)
                pic[((size_t)y * w) * 3 + i] = (uint8_t)(pic[((size_t)(y - 1) * w) * 3 + i] - pic[((size_t)y * w) * 3 + i]);
            for (int x = 1; x < w; ++x) {
                for (int i = 0; i < 3; ++i) {
                    int py = pic[((size_t)(y - 1) * w + x) * 3 + i];
                    int px = pic[((size_t)y * w + x - 1) * 3 + i];
                    pic[((size_t)y * w + x) * 3 + i] = (uint8_t)(((py + px) >> 1) - pic[((size_t)y * w + x) * 3 + i]);
                }
            }
        }
    }
    if (alpha_size != 0 && (size_t)hs + pix_size + alpha_size <= size) {
        std::vector<uint8_t> araw(ew * eh);
        dlen = araw.size();
        if (mz_uncompress(araw.data(), &dlen, b + hs + pix_size, alpha_size) == MZ_OK) {
            cg.alpha.assign((size_t)w * h, 0);
            std::vector<uint8_t>& a = cg.alpha;
            size_t i = 0;
            a[0] = araw[i++];
            for (int x = 1; x < w; ++x) a[x] = (uint8_t)(a[x - 1] - araw[i++]);
            if (w % 2) i++;
            for (int y = 1; y < h; ++y) {
                a[(size_t)y * w] = (uint8_t)(a[(size_t)(y - 1) * w] - araw[i++]);
                for (int x = 1; x < w; ++x) {
                    int pax = a[(size_t)y * w + x - 1];
                    int pay = a[(size_t)(y - 1) * w + x];
                    a[(size_t)y * w + x] = (uint8_t)(((pax + pay) >> 1) - araw[i++]);
                }
                if (w % 2) i++;
            }
        }
    }
    return true;
}

bool decode_generic(const uint8_t* b, size_t size, Sys35Cg& cg) {
    Image img;
    if (!decode_image_auto(b, size, img)) return false;
    if (img.width <= 0 || img.height <= 0) return false;
    cg.kind = Sys35Cg::RGB24;
    cg.x = 0;
    cg.y = 0;
    cg.w = img.width;
    cg.h = img.height;
    cg.pic.assign((size_t)cg.w * cg.h * 3, 0);
    for (int i = 0, n = cg.w * cg.h; i < n; ++i) {
        cg.pic[(size_t)i * 3 + 0] = img.bgra[(size_t)i * 4 + 2];
        cg.pic[(size_t)i * 3 + 1] = img.bgra[(size_t)i * 4 + 1];
        cg.pic[(size_t)i * 3 + 2] = img.bgra[(size_t)i * 4 + 0];
    }
    if (img.has_alpha) {
        cg.alpha.resize((size_t)cg.w * cg.h);
        for (int i = 0, n = cg.w * cg.h; i < n; ++i) cg.alpha[(size_t)i] = img.bgra[(size_t)i * 4 + 3];
    }
    return true;
}

}  // namespace

bool sys35_decode_cg(const uint8_t* data, size_t size, Sys35Cg& out) {
    out = Sys35Cg();
    if (!data || size < 8) return false;
    if (data[0] == 'Q' && data[1] == 'N' && data[2] == 'T') return decode_qnt(data, size, out);
    if (data[0] == 'P' && data[1] == 'M' && size >= 44) {
        if (data[6] == 8 && decode_pms8(data, size, out)) return true;
    }
    if (data[0] == 'B' && data[1] == 'M') {
        if (decode_generic(data, size, out)) return true;
    }
    if (decode_vsp(data, size, out)) return true;
    if (data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G') return decode_generic(data, size, out);
    if (data[0] == 0xff && data[1] == 0xd8) return decode_generic(data, size, out);
    if (data[0] == 'R' && data[1] == 'I' && data[2] == 'F' && data[3] == 'F') return decode_generic(data, size, out);
    // last resort
    return decode_generic(data, size, out);
}

}  // namespace vgemu
