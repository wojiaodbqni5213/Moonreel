// KiriKiri 原生图形/音频/KAGParser 类 + 帧推进/渲染/输入（被 krkr_host.cpp 末尾 #include）
// 注意：本文件位于 namespace vgemu 内部。

namespace {

inline Value mk_layer_arg(Vm& v, std::vector<Value>& a, size_t idx) {
    return idx < a.size() ? a[idx] : Value::void_();
}

// KiriKiri 图层在父层内的绘制/命中顺序由 absolute 决定（稳定升序；同值保持创建顺序）。
std::vector<std::shared_ptr<KrkrLayer>> ordered_children(const std::shared_ptr<KrkrLayer>& l) {
    std::vector<std::shared_ptr<KrkrLayer>> out;
    if (!l) return out;
    out = l->children;
    std::stable_sort(out.begin(), out.end(), [](const std::shared_ptr<KrkrLayer>& a, const std::shared_ptr<KrkrLayer>& b) {
        double aa = (a && a->tjs) ? prop_num(a->tjs, "absolute", 0) : 0;
        double ab = (b && b->tjs) ? prop_num(b->tjs, "absolute", 0) : 0;
        return aa < ab;
    });
    return out;
}

// 取参数中的整数
int64_t arg_i(std::vector<Value>& a, size_t i, int64_t def = 0) {
    return i < a.size() ? a[i].asInt() : def;
}

void blit_copy(KrkrBitmap& dst, KrkrBitmap& src, int dx, int dy, int sx, int sy, int sw, int sh, int opacity) {
    if (sw <= 0 || sh <= 0 || opacity <= 0) return;
    for (int y = 0; y < sh; ++y) {
        int ty = dy + y, fy = sy + y;
        if (ty < 0 || ty >= dst.h || fy < 0 || fy >= src.h) continue;
        for (int x = 0; x < sw; ++x) {
            int tx = dx + x, fx = sx + x;
            if (tx < 0 || tx >= dst.w || fx < 0 || fx >= src.w) continue;
            const uint8_t* sp = &src.bgra[((size_t)fy * src.w + fx) * 4];
            uint8_t* dp = &dst.bgra[((size_t)ty * dst.w + tx) * 4];
            int sa = sp[3] * opacity / 255;
            if (sa >= 255) {
                dp[0] = sp[0];
                dp[1] = sp[1];
                dp[2] = sp[2];
                dp[3] = 255;
            } else if (sa > 0) {
                int da = dp[3];
                int oa = sa + da * (255 - sa) / 255;
                for (int c = 0; c < 3; ++c) {
                    int v = (sp[c] * sa + dp[c] * da * (255 - sa) / 255) / (oa ? oa : 1);
                    dp[c] = (uint8_t)std::min(255, std::max(0, v));
                }
                dp[3] = (uint8_t)oa;
            }
        }
    }
}

// fillRect：直接替换像素（color = 0xAARRGGBB，不混合；alpha 原样写入，fillRect(...,0) 即清成透明）
// R11-07 性能：按行/32 位批量写（color==0 时整块 memset），替代逐像素字节循环。
// 献神 ADVScreen 标题构造单帧有 10000x10000 的 KAGEX 离屏 Layer 反复 clear()（每层 400MB），
// 旧实现逐字节写 ~0.4s/次 → 单 tick 8.1s；批量写后降到内存带宽级（~20-40ms/次）。
void fill_rect_replace(KrkrBitmap& bmp, int x, int y, int w, int h, uint32_t color) {
    int x0 = std::max(0, x), y0 = std::max(0, y);
    int x1 = std::min(bmp.w, x + w), y1 = std::min(bmp.h, y + h);
    if (x0 >= x1 || y0 >= y1) return;
    const int n = x1 - x0;
    if (color == 0u && x0 == 0 && n == bmp.w) {  // Layer.clear()/fillRect 全层清透明
        std::memset(bmp.bgra.data() + (size_t)y0 * bmp.w * 4, 0, (size_t)n * (size_t)(y1 - y0) * 4);
        return;
    }
    const uint8_t b = (uint8_t)(color & 0xFF), g = (uint8_t)((color >> 8) & 0xFF), r = (uint8_t)((color >> 16) & 0xFF),
                  a = (uint8_t)((color >> 24) & 0xFF);
    const uint8_t px[4] = {b, g, r, a};
    for (int py = y0; py < y1; ++py) {
        uint8_t* dp = bmp.bgra.data() + ((size_t)py * bmp.w + x0) * 4;
        if (n >= 4) {
            for (int i = 0; i < 4; ++i) { dp[i * 4 + 0] = px[0]; dp[i * 4 + 1] = px[1]; dp[i * 4 + 2] = px[2]; dp[i * 4 + 3] = px[3]; }
            int filled = 4;  // 倍增拷贝：已填充前缀 4→8→16→… 像素，O(log n) 次 memcpy
            while (filled < n) {
                const int c = std::min(filled, n - filled);
                std::memcpy(dp + (size_t)filled * 4, dp, (size_t)c * 4);
                filled += c;
            }
        } else {
            for (int i = 0; i < n; ++i) {
                dp[i * 4 + 0] = px[0]; dp[i * 4 + 1] = px[1]; dp[i * 4 + 2] = px[2]; dp[i * 4 + 3] = px[3];
            }
        }
    }
}

// colorRect：按 opacity 混合 RGB（color 的 0x00RRGGBB 部分，alpha 由 opacity 参数给出）
void fill_rect(KrkrBitmap& bmp, int x, int y, int w, int h, uint32_t color, int opacity) {
    uint8_t r = (uint8_t)((color >> 16) & 0xFF), g = (uint8_t)((color >> 8) & 0xFF), b = (uint8_t)(color & 0xFF);
    if (opacity <= 0) return;
    int x0 = std::max(0, x), y0 = std::max(0, y);
    int x1 = std::min(bmp.w, x + w), y1 = std::min(bmp.h, y + h);
    for (int py = y0; py < y1; ++py) {
        for (int px = x0; px < x1; ++px) {
            uint8_t* dp = &bmp.bgra[((size_t)py * bmp.w + px) * 4];
            if (opacity >= 255) {
                dp[0] = b;
                dp[1] = g;
                dp[2] = r;
                dp[3] = 255;
            } else {
                int sa = opacity;
                int da = dp[3];
                int oa = sa + da * (255 - sa) / 255;
                dp[0] = (uint8_t)((b * sa + dp[0] * da * (255 - sa) / 255) / (oa ? oa : 1));
                dp[1] = (uint8_t)((g * sa + dp[1] * da * (255 - sa) / 255) / (oa ? oa : 1));
                dp[2] = (uint8_t)((r * sa + dp[2] * da * (255 - sa) / 255) / (oa ? oa : 1));
                dp[3] = (uint8_t)oa;
            }
        }
    }
}

// 近似字体度量：全角字符宽 = |height|，半角 = |height|/2（KiriKiri 等宽字体排版）
bool is_wide_codepoint(uint32_t cp) {
    return (cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0xA4CF) || (cp >= 0xAC00 && cp <= 0xD7A3) ||
           (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0xFE30 && cp <= 0xFE4F) || (cp >= 0xFF00 && cp <= 0xFF60) ||
           (cp >= 0xFFE0 && cp <= 0xFFE6) || (cp >= 0x20000 && cp <= 0x3FFFD);
}

uint32_t next_codepoint(const std::string& s, size_t& i) {
    unsigned char c = (unsigned char)s[i];
    uint32_t cp = c;
    size_t len = 1;
    if (c >= 0xF0) { len = 4; cp = c & 7u; }
    else if (c >= 0xE0) { len = 3; cp = c & 0xFu; }
    else if (c >= 0xC0) { len = 2; cp = c & 0x1Fu; }
    if (i + len > s.size()) len = 1;
    for (size_t k = 1; k < len; ++k) cp = (cp << 6) | ((unsigned char)s[i + k] & 0x3Fu);
    i += len;
    return cp;
}

int approx_text_width(const std::string& utf8, int font_height) {
    int h = font_height < 0 ? -font_height : font_height;
    if (h <= 0) h = 24;
    int w = 0;
    for (size_t i = 0; i < utf8.size();) {
        uint32_t cp = next_codepoint(utf8, i);
        w += is_wide_codepoint(cp) ? h : (h + 1) / 2;
    }
    return w;
}

// 字体规格（对应 Layer.font / Font 实例属性）
struct KrkrFontSpec {
    std::string face;
    int height = 24;
    bool bold = false, italic = false, antialias = true;
};

KrkrFontSpec font_spec_of(const std::shared_ptr<tjs2::Object>& fo) {
    KrkrFontSpec f;
    if (!fo) return f;
    f.face = prop_str(fo, "face", "");
    int h = (int)prop_num(fo, "height", 24);
    if (h < 0) h = -h;
    if (h <= 0) h = 24;
    f.height = h;
    f.bold = prop_num(fo, "bold", 0) != 0;
    f.italic = prop_num(fo, "italic", 0) != 0;
    f.antialias = prop_num(fo, "antialias", 1) != 0;
    return f;
}

// 把 8bit 覆盖度掩码按颜色/不透明度混合到 BGRA 位图（直通 alpha）
void blend_mask(KrkrBitmap& bmp, int dx, int dy, const uint8_t* mask, int mw, int mh, uint32_t color, int opacity) {
    if (opacity <= 0 || mw <= 0 || mh <= 0) return;
    uint8_t cr = (uint8_t)((color >> 16) & 0xFF), cg = (uint8_t)((color >> 8) & 0xFF), cb = (uint8_t)(color & 0xFF);
    for (int y = 0; y < mh; ++y) {
        int ty = dy + y;
        if (ty < 0 || ty >= bmp.h) continue;
        const uint8_t* mrow = mask + (size_t)y * mw;
        for (int x = 0; x < mw; ++x) {
            int cov = mrow[x];
            if (cov <= 0) continue;
            int tx = dx + x;
            if (tx < 0 || tx >= bmp.w) continue;
            int sa = cov * opacity / 255;
            if (sa <= 0) continue;
            uint8_t* dp = &bmp.bgra[((size_t)ty * bmp.w + tx) * 4];
            if (sa >= 255) {
                dp[0] = cb;
                dp[1] = cg;
                dp[2] = cr;
                dp[3] = 255;
            } else {
                int da = dp[3];
                int oa = sa + da * (255 - sa) / 255;
                int inv = 255 - sa;
                dp[0] = (uint8_t)((cb * sa + dp[0] * da * inv / 255) / (oa ? oa : 1));
                dp[1] = (uint8_t)((cg * sa + dp[1] * da * inv / 255) / (oa ? oa : 1));
                dp[2] = (uint8_t)((cr * sa + dp[2] * da * inv / 255) / (oa ? oa : 1));
                dp[3] = (uint8_t)oa;
            }
        }
    }
}

// 袋文字/描边掩码：对字形 alpha 做半径 radius 的圆形最大值膨胀（近似 KiriKiri TVPChBlurCopy）
void dilate_mask(const KrkrGlyph& g, int radius, int level, std::vector<uint8_t>& out, int& ow, int& oh) {
    int wd = radius < 1 ? 1 : radius;
    ow = g.width + wd * 2;
    oh = g.height + wd * 2;
    out.assign((size_t)ow * oh, 0);
    int scale = level >= 128 ? 255 : (level <= 0 ? 255 : level * 2);
    if (scale > 255) scale = 255;
    std::vector<std::pair<int, int>> offs;
    for (int dy = -wd; dy <= wd; ++dy)
        for (int dx = -wd; dx <= wd; ++dx)
            if (dx * dx + dy * dy <= wd * wd) offs.emplace_back(dx, dy);
    for (int y = 0; y < oh; ++y) {
        for (int x = 0; x < ow; ++x) {
            int best = 0;
            for (auto& o : offs) {
                int sx = x - wd + o.first, sy = y - wd + o.second;
                if (sx < 0 || sy < 0 || sx >= g.width || sy >= g.height) continue;
                int v = g.alpha[(size_t)sy * g.width + sx];
                if (v > best) best = v;
            }
            out[(size_t)y * ow + x] = (uint8_t)(best * scale / 255);
        }
    }
}

// 确保 Layer 的位图与 imageWidth/imageHeight（或 width/height）一致；尺寸变化时保留重叠区域
std::shared_ptr<KrkrBitmap> ensure_layer_bmp(Vm& v, const Value& tv, const std::shared_ptr<KrkrLayer>& l,
                                            bool* freshly_zeroed = nullptr) {
    if (freshly_zeroed) *freshly_zeroed = false;
    if (!l) return nullptr;
    int iw = (int)prop_num(tv.o, "imageWidth", 0);
    int ih = (int)prop_num(tv.o, "imageHeight", 0);
    if (iw <= 0) iw = (int)prop_num(tv.o, "width", 0);
    if (ih <= 0) ih = (int)prop_num(tv.o, "height", 0);
    if (iw <= 0 || ih <= 0) {
        if (!l->bmp) l->bmp = std::make_shared<KrkrBitmap>();
        return l->bmp;
    }
    if (!l->bmp) {
        l->bmp = std::make_shared<KrkrBitmap>();
        l->bmp->resize(iw, ih);
        if (freshly_zeroed) *freshly_zeroed = true;  // 新分配（bgra.assign 已全 0）
    } else if (l->bmp->w != iw || l->bmp->h != ih) {
        auto nb = std::make_shared<KrkrBitmap>();
        nb->resize(iw, ih);
        int cw = std::min(iw, l->bmp->w), ch = std::min(ih, l->bmp->h);
        for (int y = 0; y < ch; ++y)
            std::memcpy(&nb->bgra[(size_t)y * iw * 4], &l->bmp->bgra[(size_t)y * l->bmp->w * 4], (size_t)cw * 4);
        if (freshly_zeroed) *freshly_zeroed = (cw <= 0 || ch <= 0);
        l->bmp = nb;
    }
    return l->bmp;
}

}  // namespace

const KrkrGlyph* KrkrHost::fetch_glyph(uint32_t cp, const std::string& face, int height, bool bold, bool italic,
                                       bool antialias) {
    if (height <= 0) height = 24;
    if (height > 512) height = 512;
    char kb[64];
    std::snprintf(kb, sizeof kb, "\x1f%d\x1f%d%d%d\x1f%u", height, (int)bold, (int)italic, (int)antialias, (unsigned)cp);
    std::string key = face;
    key += kb;
    auto it = glyph_cache_.find(key);
    if (it != glyph_cache_.end()) return &it->second;
    KrkrGlyph g;
    bool ok = false;
    if (glyph_raster_) ok = glyph_raster_(cp, face, height, bold, italic, antialias, g);
    if (!ok || g.width <= 0 || g.height <= 0 || g.alpha.size() < (size_t)g.width * g.height) {
        // 无光栅器/缺字形：保留 advance（若光栅器给出），否则按等宽近似
        if (!ok) g = KrkrGlyph{};
        g.width = g.height = 0;
        g.alpha.clear();
    }
    if (g.advance <= 0) g.advance = is_wide_codepoint(cp) ? height : (height + 1) / 2;
    if (g.ascent <= 0) g.ascent = (int)(height * 0.88);
    auto res = glyph_cache_.emplace(std::move(key), std::move(g));
    return &res.first->second;
}

int KrkrHost::measure_text_width(const std::string& utf8, const std::string& face, int height, bool bold,
                                 bool italic, bool antialias) {
    int w = 0;
    for (size_t i = 0; i < utf8.size();) {
        uint32_t cp = next_codepoint(utf8, i);
        if (cp == '\n' || cp == '\r') continue;
        const KrkrGlyph* g = fetch_glyph(cp, face, height, bold, italic, antialias);
        w += g->advance;
    }
    return w;
}

void KrkrHost::register_graphics_natives() {
    // ---------------- Bitmap ----------------
    auto bmp_cls = vm_.define_native_class("Bitmap", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto* h = host_of(v);
        auto bmp = std::make_shared<KrkrBitmap>();
        int w = (int)arg_i(a, 0, 0), hh = (int)arg_i(a, 1, 0);
        if (w > 0 && hh > 0) bmp->resize(w, hh);
        int id = h->next_id_++;
        h->bitmaps_[id] = bmp;
        set_prop(tv.o.get(), "host_id", I(id));
        set_prop(tv.o.get(), "width", I(bmp->w));
        set_prop(tv.o.get(), "height", I(bmp->h));
        return Value::void_();
    });
    auto bmp_get = [](Vm& v, const Value& tv) -> std::shared_ptr<KrkrBitmap> {
        auto* h = host_of(v);
        int id = (int)v.get_property(tv, "host_id").asInt();
        auto it = h->bitmaps_.find(id);
        return it == h->bitmaps_.end() ? nullptr : it->second;
    };
    vm_.define_native_method(bmp_cls, "setSize", [bmp_get](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto b = bmp_get(v, tv);
        if (!b) return Value::void_();
        b->resize((int)arg_i(a, 0), (int)arg_i(a, 1));
        set_prop(tv.o.get(), "width", I(b->w));
        set_prop(tv.o.get(), "height", I(b->h));
        return Value::void_();
    });
    vm_.define_native_method(bmp_cls, "fill", [bmp_get](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto b = bmp_get(v, tv);
        if (b) b->fill((uint32_t)arg_i(a, 0));
        return Value::void_();
    });
    vm_.define_native_method(bmp_cls, "loadImage", [bmp_get](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto b = bmp_get(v, tv);
        if (!b || a.empty()) return Value::void_();
        std::string name = a[0].asString();
        std::vector<uint8_t> raw;
        if (!host_of(v)->read_storage(name, raw)) {
            host_of(v)->log_line("[Bitmap.loadImage] not found: " + name);
            return Value::void_();
        }
        Image img;
        std::string err;
        if (!KrkrHost::decode_image(raw.data(), raw.size(), img, &err)) {
            host_of(v)->log_line("[Bitmap.loadImage] decode failed: " + name + " (" + err + ")");
            return Value::void_();
        }
        b->w = img.width;
        b->h = img.height;
        b->bgra = std::move(img.bgra);
        set_prop(tv.o.get(), "width", I(b->w));
        set_prop(tv.o.get(), "height", I(b->h));
        return Value::void_();
    });
    vm_.define_native_method(bmp_cls, "copyRect", [bmp_get](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto b = bmp_get(v, tv);
        if (!b || a.size() < 8) return Value::void_();
        Value srcv = a[2];
        int sid = (int)v.get_property(srcv, "host_id").asInt();
        auto it = host_of(v)->bitmaps_.find(sid);
        if (it == host_of(v)->bitmaps_.end()) return Value::void_();
        blit_copy(*b, *it->second, (int)arg_i(a, 0), (int)arg_i(a, 1), (int)arg_i(a, 3), (int)arg_i(a, 4),
                  (int)arg_i(a, 5), (int)arg_i(a, 6), a.size() > 7 ? (int)arg_i(a, 7, 255) : 255);
        return Value::void_();
    });
    vm_.define_native_method(bmp_cls, "operateRect", [bmp_get](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto b = bmp_get(v, tv);
        if (!b || a.size() < 8) return Value::void_();
        Value srcv = a[2];
        int sid = (int)v.get_property(srcv, "host_id").asInt();
        auto it = host_of(v)->bitmaps_.find(sid);
        if (it == host_of(v)->bitmaps_.end()) return Value::void_();
        blit_copy(*b, *it->second, (int)arg_i(a, 0), (int)arg_i(a, 1), (int)arg_i(a, 3), (int)arg_i(a, 4),
                  (int)arg_i(a, 5), (int)arg_i(a, 6), a.size() > 7 ? (int)arg_i(a, 7, 255) : 255);
        return Value::void_();
    });
    vm_.define_native_method(bmp_cls, "getPixel", [bmp_get](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto b = bmp_get(v, tv);
        if (!b) return I(0);
        int x = (int)arg_i(a, 0), y = (int)arg_i(a, 1);
        if (x < 0 || y < 0 || x >= b->w || y >= b->h) return I(0);
        const uint8_t* p = &b->bgra[((size_t)y * b->w + x) * 4];
        return I(((int64_t)p[2] << 16) | ((int64_t)p[1] << 8) | p[0]);
    });
    vm_.define_native_method(bmp_cls, "getMainPixel", [bmp_get](Vm& v, const Value& tv, std::vector<Value>& a) {
        return I(0);
    });
    vm_.define_native_method(bmp_cls, "saveImage", [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
    vm_.define_native_method(bmp_cls, "flipUD", [bmp_get](Vm& v, const Value& tv, std::vector<Value>&) {
        auto b = bmp_get(v, tv);
        if (!b) return Value::void_();
        for (int y = 0; y < b->h / 2; ++y)
            for (int x = 0; x < b->w * 4; ++x)
                std::swap(b->bgra[(size_t)y * b->w * 4 + x], b->bgra[(size_t)(b->h - 1 - y) * b->w * 4 + x]);
        return Value::void_();
    });
    vm_.define_native_method(bmp_cls, "flipLR", [bmp_get](Vm& v, const Value& tv, std::vector<Value>&) {
        auto b = bmp_get(v, tv);
        if (!b) return Value::void_();
        for (int y = 0; y < b->h; ++y)
            for (int x = 0; x < b->w / 2; ++x) {
                uint8_t* p1 = &b->bgra[((size_t)y * b->w + x) * 4];
                uint8_t* p2 = &b->bgra[((size_t)y * b->w + (b->w - 1 - x)) * 4];
                for (int c = 0; c < 4; ++c) std::swap(p1[c], p2[c]);
            }
        return Value::void_();
    });
    for (const char* m : {"loadImages", "blit", "stretchBlit", "saveImage", "clear", "convertType"}) {
        vm_.define_native_method(bmp_cls, m, [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
    }
    vm_.set_global("Bitmap", Value::object(bmp_cls));

    // ---------------- Layer ----------------
    auto layer_cls = vm_.define_native_class("Layer", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto* h = host_of(v);
        auto layer = std::make_shared<KrkrLayer>();
        layer->id = h->next_id_++;
        layer->tjs = tv.o;
        h->layers_[layer->id] = layer;
        h->layer_by_obj_[tv.o.get()] = layer;
        set_prop(tv.o.get(), "host_id", I(layer->id));
        set_prop(tv.o.get(), "left", I(0));
        set_prop(tv.o.get(), "top", I(0));
        set_prop(tv.o.get(), "width", I(0));
        set_prop(tv.o.get(), "height", I(0));
        set_prop(tv.o.get(), "opacity", I(255));
        // 渲染默认 visible=1：保留 round9 回归基线（献神开场汉化组通知层等脚本从不显式置 visible，依赖默认可见被绘制；
        // 默认 0 会让献神开场通知/甘神 Logo 动画缺层）。真实 krkr2 默认 Visible=false 的差异由 explicit_visible +
        // find_front_layer 的模板层过滤兜底（命中测试不拦截），并在 onPaint 上以 CallOnPaint 语义贴近 krkr2（见 render/update）。
        set_prop(tv.o.get(), "visible", I(1));
        set_prop(tv.o.get(), "type", S("ltOpaque"));
        set_prop(tv.o.get(), "children", Value::object(h->vm_.make_array()));
        set_prop(tv.o.get(), "parent", Value::void_());
        set_prop(tv.o.get(), "imageWidth", I(0));
        set_prop(tv.o.get(), "imageHeight", I(0));
        set_prop(tv.o.get(), "imageLeft", I(0));
        set_prop(tv.o.get(), "imageTop", I(0));
        set_prop(tv.o.get(), "isPrimary", I(0));
        set_prop(tv.o.get(), "absolute", I(0));
        set_prop(tv.o.get(), "face", I(0));
        set_prop(tv.o.get(), "hasImage", I(0));
        set_prop(tv.o.get(), "nodeVisible", I(1));
        set_prop(tv.o.get(), "nodeEnabled", I(1));
        set_prop(tv.o.get(), "enabled", I(1));  // 原生 Layer.enabled（nodeEnabled 的别名，ButtonLayer 依赖）
        set_prop(tv.o.get(), "focusable", I(0));
        set_prop(tv.o.get(), "hitType", I(0));
        // KiriKiri 默认 hitThreshold=16（alpha < 16 的透明像素不命中；主图层为 0）
        set_prop(tv.o.get(), "hitThreshold", I(16));
        set_prop(tv.o.get(), "showMode", I(0));
        set_prop(tv.o.get(), "name", S(""));
        set_prop(tv.o.get(), "id", I(0));
        set_prop(tv.o.get(), "cursor", I(0));
        set_prop(tv.o.get(), "window", (a.size() > 0 && a[0].isObj()) ? a[0] : Value::void_());
        Value font_cls_v = v.get_global("Font");
        if (font_cls_v.isObj() && font_cls_v.o->is_class) {
            Value fv = v.new_instance(font_cls_v.o, {});
            set_prop(tv.o.get(), "font", fv);
        }
        // 挂到父图层（args[1]）；parent 为 null 且有窗口（args[0]）时成为该窗口的主图层（isPrimary）
        std::shared_ptr<KrkrLayer> parent;
        if (a.size() > 1 && a[1].isObj() && !a[1].isVoid()) {
            int pid = (int)v.get_property(a[1], "host_id").asInt();
            auto it = h->layers_.find(pid);
            if (it != h->layers_.end()) parent = it->second;
        }
        if (!parent && a.size() > 0 && a[0].isObj()) {
            // parent=null：新建一个图层管理器并以此层为主图层（KiriKiri: AttachPrimary）。
            // 窗口自身的 primaryLayer 若尚未设置则指向它；之后创建的 null-parent 层作为额外根层参与渲染。
            layer->is_primary = true;
            layer->explicit_visible = true;
            set_prop(tv.o.get(), "visible", I(1));
            set_prop(tv.o.get(), "isPrimary", I(1));
            set_prop(tv.o.get(), "hitThreshold", I(0));
            h->root_layers_.push_back(layer);
            if (!h->primary_layer_) h->primary_layer_ = layer;
            Value cur_pl = v.get_property(a[0], "primaryLayer");
            if (!cur_pl.isObj()) {
                set_prop(a[0].o.get(), "primaryLayer", tv);
            }
        }
        if (parent) {
            layer->parent = parent;
            parent->children.push_back(layer);
            set_prop(tv.o.get(), "parent", Value::object(parent->tjs));
            if (parent->tjs) {
                Value ch = v.get_property(Value::object(parent->tjs), "children");
                if (ch.isObj() && ch.o->type_tag == "Array") ch.o->arr.push_back(Value::object(tv.o));
            }
        }
        return Value::void_();
    });
    auto layer_of = [](Vm& v, const Value& tv) -> std::shared_ptr<KrkrLayer> {
        auto* h = host_of(v);
        int id = (int)v.get_property(tv, "host_id").asInt();
        auto it = h->layers_.find(id);
        return it == h->layers_.end() ? nullptr : it->second;
    };
    // setPos(left, top, width=void, height=void)：KiriKiri 允许同时设置尺寸（KAGLayer.assignImages 传 4 个参数）
    vm_.define_native_method(layer_cls, "setPos", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        if (std::getenv("VG_TRACE_PAINT"))
            std::fprintf(stderr, "[setPos] id=%lld x=%lld y=%lld\n", (long long)v.get_property(tv, "host_id").asInt(),
                         (long long)arg_i(a, 0), (long long)arg_i(a, 1));
        set_prop(tv.o.get(), "left", a.size() > 0 ? a[0] : I(0));
        set_prop(tv.o.get(), "top", a.size() > 1 ? a[1] : I(0));
        if (a.size() > 2 && !a[2].isVoid()) set_prop(tv.o.get(), "width", a[2]);
        if (a.size() > 3 && !a[3].isVoid()) set_prop(tv.o.get(), "height", a[3]);
        return Value::void_();
    });
    vm_.define_native_method(layer_cls, "setImagePos", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        if (a.size() > 0) set_prop(tv.o.get(), "imageLeft", a[0]);
        if (a.size() > 1) set_prop(tv.o.get(), "imageTop", a[1]);
        return Value::void_();
    });
    // finalize：从父图层摘除并失效（KAG 的 invalidate linkObject / 重建按钮依赖此行为）
    vm_.define_native_method(layer_cls, "finalize", [](Vm& v, const Value& tv, std::vector<Value>&) {
        auto* h = host_of(v);
        int id = (int)v.get_property(tv, "host_id").asInt();
        auto it = h->layers_.find(id);
        if (it == h->layers_.end()) return Value::void_();
        auto l = it->second;
        if (l->parent) {
            auto& ch = l->parent->children;
            ch.erase(std::remove(ch.begin(), ch.end(), l), ch.end());
        }
        auto& rl = h->root_layers_;
        rl.erase(std::remove(rl.begin(), rl.end(), l), rl.end());
        if (h->primary_layer_ == l) h->primary_layer_.reset();
        if (h->capture_owner_ == l) h->capture_owner_.reset();
        if (h->hover_layer_ == l) h->hover_layer_.reset();
        l->parent.reset();
        l->children.clear();
        l->tjs.reset();
        h->layers_.erase(it);
        return Value::void_();
    });
    vm_.define_native_method(layer_cls, "setSize", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        set_prop(tv.o.get(), "width", a.size() > 0 ? a[0] : I(0));
        set_prop(tv.o.get(), "height", a.size() > 1 ? a[1] : I(0));
        return Value::void_();
    });
    vm_.define_native_method(layer_cls, "setImageSize", [layer_of](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto l = layer_of(v, tv);
        int w = (int)arg_i(a, 0), h = (int)arg_i(a, 1);
        set_prop(tv.o.get(), "imageWidth", I(w));
        set_prop(tv.o.get(), "imageHeight", I(h));
        if (l) {
            if (!l->bmp) l->bmp = std::make_shared<KrkrBitmap>();
            if (l->bmp->w != w || l->bmp->h != h) l->bmp->resize(w, h);
        }
        return Value::void_();
    });
    vm_.define_native_method(layer_cls, "setSizeToImageSize", [layer_of](Vm& v, const Value& tv, std::vector<Value>&) {
        auto l = layer_of(v, tv);
        int iw = (int)prop_num(tv.o, "imageWidth", 0), ih = (int)prop_num(tv.o, "imageHeight", 0);
        if ((iw <= 0 || ih <= 0) && l && l->bmp) {
            iw = l->bmp->w;
            ih = l->bmp->h;
        }
        set_prop(tv.o.get(), "width", I(iw));
        set_prop(tv.o.get(), "height", I(ih));
        return Value::void_();
    });
    vm_.define_native_method(layer_cls, "loadImages", [layer_of](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto l = layer_of(v, tv);
        if (!l || a.empty()) return Value::void_();
        // 支持 loadImages(storage, key) 与 loadImages(elm 字典) 两种调用方式
        std::string name;
        if (a[0].isObj() && a[0].o->type_tag == "Dictionary") {
            Value st = v.get_property(a[0], "storage");
            if (!st.isVoid()) name = st.asString();
        } else if (!a[0].isVoid()) {
            name = a[0].asString();
        }
        if (name.empty()) {
            if (std::getenv("VG_TRACE_RENDER")) {
                std::string keys;
                if (a[0].isObj() && a[0].o->type_tag == "Dictionary")
                    for (auto& k : a[0].o->dict_order) keys += k + "='" + a[0].o->dict[k].asString() + "' ";
                std::fprintf(stderr, "[layer] loadImages empty name args=%zu dict=%s\n", a.size(), keys.c_str());
            }
            return Value::void_();
        }
        // R12-03 性能：解码结果缓存（按 storage 名；只缓存不可变解码像素，每个 Layer 仍拿独立 bgra 拷贝，
        // 因此后续 drawText/fillRect 改写互不影响）。KAGEX 反复用 loadImages 加载同名按钮/Logo/菜单图，
        // 重负载实测 f4890 单 tick 31 次 loadImages 合计 ~9.7s（VG_TRACE_PROF 字符串键版），是标题/ADV 构造的真实热点。
        // VG_NO_LOADIMG_CACHE=1 关闭；VG_TRACE_LOADIMG=1 打印每次加载/命中/耗时统计（未设 env 时零输出）。
        static const bool li_diag = std::getenv("VG_TRACE_LOADIMG") != nullptr;
        static const bool li_nocache = std::getenv("VG_NO_LOADIMG_CACHE") != nullptr;
        struct LoadImgCache {
            std::unordered_map<std::string, std::shared_ptr<KrkrBitmap>> m;
            size_t bytes = 0;
        };
        static LoadImgCache lic;
        static unsigned long long li_calls = 0, li_hits = 0, li_miss = 0;
        static double li_hit_ms = 0, li_miss_ms = 0;
        static bool li_reg = []() {
            std::atexit([]() {
                if (std::getenv("VG_TRACE_LOADIMG"))
                    std::fprintf(stderr, "[loadimg.stats] calls=%llu hits=%llu miss=%llu hit_ms=%.1f miss_ms=%.1f\n", li_calls,
                                 li_hits, li_miss, li_hit_ms, li_miss_ms);
            });
            return true;
        }();
        (void)li_reg;
        const auto lt0 = std::chrono::steady_clock::now();
        auto li_finish = [&](const char* tag, const char* nm, int w, int h, size_t rawsz) {
            if (!li_diag) return;
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - lt0).count();
            std::fprintf(stderr, "[loadimg] %s '%s' %dx%d raw=%zu ms=%.1f\n", tag, nm, w, h, rawsz, ms);
        };
        ++li_calls;
        if (!li_nocache) {
            auto ci = lic.m.find(name);
            if (ci != lic.m.end() && ci->second) {
                const KrkrBitmap& c = *ci->second;
                l->bmp = std::make_shared<KrkrBitmap>();
                l->bmp->w = c.w;
                l->bmp->h = c.h;
                l->bmp->bgra = c.bgra;
                set_prop(tv.o.get(), "imageWidth", I(c.w));
                set_prop(tv.o.get(), "imageHeight", I(c.h));
                set_prop(tv.o.get(), "imageLeft", I(0));
                set_prop(tv.o.get(), "imageTop", I(0));
                set_prop(tv.o.get(), "hasImage", I(1));
                ++li_hits;
                if (li_diag) li_hit_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - lt0).count();
                li_finish("hit", name.c_str(), c.w, c.h, 0);
                return Value::void_();
            }
        }
        std::vector<uint8_t> raw;
        if (!host_of(v)->read_storage(name, raw)) {
            host_of(v)->log_line("[Layer.loadImages] not found: " + name);
            if (std::getenv("VG_TRACE_RENDER")) std::fprintf(stderr, "[layer] loadImages NOT FOUND '%s' id=%d\n", name.c_str(), l->id);
            return Value::void_();
        }
        Image img;
        std::string err;
        if (!KrkrHost::decode_image(raw.data(), raw.size(), img, &err)) {
            host_of(v)->log_line("[Layer.loadImages] decode failed: " + name + " (" + err + ")");
            return Value::void_();
        }
        if (std::getenv("VG_TRACE_RENDER"))
            std::fprintf(stderr, "[layer] loadImages '%s' -> id=%d %dx%d first=%02x%02x%02x%02x\n", name.c_str(), l->id,
                         img.width, img.height, img.bgra.size() > 3 ? img.bgra[0] : 0, img.bgra.size() > 3 ? img.bgra[1] : 0,
                         img.bgra.size() > 3 ? img.bgra[2] : 0, img.bgra.size() > 3 ? img.bgra[3] : 0);
        l->bmp = std::make_shared<KrkrBitmap>();
        l->bmp->w = img.width;
        l->bmp->h = img.height;
        l->bmp->bgra = std::move(img.bgra);
        ++li_miss;
        if (!li_nocache && !l->bmp->bgra.empty()) {
            const size_t bytes = l->bmp->bgra.size();
            static const size_t kCacheCap = (size_t)512 * 1024 * 1024;
            if (lic.bytes + bytes > kCacheCap) {
                lic.m.clear();
                lic.bytes = 0;
            }
            auto cp = std::make_shared<KrkrBitmap>();
            cp->w = l->bmp->w;
            cp->h = l->bmp->h;
            cp->bgra = l->bmp->bgra;
            lic.m[name] = cp;
            lic.bytes += bytes;
        }
        if (li_diag) li_miss_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - lt0).count();
        li_finish("load", name.c_str(), l->bmp->w, l->bmp->h, raw.size());
        set_prop(tv.o.get(), "imageWidth", I(l->bmp->w));
        set_prop(tv.o.get(), "imageHeight", I(l->bmp->h));
        set_prop(tv.o.get(), "imageLeft", I(0));
        set_prop(tv.o.get(), "imageTop", I(0));
        set_prop(tv.o.get(), "hasImage", I(1));
        return Value::void_();
    });
    vm_.define_native_method(layer_cls, "loadProvinceImage", [layer_of](Vm& v, const Value& tv, std::vector<Value>& a) {
        return Value::void_();
    });
    // clear(color=0xAARRGGBB)：用指定颜色整体替换图层主图像（默认 0x00000000 = 清为全透明）。
    // KAG EX 系作品在重绘标签/文字前调用（如 甘神様の恋祭 SystemWindow.Tag.setTagName 的 `.clear(0x00000000)` + drawText）。
    vm_.define_native_method(layer_cls, "clear", [layer_of](Vm& v, const Value& tv, std::vector<Value>& a) {
        int face = (int)prop_num(tv.o, "face", 0);
        if (face == 2 || face == 3) return Value::void_();
        auto l = layer_of(v, tv);
        bool freshly_zeroed = false;
        auto bmp = ensure_layer_bmp(v, tv, l, &freshly_zeroed);
        if (!bmp || bmp->w <= 0 || bmp->h <= 0) return Value::void_();
        const uint32_t color = a.empty() || a[0].isVoid() ? 0u : (uint32_t)arg_i(a, 0);
        // 刚 resize 出的新位图已是全 0（transparent black），clear(0) 不必再写一遍
        if (!(color == 0u && freshly_zeroed)) fill_rect_replace(*bmp, 0, 0, bmp->w, bmp->h, color);
        if (std::getenv("VG_TRACE_LAYER"))
            std::fprintf(stderr, "[clear] id=%d %dx%d color=%08x\n", l ? l->id : -1, bmp->w, bmp->h, color);
        return Value::void_();
    });
    vm_.define_native_method(layer_cls, "fillRect", [layer_of](Vm& v, const Value& tv, std::vector<Value>& a) {
        // dfMask(2) / dfProvince(3)：只作用于遮罩/领域图，不影响主图像
        int face = (int)prop_num(tv.o, "face", 0);
        if (std::getenv("VG_TRACE_LAYER"))
            std::fprintf(stderr, "[fillRect] id=%d face=%d x=%lld y=%lld w=%lld h=%lld color=%08llx\n",
                         (int)v.get_property(tv, "host_id").asInt(), face, (long long)arg_i(a, 0),
                         (long long)arg_i(a, 1), (long long)arg_i(a, 2), (long long)arg_i(a, 3),
                         (unsigned long long)(uint32_t)arg_i(a, 4));
        if (face == 2 || face == 3) return Value::void_();
        auto l = layer_of(v, tv);
        auto bmp = ensure_layer_bmp(v, tv, l);
        if (!bmp) return Value::void_();
        // 颜色格式：0xAARRGGBB（KiriKiri 格式），直接替换像素
        fill_rect_replace(*bmp, (int)arg_i(a, 0), (int)arg_i(a, 1), (int)arg_i(a, 2), (int)arg_i(a, 3),
                          (uint32_t)arg_i(a, 4));
        return Value::void_();
    });
    vm_.define_native_method(layer_cls, "colorRect", [layer_of](Vm& v, const Value& tv, std::vector<Value>& a) {
        int face = (int)prop_num(tv.o, "face", 0);
        if (std::getenv("VG_TRACE_LAYER"))
            std::fprintf(stderr, "[colorRect] id=%d face=%d x=%lld y=%lld w=%lld h=%lld color=%08llx op=%lld\n",
                         (int)v.get_property(tv, "host_id").asInt(), face, (long long)arg_i(a, 0),
                         (long long)arg_i(a, 1), (long long)arg_i(a, 2), (long long)arg_i(a, 3),
                         (unsigned long long)(uint32_t)arg_i(a, 4), (long long)arg_i(a, 5, 255));
        if (face == 2 || face == 3) return Value::void_();
        auto l = layer_of(v, tv);
        auto bmp = ensure_layer_bmp(v, tv, l);
        if (!bmp) return Value::void_();
        // colorRect(x,y,w,h,color,opacity=255)：按 opacity 混合 RGB（color 为 0xRRGGBB）
        uint32_t color = (uint32_t)arg_i(a, 4);
        int opacity = a.size() > 5 ? (int)arg_i(a, 5, 255) : 255;
        fill_rect(*bmp, (int)arg_i(a, 0), (int)arg_i(a, 1), (int)arg_i(a, 2), (int)arg_i(a, 3), color, opacity);
        return Value::void_();
    });
    auto layer_font_spec = [](Vm& v, const Value& tv) -> KrkrFontSpec {
        Value f = v.get_property(tv, "font");
        if (f.isObj()) return font_spec_of(f.o);
        return KrkrFontSpec{};
    };
    // drawText(x, y, text, color, opacity=255, aa=true, shadowlevel=0, shadowcolor=0, shadowwidth=0, shadowofsx=0, shadowofsy=0)
    // 语义对照 krkr2 tTJSNI_BaseLayer::DrawText：y 为行顶，基线在 y+ascent；shadowlevel=255&&width==0 为普通阴影，
    // 其余非 0 为袋文字（按 width 半径膨胀的描边/模糊掩码）。
    vm_.define_native_method(layer_cls, "drawText", [layer_of, layer_font_spec](Vm& v, const Value& tv, std::vector<Value>& a) {
        if (a.size() < 4) return Value::void_();
        int face = (int)prop_num(tv.o, "face", 0);
        if (face == 2 || face == 3) return Value::void_();  // dfMask / dfProvince 不影响主图像
        auto l = layer_of(v, tv);
        auto bmp = ensure_layer_bmp(v, tv, l);
        if (!bmp) return Value::void_();
        int x = (int)arg_i(a, 0), y = (int)arg_i(a, 1);
        std::string text = a[2].asString();
        uint32_t color = (uint32_t)arg_i(a, 3) & 0xFFFFFFu;
        int opacity = a.size() > 4 ? (int)arg_i(a, 4, 255) : 255;
        if (opacity <= 0) return Value::void_();
        if (opacity > 255) opacity = 255;
        bool aa = a.size() > 5 ? a[5].truthy() : true;
        int shlevel = a.size() > 6 ? (int)arg_i(a, 6, 0) : 0;
        uint32_t shcolor = a.size() > 7 ? ((uint32_t)arg_i(a, 7, 0) & 0xFFFFFFu) : 0;
        int shwidth = a.size() > 8 ? (int)arg_i(a, 8, 0) : 0;
        int shofsx = a.size() > 9 ? (int)arg_i(a, 9, 0) : 0;
        int shofsy = a.size() > 10 ? (int)arg_i(a, 10, 0) : 0;
        KrkrFontSpec fs = layer_font_spec(v, tv);
        auto* h = host_of(v);
        const char* text_trace_from = std::getenv("VG_TRACE_TEXT_FROM");
        const bool trace_text = std::getenv("VG_TRACE_TEXT") != nullptr &&
                                (!text_trace_from || (uint64_t)std::strtoull(text_trace_from, nullptr, 10) <= h->frame_no_);
        if (trace_text)
            std::fprintf(stderr, "[drawText] layer=%d face='%s' h=%d bold=%d x=%d y=%d color=%06x op=%d shl=%d shw=%d text='%s' bmp=%dx%d\n",
                         (int)v.get_property(tv, "host_id").asInt(), fs.face.c_str(), fs.height, (int)fs.bold, x, y,
                         color, opacity, shlevel, shwidth, text.c_str(), bmp->w, bmp->h);
        int pen = x;
        std::vector<uint8_t> outline;
        for (size_t i = 0; i < text.size();) {
            uint32_t cp = next_codepoint(text, i);
            if (cp == '\n' || cp == '\r') continue;
            const KrkrGlyph* g = h->fetch_glyph(cp, fs.face, fs.height, fs.bold, fs.italic, aa);
            if (std::getenv("VG_TRACE_TEXT_GLYPHS"))
                std::fprintf(stderr, "[drawText]   cp=%04x glyph=%dx%d origin=(%d,%d) adv=%d asc=%d alpha=%zu\n",
                             (unsigned)cp, g->width, g->height, g->origin_x, g->origin_y, g->advance, g->ascent, g->alpha.size());
            if (g->width > 0 && g->height > 0 && !g->alpha.empty()) {
                int gx = pen + g->origin_x, gy = y + g->origin_y;
                if (shlevel != 0) {
                    if (shlevel == 255 && shwidth == 0) {
                        blend_mask(*bmp, gx + shofsx, gy + shofsy, g->alpha.data(), g->width, g->height, shcolor, opacity);
                    } else {
                        int ow = 0, oh = 0;
                        dilate_mask(*g, std::abs(shwidth), shlevel, outline, ow, oh);
                        int wd = shwidth < 0 ? -shwidth : shwidth;
                        if (wd < 1) wd = 1;
                        blend_mask(*bmp, gx - wd + shofsx, gy - wd + shofsy, outline.data(), ow, oh, shcolor, opacity);
                    }
                }
                blend_mask(*bmp, gx, gy, g->alpha.data(), g->width, g->height, color, opacity);
            }
            pen += g->advance;
        }
        return Value::void_();
    });
    vm_.define_native_method(layer_cls, "getTextWidth", [layer_font_spec](Vm& v, const Value& tv, std::vector<Value>& a) {
        if (a.empty()) return I(0);
        KrkrFontSpec fs = layer_font_spec(v, tv);
        return I((int64_t)host_of(v)->measure_text_width(a[0].asString(), fs.face, fs.height, fs.bold, fs.italic,
                                                         fs.antialias));
    });
    vm_.define_native_method(layer_cls, "getTextHeight", [layer_font_spec](Vm& v, const Value& tv, std::vector<Value>& a) {
        return I((int64_t)layer_font_spec(v, tv).height);
    });
    vm_.define_native_method(layer_cls, "copyRect", [layer_of](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto l = layer_of(v, tv);
        if (!l || a.size() < 7) return Value::void_();
        int sid = (int)v.get_property(a[2], "host_id").asInt();
        auto it = host_of(v)->layers_.find(sid);
        if (it == host_of(v)->layers_.end() || !it->second->bmp) return Value::void_();
        auto dst = ensure_layer_bmp(v, tv, l);
        if (!dst) return Value::void_();
        blit_copy(*dst, *it->second->bmp, (int)arg_i(a, 0), (int)arg_i(a, 1), (int)arg_i(a, 3), (int)arg_i(a, 4),
                  (int)arg_i(a, 5), (int)arg_i(a, 6), a.size() > 7 ? (int)arg_i(a, 7, 255) : 255);
        return Value::void_();
    });
    vm_.define_native_method(layer_cls, "operateRect", [layer_of](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto l = layer_of(v, tv);
        if (!l || a.size() < 7) return Value::void_();
        int sid = (int)v.get_property(a[2], "host_id").asInt();
        auto it = host_of(v)->layers_.find(sid);
        if (it == host_of(v)->layers_.end() || !it->second->bmp) return Value::void_();
        auto dst = ensure_layer_bmp(v, tv, l);
        if (!dst) return Value::void_();
        blit_copy(*dst, *it->second->bmp, (int)arg_i(a, 0), (int)arg_i(a, 1), (int)arg_i(a, 3), (int)arg_i(a, 4),
                  (int)arg_i(a, 5), (int)arg_i(a, 6), a.size() > 7 ? (int)arg_i(a, 7, 255) : 255);
        return Value::void_();
    });
    vm_.define_native_method(layer_cls, "clearImage", [layer_of](Vm& v, const Value& tv, std::vector<Value>&) {
        auto l = layer_of(v, tv);
        auto bmp = ensure_layer_bmp(v, tv, l);
        if (bmp) std::fill(bmp->bgra.begin(), bmp->bgra.end(), 0);
        return Value::void_();
    });
    vm_.define_native_method(layer_cls, "freeImage", [layer_of](Vm& v, const Value& tv, std::vector<Value>&) {
        auto l = layer_of(v, tv);
        if (l) l->bmp.reset();
        set_prop(tv.o.get(), "imageWidth", I(0));
        set_prop(tv.o.get(), "imageHeight", I(0));
        set_prop(tv.o.get(), "hasImage", I(0));
        return Value::void_();
    });
    vm_.define_native_method(layer_cls, "flipUD", [layer_of](Vm& v, const Value& tv, std::vector<Value>&) { return Value::void_(); });
    vm_.define_native_method(layer_cls, "flipLR", [layer_of](Vm& v, const Value& tv, std::vector<Value>&) { return Value::void_(); });
    vm_.define_native_method(layer_cls, "getMainPixel", [](Vm& v, const Value&, std::vector<Value>&) { return I(0); });
    // 领域/遮罩像素查询：未实现领域图时返回 0（KAGEX BaseLayer.GetProvincePixel 依赖返回整数，不能是 void）
    vm_.define_native_method(layer_cls, "getProvincePixel", [](Vm& v, const Value&, std::vector<Value>&) { return I(0); });
    vm_.define_native_method(layer_cls, "getMaskPixel", [](Vm& v, const Value&, std::vector<Value>&) { return I(0); });
    vm_.define_native_method(layer_cls, "setMode", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        if (!a.empty()) set_prop(tv.o.get(), "type", a[0]);
        return Value::void_();
    });
    vm_.define_native_method(layer_cls, "focus", [](Vm& v, const Value& tv, std::vector<Value>&) {
        if (prop_num(tv.o, "focusable", 0) != 0) {
            Value win = v.get_property(tv, "window");
            if (win.isObj()) set_prop(win.o.get(), "focusedLayer", tv);
        }
        return Value::void_();
    });
    vm_.define_native_method(layer_cls, "bringToFront", [](Vm& v, const Value& tv, std::vector<Value>&) { return Value::void_(); });
    vm_.define_native_method(layer_cls, "bringToBack", [](Vm& v, const Value& tv, std::vector<Value>&) { return Value::void_(); });
    vm_.define_native_method(layer_cls, "beginTransition", [layer_of](Vm& v, const Value& tv, std::vector<Value>& a) {
        // beginTransition(method, withchildren, src, elm)：异步转场（对应 krkr2 tTJSNI_BaseLayer::StartTransition）。
        // 立即返回；经过 options.time（毫秒，缺省 0）后在 tick 中由 process_transitions() 完成：
        // 1) 有 src 时执行原生 Exchange（交换两图层在树中的位置、可见性与坐标，withchildren 时连同子层归属一起交换）
        // 2) 回调 onTransitionCompleted(dest, src)（KAG/Sprite 在其内部复位 _isTransition、触发 transition_end 等）。
        // time<=0 时立即完成（等价于旧同步行为）。
        // 注意：Sprite.beginTransition 在 super.beginTransition(...) 返回后才置 _isTransition = true，
        // 因此 time>0 时不能在此处同步回调 onTransitionCompleted，否则 _isTransition 永远为 true。
        Value src = a.size() > 2 ? a[2] : Value::void_();
        if (std::getenv("VG_TRACE_KAG_TAGS"))
            std::fprintf(stderr, "[layer] beginTransition args=%zu srcObj=%d\n", a.size(), (int)(src.isObj()));
        bool with_children = a.size() > 1 ? a[1].truthy() : true;
        auto self = layer_of(v, tv);
        std::shared_ptr<KrkrLayer> src_layer;
        if (src.isObj()) {
            int sid = (int)v.get_property(src, "host_id").asInt();
            auto it = host_of(v)->layers_.find(sid);
            if (it != host_of(v)->layers_.end()) src_layer = it->second;
        }
        double time_ms = 0;
        if (a.size() > 3 && a[3].isObj()) {
            Value t = v.get_property(a[3], "time");
            if (!t.isVoid()) time_ms = t.asReal();
        }

        auto* h = host_of(v);
        KrkrHost::PendingTransition pt;
        pt.with_children = with_children;
        pt.method = a.empty() ? std::string() : a[0].asString();
        pt.self_layer = self;
        pt.src_layer = src_layer;
        pt.self_obj = tv;
        pt.src_obj = src;
        // 仅对 TJS 的 Sprite 类启用异步转场：Sprite.beginTransition 在 super.beginTransition(...) 返回后才置 _isTransition = true，
        // 同步回调 onTransitionCompleted 会被 _isTransition = true 覆盖导致永久处于转场中（献神 START 后卡 waitUpdate）；
        // 其他 KAG3/KAGEX 类型保持原来的同步立即完成（星相町等回归不变）。
        if (self && src_layer && self != src_layer && time_ms > 0.0 && self->tjs && self->tjs->cls_name == "Sprite") {
            if (time_ms > 600000.0) time_ms = 600000.0;
            pt.end_ms = h->now_ms_ + (uint64_t)time_ms;
            // 同一层已有未完成转场：先立即完成旧转场（krkr2 脚本通常先 stopTransition；此处兜底）。
            std::vector<KrkrHost::PendingTransition> superseded, keep;
            for (auto& p : h->pending_transitions_) {
                if (p.self_obj.isObj() && tv.isObj() && p.self_obj.o == tv.o) superseded.push_back(std::move(p));
                else keep.push_back(std::move(p));
            }
            h->pending_transitions_ = std::move(keep);
            for (auto& p : superseded) h->complete_transition(std::move(p));
            h->pending_transitions_.push_back(std::move(pt));
            if (std::getenv("VG_TRACE_KAG_TAGS"))
                std::fprintf(stderr, "[layer] beginTransition scheduled method='%s' time=%.0fms\n",
                             a.empty() ? "" : a[0].asString().c_str(), time_ms);
            return Value::void_();
        }
        h->complete_transition(std::move(pt));
        return Value::void_();
    });
    vm_.define_native_method(layer_cls, "stopTransition", [](Vm& v, const Value& tv, std::vector<Value>&) {
        // 停止转场：立即完成该层正在进行的转场（Exchange + onTransitionCompleted），
        // 避免 KAG/Sprite 的 _isTransition 永久为真。
        auto* h = host_of(v);
        std::vector<KrkrHost::PendingTransition> hit, keep;
        for (auto& p : h->pending_transitions_) {
            if (p.self_obj.isObj() && tv.isObj() && p.self_obj.o == tv.o) hit.push_back(std::move(p));
            else keep.push_back(std::move(p));
        }
        h->pending_transitions_ = std::move(keep);
        for (auto& p : hit) h->complete_transition(std::move(p));
        return Value::void_();
    });
    // assignImages(src)：复制另一图层的图像与图像尺寸/位置（KiriKiri 原生 AssignImages；不复制 visible/opacity/left/top）
    auto layer_assign_images = [](Vm& v, const Value& tv, std::vector<Value>& a) {
        if (a.empty() || !a[0].isObj()) return Value::void_();
        Value sv = a[0];
        if (tv.o.get() == sv.o.get()) return Value::void_();
        for (const char* k : {"width", "height", "imageWidth", "imageHeight", "imageLeft", "imageTop", "type", "face",
                              "hasImage", "showMode"}) {
            Value pv = v.get_property(sv, k);
            if (!pv.isVoid()) set_prop(tv.o.get(), k, pv);
        }
        int sid = (int)v.get_property(sv, "host_id").asInt();
        int did = (int)v.get_property(tv, "host_id").asInt();
        auto* h = host_of(v);
        auto sit = h->layers_.find(sid), dit = h->layers_.find(did);
        if (sit != h->layers_.end() && dit != h->layers_.end()) {
            if (sit->second->bmp) {
                auto nb = std::make_shared<KrkrBitmap>();
                nb->w = sit->second->bmp->w;
                nb->h = sit->second->bmp->h;
                nb->bgra = sit->second->bmp->bgra;
                dit->second->bmp = nb;
            } else {
                dit->second->bmp.reset();
            }
        }
        return Value::void_();
    };
    vm_.define_native_method(layer_cls, "assignImages", layer_assign_images);
    vm_.define_native_method(layer_cls, "assign", layer_assign_images);
    // affineCopy(src, sleft, stop, swidth, sheight, affine, A..F, type=stNearest, clear=false)
    // KiriKiri 2 tTJSNI_BaseLayer::AffineCopy(matrix) 语义（自写最近邻/双线性采样）：
    //   源矩形内坐标 (x,y)（左上 (0,0)，像素 1x1）映射到目标 x' = a*x + c*y + tx, y' = b*x + d*y + ty。
    //   affine=false 时 6 参数为目标上 源左上/右上/左下 三点的坐标 (x0,y0,x1,y1,x2,y2)。
    //   type 低 4 位：0=最近邻，1/2=双线性；0x10(stRefNoClip)=源越界时取最近边缘像素。
    //   clear=true 先以中性色（全透明）清空目标图层。AffineLayer.onPaint 用它把 _image 旋转/缩放合成到自身。
    vm_.define_native_method(layer_cls, "affineCopy", [layer_of](Vm& v, const Value& tv, std::vector<Value>& a) {
        if (a.size() < 12) return Value::void_();
        auto l = layer_of(v, tv);
        if (!l) return Value::void_();
        int face = (int)prop_num(tv.o, "face", 0);
        if (face == 2 || face == 3) return Value::void_();
        auto dst = ensure_layer_bmp(v, tv, l);
        if (!dst || dst->w <= 0 || dst->h <= 0) return Value::void_();
        Value sv = a[0];
        if (!sv.isObj()) return Value::void_();
        int sid = (int)v.get_property(sv, "host_id").asInt();
        auto* h = host_of(v);
        auto it = h->layers_.find(sid);
        if (it == h->layers_.end() || !it->second->bmp) return Value::void_();
        const KrkrBitmap& src = *it->second->bmp;
        if (src.w <= 0 || src.h <= 0) return Value::void_();
        const int sl = (int)arg_i(a, 1), st = (int)arg_i(a, 2);
        const double sw = a[3].asReal(), sh = a[4].asReal();
        if (sw <= 0 || sh <= 0) return Value::void_();
        const bool affine = a[5].truthy();
        double A, B, C, D, E, F;
        if (affine) {
            A = a[6].asReal(); B = a[7].asReal(); C = a[8].asReal();
            D = a[9].asReal(); E = a[10].asReal(); F = a[11].asReal();
        } else {
            const double x0 = a[6].asReal(), y0 = a[7].asReal(), x1 = a[8].asReal(), y1 = a[9].asReal(),
                         x2 = a[10].asReal(), y2 = a[11].asReal();
            A = (x1 - x0) / sw; B = (y1 - y0) / sw;
            C = (x2 - x0) / sh; D = (y2 - y0) / sh;
            E = x0; F = y0;
        }
        const int type = a.size() > 12 ? (int)arg_i(a, 12) : 0;
        const bool linear = (type & 0xF) == 1 || (type & 0xF) == 2 || (type & 0xF) == 3;
        const bool noclip = (type & 0x10) != 0;
        const bool clear = a.size() > 13 && a[13].truthy();
        if (clear) std::fill(dst->bgra.begin(), dst->bgra.end(), 0);
        const double det = A * D - B * C;
        if (std::fabs(det) < 1e-12) return Value::void_();
        double bx0 = 1e30, by0 = 1e30, bx1 = -1e30, by1 = -1e30;
        const double cx[4] = {0, sw, 0, sw}, cy[4] = {0, 0, sh, sh};
        for (int k = 0; k < 4; ++k) {
            const double px = A * cx[k] + C * cy[k] + E, py = B * cx[k] + D * cy[k] + F;
            bx0 = std::min(bx0, px); bx1 = std::max(bx1, px);
            by0 = std::min(by0, py); by1 = std::max(by1, py);
        }
        const int ix0 = std::max(0, (int)std::floor(bx0)), ix1 = std::min(dst->w, (int)std::ceil(bx1));
        const int iy0 = std::max(0, (int)std::floor(by0)), iy1 = std::min(dst->h, (int)std::ceil(by1));
        const double inv_det = 1.0 / det;
        const int swi = (int)sw, shi = (int)sh;
        auto put_pixel = [](uint8_t* d, double sr, double sg, double sb, double sa) {
            if (sa <= 0.0) return;
            if (sa > 255.0) sa = 255.0;
            if (sa >= 254.5) {
                if (d[3] == 0 || d[3] == 255) {
                    d[0] = (uint8_t)(sb + 0.5); d[1] = (uint8_t)(sg + 0.5); d[2] = (uint8_t)(sr + 0.5); d[3] = 255;
                    return;
                }
            }
            const double da = d[3] / 255.0, oa = sa / 255.0 + da * (1.0 - sa / 255.0);
            if (oa <= 0.0) return;
            d[0] = (uint8_t)std::min(255.0, std::max(0.0, (sb * (sa / 255.0) + d[0] * da * (1.0 - sa / 255.0)) / oa + 0.5));
            d[1] = (uint8_t)std::min(255.0, std::max(0.0, (sg * (sa / 255.0) + d[1] * da * (1.0 - sa / 255.0)) / oa + 0.5));
            d[2] = (uint8_t)std::min(255.0, std::max(0.0, (sr * (sa / 255.0) + d[2] * da * (1.0 - sa / 255.0)) / oa + 0.5));
            d[3] = (uint8_t)std::min(255.0, oa * 255.0 + 0.5);
        };
        for (int dy = iy0; dy < iy1; ++dy) {
            uint8_t* drow = dst->bgra.data() + (size_t)dy * dst->w * 4;
            for (int dx = ix0; dx < ix1; ++dx) {
                const double px = dx + 0.5 - E, py = dy + 0.5 - F;
                const double u = (D * px - C * py) * inv_det;  // 源相对坐标（像素左上为 0）
                const double v = (-B * px + A * py) * inv_det;
                if (!linear) {
                    int sx = (int)std::floor(u), sy = (int)std::floor(v);
                    if (sx < 0 || sy < 0 || sx >= swi || sy >= shi) {
                        if (!noclip) continue;
                        sx = std::min(swi - 1, std::max(0, sx)); sy = std::min(shi - 1, std::max(0, sy));
                    }
                    const int bx = sl + sx, by = st + sy;
                    if (bx < 0 || by < 0 || bx >= src.w || by >= src.h) continue;
                    const uint8_t* s = &src.bgra[((size_t)by * src.w + bx) * 4];
                    put_pixel(drow + (size_t)dx * 4, s[2], s[1], s[0], s[3]);
                } else {
                    const double fx = u - 0.5, fy = v - 0.5;
                    if (!noclip && (fx < -0.5 || fy < -0.5 || fx > swi - 0.5 || fy > shi - 0.5)) continue;
                    const int x0i = (int)std::floor(fx), y0i = (int)std::floor(fy);
                    const double tx = fx - x0i, ty = fy - y0i;
                    double acc[4] = {0, 0, 0, 0};
                    for (int j = 0; j < 4; ++j) {
                        int sx = x0i + (j & 1), sy = y0i + (j >> 1);
                        const double wgt = ((j & 1) ? tx : 1.0 - tx) * ((j >> 1) ? ty : 1.0 - ty);
                        if (sx < 0 || sy < 0 || sx >= swi || sy >= shi) {
                            if (!noclip) continue;
                            sx = std::min(swi - 1, std::max(0, sx)); sy = std::min(shi - 1, std::max(0, sy));
                        }
                        const int bx = sl + sx, by = st + sy;
                        if (bx < 0 || by < 0 || bx >= src.w || by >= src.h) continue;
                        const uint8_t* s = &src.bgra[((size_t)by * src.w + bx) * 4];
                        const double sa = s[3] * wgt;
                        acc[0] += s[2] * sa; acc[1] += s[1] * sa; acc[2] += s[0] * sa; acc[3] += sa;
                    }
                    if (acc[3] <= 0.0) continue;
                    put_pixel(drow + (size_t)dx * 4, acc[0] / acc[3], acc[1] / acc[3], acc[2] / acc[3], acc[3]);
                }
            }
        }
        return Value::void_();
    });
    vm_.define_native_method(layer_cls, "startMove", [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
    vm_.define_native_method(layer_cls, "stopMove", [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
    vm_.define_native_method(layer_cls, "setClip", [](Vm& v, const Value& tv, std::vector<Value>& a) { return Value::void_(); });
    vm_.define_native_method(layer_cls, "add", [layer_of](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto l = layer_of(v, tv);
        if (l && !a.empty() && a[0].isObj()) {
            int cid = (int)v.get_property(a[0], "host_id").asInt();
            auto it = host_of(v)->layers_.find(cid);
            if (it != host_of(v)->layers_.end()) {
                it->second->parent = l;
                l->children.push_back(it->second);
                Value ch = v.get_property(tv, "children");
                if (ch.isObj() && ch.o->type_tag == "Array") ch.o->arr.push_back(a[0]);
            }
        }
        return Value::void_();
    });
    vm_.define_native_method(layer_cls, "remove", [layer_of](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto l = layer_of(v, tv);
        if (l && !a.empty()) {
            int cid = (int)v.get_property(a[0], "host_id").asInt();
            l->children.erase(std::remove_if(l->children.begin(), l->children.end(),
                                             [cid](const std::shared_ptr<KrkrLayer>& c) { return c->id == cid; }),
                              l->children.end());
        }
        return Value::void_();
    });
    // update()：krkr2 kag.update / tTJSNI_BaseLayer::UpdateByScript —— 置 CallOnPaint，下次绘制前触发一次 onPaint。
    // 区分 onPaint 语义：KAGEX 系（星相町 BaseLayer/TitleObject）用 onPaint 的 PaintFlag 驱动鼠标悬停/按钮点击，
    // 只有 update() 之后才应触发 onPaint（若每帧无条件触发，DefaultAction 每帧进入 Wait(200) 忙等）。
    vm_.define_native_method(layer_cls, "update", [layer_of](Vm& v, const Value& tv, std::vector<Value>&) {
        if (auto l = layer_of(v, tv)) l->call_on_paint = true;
        return Value::void_();
    });
    vm_.define_native_method(layer_cls, "setVisible", [layer_of](Vm& v, const Value& tv, std::vector<Value>& a) {
        if (auto l = layer_of(v, tv)) l->explicit_visible = true;
        set_prop(tv.o.get(), "visible", I(!a.empty() && a[0].truthy() ? 1 : 0));
        return Value::void_();
    });
    // 其余 Layer 原生方法（暂为无操作占位，保证脚本流程可推进）
    for (const char* m : {"adjustGamma", "affineBlend", "affinePile", "blendRect", "convertType",
                          "copy9Patch", "copyFromBitmapToMainImage", "copyToBitmapFromMainImage", "doBoxBlur",
                          "doGrayScale", "doUserSelect", "drawGlyph", "dump", "focusNext", "focusPrev",
                          "gaussianBlur", "getEscHeightX", "getEscHeightY", "getEscWidthX", "getEscWidthY",
                          "getGlyphDrawRect", "getLayerAt", "getList",
                          "independMainImage", "independProvinceImage", "light", "mapPrerenderedFont",
                          "moveBefore", "moveBehind", "pileRect", "piledCopy", "releaseCapture", "releaseTouchCapture",
                          "removeMode", "saveLayerImage", "setAttentionPos", "setCursorPos",
                          "setMainPixel", "setMaskPixel", "setProvincePixel", "stretchBlend", "stretchCopy",
                          "stretchPile", "unmapPrerenderedFont", "onBeforeFocus", "onBlur", "onClick",
                          "onDoubleClick", "onFocus", "onKeyDown", "onKeyPress", "onKeyUp",
                          "onMouseDown", "onMouseEnter", "onMouseLeave", "onMouseMove", "onMouseUp",
                          "onMouseWheel", "onMultiTouch", "onNodeDisabled", "onNodeEnabled", "onPaint",
                          "onSearchNextFocusable", "onSearchPrevFocusable", "onTouchDown", "onTouchMove",
                          "onTouchRotate", "onTouchScaling", "onTouchUp", "onTransitionCompleted",
                          "onFadeCompleted", "onStatusChanged"}) {
        vm_.define_native_method(layer_cls, m, [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
    }
    // 原生 Layer.onHitTest(x, y, b)：返回 b（KAG3 子类 `return super.onHitTest(x, y, b)` 依赖此语义）
    vm_.define_native_method(layer_cls, "onHitTest", [](Vm& v, const Value&, std::vector<Value>& a) {
        return a.size() > 2 ? a[2] : Value::integer(1);
    });
    // GdiPlus 插件（gdiplus.dll）最小宿主：Appearance 画笔/画刷状态 + Layer 矢量绘制方法（无操作桩，
    // 仅保证 KAG EX 脚本的窗口装饰代码路径不抛异常；文本/矩形仍由 drawText/fillRect 正常绘制）。
    {
        auto gp_cls = vm_.define_native_class("GdiPlus", [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
        auto app_cls = vm_.define_native_class("Appearance", [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
        for (const char* m : {"addBrush", "addPen", "clear", "addLine", "addPath", "setTransform"}) {
            vm_.define_native_method(app_cls, m, [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
        }
        set_prop(gp_cls.get(), "Appearance", Value::object(app_cls));
        vm_.set_global("GdiPlus", Value::object(gp_cls));
        for (const char* m : {"drawPolygon", "drawArc", "drawLines", "drawBeziers", "drawLine", "drawRectangle",
                              "fillPolygon", "fillPath", "fillClosedCurve", "drawClosedCurve", "drawCurve", "drawPath",
                              "drawEllipse", "fillEllipse"}) {
            vm_.define_native_method(layer_cls, m, [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
        }
    }
    vm_.set_global("Layer", Value::object(layer_cls));

    // ---------------- Window ----------------
    auto win_cls = vm_.define_native_class("Window", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto* h = host_of(v);
        int w = (int)arg_i(a, 0, 0), hh = (int)arg_i(a, 1, 0);
        if (w <= 0) w = h->win_w_;
        if (hh <= 0) hh = h->win_h_;
        h->win_w_ = w;
        h->win_h_ = hh;
        set_prop(tv.o.get(), "width", I(w));
        set_prop(tv.o.get(), "height", I(hh));
        set_prop(tv.o.get(), "visible", I(1));
        set_prop(tv.o.get(), "left", I(0));
        set_prop(tv.o.get(), "top", I(0));
        // KiriKiri 的 Window 本身不创建图层：第一个 parent=null 的 new Layer(win, null) 成为主图层
        // （KAG3 的 fore.base），Window.primaryLayer 指向它
        set_prop(tv.o.get(), "primaryLayer", Value::void_());
        set_prop(tv.o.get(), "focusedLayer", Value::void_());
        // 窗口菜单（KAG3 的 menu.add(...) 用）
        Value mi_cls = v.get_global("MenuItem");
        if (mi_cls.isObj() && mi_cls.o->is_class) {
            Value menu = v.new_instance(mi_cls.o, {tv, S("")});
            set_prop(tv.o.get(), "menu", menu);
        }
        set_prop(tv.o.get(), "title", S(""));
        set_prop(tv.o.get(), "zoom", I(100));
        set_prop(tv.o.get(), "zoomNumer", I(1));
        set_prop(tv.o.get(), "zoomDenom", I(1));
        set_prop(tv.o.get(), "pxWidth", I(w));
        set_prop(tv.o.get(), "pxHeight", I(hh));
        set_prop(tv.o.get(), "mouseCursor", I(0));
        set_prop(tv.o.get(), "innerWidth", I(w));
        set_prop(tv.o.get(), "innerHeight", I(hh));
        set_prop(tv.o.get(), "scWidth", I(w));
        set_prop(tv.o.get(), "scHeight", I(hh));
        set_prop(tv.o.get(), "fullScreen", I(0));
        set_prop(tv.o.get(), "fullScreened", I(0));
        set_prop(tv.o.get(), "maximized", I(0));
        set_prop(tv.o.get(), "borderStyle", I(2));
        set_prop(tv.o.get(), "visible", I(1));
        set_prop(tv.o.get(), "focused", I(1));
        set_prop(tv.o.get(), "active", I(1));
        // 原生静态属性 Window.mainWindow 指向最近创建的窗口（KAG 脚本直接访问 Window.mainWindow.setSize 等）
        Value wcls = v.get_global("Window");
        if (wcls.isObj()) set_prop(wcls.o.get(), "mainWindow", tv);
        h->main_window_ = tv.o;
        return Value::void_();
    });
    // KiriKiri 的 Window.add 只是把对象登记到窗口的对象表（用于 compact 等），不改变图层树：
    // KAG 的图层在 new Layer(win, parent) 时已挂到父层/主层，这里保持无操作。
    vm_.define_native_method(win_cls, "add", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        return Value::void_();
    });
    vm_.define_native_method(win_cls, "remove", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        return Value::void_();
    });
    vm_.define_native_method(win_cls, "update", [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
    vm_.define_native_method(win_cls, "setPos", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        set_prop(tv.o.get(), "left", a.size() > 0 ? a[0] : I(0));
        set_prop(tv.o.get(), "top", a.size() > 1 ? a[1] : I(0));
        return Value::void_();
    });
    // 窗口尺寸变更：同步 TJS 属性、主图层尺寸与宿主输出帧尺寸（KAG3 在构造时按 scWidth/scHeight 调用 setInnerSize）
    auto apply_win_size = [](Vm& v, const Value& tv, int w, int hh) {
        if (w <= 0 || hh <= 0) return;
        set_prop(tv.o.get(), "width", I(w));
        set_prop(tv.o.get(), "height", I(hh));
        set_prop(tv.o.get(), "innerWidth", I(w));
        set_prop(tv.o.get(), "innerHeight", I(hh));
        set_prop(tv.o.get(), "scWidth", I(w));
        set_prop(tv.o.get(), "scHeight", I(hh));
        Value pl = v.get_property(tv, "primaryLayer");
        if (pl.isObj()) {
            set_prop(pl.o.get(), "width", I(w));
            set_prop(pl.o.get(), "height", I(hh));
            int pid = (int)v.get_property(pl, "host_id").asInt();
            auto* h = host_of(v);
            auto it = h->layers_.find(pid);
            if (it != h->layers_.end()) {
                it->second->w = w;
                it->second->h = hh;
            }
        }
        auto* h = host_of(v);
        h->win_w_ = w;
        h->win_h_ = hh;
    };
    vm_.define_native_method(win_cls, "setInnerSize", [apply_win_size](Vm& v, const Value& tv, std::vector<Value>& a) {
        apply_win_size(v, tv, (int)arg_i(a, 0, 0), (int)arg_i(a, 1, 0));
        return Value::void_();
    });
    vm_.define_native_method(win_cls, "setSize", [apply_win_size](Vm& v, const Value& tv, std::vector<Value>& a) {
        apply_win_size(v, tv, (int)arg_i(a, 0, 0), (int)arg_i(a, 1, 0));
        return Value::void_();
    });
    vm_.define_native_method(win_cls, "getInnerSize", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto r = v.make_object("Rect");
        set_prop(r.get(), "left", I(0));
        set_prop(r.get(), "top", I(0));
        set_prop(r.get(), "right", I((int64_t)prop_num(tv.o, "width", 0)));
        set_prop(r.get(), "bottom", I((int64_t)prop_num(tv.o, "height", 0)));
        return Value::object(r);
    });
    vm_.define_native_method(win_cls, "setZoom", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        if (a.size() >= 2) {
            set_prop(tv.o.get(), "zoomNumer", a[0]);
            set_prop(tv.o.get(), "zoomDenom", a[1]);
            int64_t d = a[1].asInt();
            set_prop(tv.o.get(), "zoom", I(d != 0 ? (int64_t)(a[0].asReal() * 100.0 / (double)d) : 100));
        } else if (!a.empty()) {
            set_prop(tv.o.get(), "zoom", a[0]);
            set_prop(tv.o.get(), "zoomNumer", a[0]);
            set_prop(tv.o.get(), "zoomDenom", I(100));
        }
        return Value::void_();
    });
    vm_.define_native_method(win_cls, "hideMouseCursor", [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
    vm_.define_native_method(win_cls, "close", [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
    vm_.define_native_method(win_cls, "showModal", [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
    vm_.define_native_method(win_cls, "bringToFront", [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
    vm_.define_native_method(win_cls, "setMaskRegion", [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
    for (const char* m : {"beginMove", "onActivate", "onClick", "onCloseQuery", "onDeactivate", "onDisplayRotate",
                          "onDoubleClick", "onFileDrop", "onKeyDown", "onKeyPress", "onKeyUp", "onMouseDown",
                          "onMouseEnter", "onMouseLeave", "onMouseMove", "onMouseUp", "onMouseWheel", "onMultiTouch",
                          "onPopupHide", "onResize", "onTouchDown", "onTouchMove", "onTouchRotate",
                          "onTouchScaling", "onTouchUp", "postInputEvent", "setLayerPos", "setMaxSize",
                          "setMinSize", "findFullScreenCandidates", "registerMessageReceiver", "getTouchPoint",
                          "getTouchVelocity", "getMouseVelocity", "resetMouseVelocity",
                          "registerExEvent", "unregisterExEvent", "maximize", "minimize", "restore", "resetWindowIcon",
                          "setFullScreen", "setBorderStyle", "setMessageHook", "getMessageHook", "setMessageHookMode",
                          "showScrollBars", "sendMessage"}) {
        vm_.define_native_method(win_cls, m, [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
    }
    vm_.define_native_method(win_cls, "getNotificationNum", [](Vm&, const Value&, std::vector<Value>& a) {
        std::string n = a.empty() ? "" : a[0].asString();
        for (auto& c : n) c = (char)std::toupper((unsigned char)c);
        if (n == "SYSKEYDOWN") return Value::integer(0x0104);
        if (n == "SYSKEYUP") return Value::integer(0x0105);
        if (n == "SYSCHAR") return Value::integer(0x0106);
        if (n == "KEYDOWN") return Value::integer(0x0100);
        if (n == "KEYUP") return Value::integer(0x0101);
        if (n == "CHAR") return Value::integer(0x0102);
        if (n == "MOUSEMOVE") return Value::integer(0x0200);
        if (n == "LBUTTONDOWN") return Value::integer(0x0201);
        if (n == "LBUTTONUP") return Value::integer(0x0202);
        if (n == "RBUTTONDOWN") return Value::integer(0x0204);
        if (n == "RBUTTONUP") return Value::integer(0x0205);
        if (n == "MOUSEWHEEL") return Value::integer(0x020A);
        // 未知通知名：稳定散列到 0x8000 以上，避免与其他通知冲突
        uint32_t hv = 2166136261u;
        for (unsigned char c : n) { hv ^= c; hv *= 16777619u; }
        return Value::integer((int64_t)(0x8000u | (hv & 0x7FFFu)));
    });
    vm_.define_native_method(win_cls, "getNotificationName", [](Vm&, const Value&, std::vector<Value>& a) {
        int v = a.empty() ? 0 : (int)a[0].asInt();
        switch (v) {
            case 0x0104: return Value::str("SYSKEYDOWN");
            case 0x0105: return Value::str("SYSKEYUP");
            case 0x0100: return Value::str("KEYDOWN");
            case 0x0101: return Value::str("KEYUP");
            case 0x0200: return Value::str("MOUSEMOVE");
            case 0x0201: return Value::str("LBUTTONDOWN");
            case 0x0202: return Value::str("LBUTTONUP");
            case 0x0204: return Value::str("RBUTTONDOWN");
            case 0x0205: return Value::str("RBUTTONUP");
            case 0x020A: return Value::str("MOUSEWHEEL");
            default: return Value::str("");
        }
    });
    vm_.set_global("Window", Value::object(win_cls));

    // ---------------- KAGParser（场景解析器：KagParser 实现 + 原生属性同步） ----------------
    auto kp_get = [](Vm& v, const Value& tv) -> std::shared_ptr<KagParser> {
        auto* h = host_of(v);
        int id = (int)v.get_property(tv, "host_id").asInt();
        auto it = h->kag_parsers_.find(id);
        return it == h->kag_parsers_.end() ? nullptr : it->second;
    };
    // 把解析器状态同步到 TJS 实例属性（脚本读取 curStorage/curLine/curLabel/macroParams/macros 等）
    auto kp_sync = [](Vm& v, const Value& tv, KagParser& kp) {
        set_prop(tv.o.get(), "curLine", I(kp.cur_line()));
        set_prop(tv.o.get(), "curPos", I(kp.cur_pos()));
        set_prop(tv.o.get(), "curLineStr", S(kp.cur_line_str()));
        set_prop(tv.o.get(), "curLabel", S(kp.cur_label()));
        set_prop(tv.o.get(), "curStorage", S(kp.storage_name()));
        set_prop(tv.o.get(), "callStackDepth", I(kp.call_stack_depth()));
        set_prop(tv.o.get(), "macroParams", kp.macro_params());
        set_prop(tv.o.get(), "mp", kp.macro_params());
        set_prop(tv.o.get(), "macros", kp.macros());
    };
    // 脚本可能直接赋值 ignoreCR / debugLevel / multiLineTagEnabled / processSpecialTags / curStorage
    auto kp_pull = [kp_sync](Vm& v, const Value& tv, KagParser& kp) {
        kp.ignore_cr = v.get_property(tv, "ignoreCR").truthy();
        kp.debug_level = (int)v.get_property(tv, "debugLevel").asInt();
        kp.multiline_tag_enabled = v.get_property(tv, "multiLineTagEnabled").truthy();
        Value pst = v.get_property(tv, "processSpecialTags");
        if (!pst.isVoid()) kp.process_special_tags = pst.truthy();
        Value cs = v.get_property(tv, "curStorage");
        if (cs.t == tjs2::VT::String && cs.s != kp.storage_name()) {
            try { kp.load_scenario(cs.s); } catch (...) { kp_sync(v, tv, kp); throw; }
        }
    };
    auto kp_cls = vm_.define_native_class("KAGParser", [kp_sync](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto* h = host_of(v);
        int id = h->next_id_++;
        auto kp = std::make_shared<KagParser>(h->vm_, tv);
        kp->read_storage = [h](const std::string& name, std::vector<uint8_t>& out) { return h->read_storage(name, out); };
        kp->log = [h](const std::string& s) { h->log_line(s); };
        h->kag_parsers_[id] = kp;
        set_prop(tv.o.get(), "host_id", I(id));
        set_prop(tv.o.get(), "processSpecialTags", I(1));
        set_prop(tv.o.get(), "multiLineTagEnabled", I(0));
        set_prop(tv.o.get(), "ignoreCR", I(0));
        set_prop(tv.o.get(), "debugLevel", I(1));
        kp_sync(v, tv, *kp);
        return Value::void_();
    });
    vm_.define_native_method(kp_cls, "loadScenario", [kp_get, kp_pull, kp_sync](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto kp = kp_get(v, tv);
        if (!kp || a.empty()) return Value::void_();
        kp_pull(v, tv, *kp);
        kp->load_scenario(a[0].asString());
        kp_sync(v, tv, *kp);
        return Value::void_();
    });
    vm_.define_native_method(kp_cls, "goToLabel", [kp_get, kp_pull, kp_sync](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto kp = kp_get(v, tv);
        if (!kp || a.empty()) return Value::void_();
        kp_pull(v, tv, *kp);
        kp->go_to_label(a[0].asString());
        kp_sync(v, tv, *kp);
        return Value::void_();
    });
    vm_.define_native_method(kp_cls, "callLabel", [kp_get, kp_pull, kp_sync](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto kp = kp_get(v, tv);
        if (!kp || a.empty()) return Value::void_();
        kp_pull(v, tv, *kp);
        kp->call_label(a[0].asString());
        kp_sync(v, tv, *kp);
        return Value::void_();
    });
    vm_.define_native_method(kp_cls, "getNextTag", [kp_get, kp_pull, kp_sync](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto kp = kp_get(v, tv);
        if (!kp) return Value::void_();
        kp_pull(v, tv, *kp);
        Value r = kp->get_next_tag();
        const char* tag_from = std::getenv("VG_TRACE_KAG_FROM");
        bool trace_tag = std::getenv("VG_TRACE_KAG_TAGS") != nullptr &&
                         (!tag_from || (uint64_t)std::strtoull(tag_from, nullptr, 10) <= host_of(v)->frame_no_);
        if (trace_tag) {
            if (r.isObj()) {
                Value tn = v.get_property(r, "tagname");
                Value tx = v.get_property(r, "text");
                std::fprintf(stderr, "[tag] obj=%p %s:%d tagname='%s'%s%s\n", (void*)r.o.get(), kp->storage_name().c_str(),
                             kp->cur_line(), tn.asString().c_str(), tx.isVoid() ? "" : " text=",
                             tx.isVoid() ? "" : tx.asString().c_str());
            } else {
                std::fprintf(stderr, "[tag] VOID at %s:%d\n", kp->storage_name().c_str(), kp->cur_line());
            }
        }
        kp_sync(v, tv, *kp);
        return r;
    });
    vm_.define_native_method(kp_cls, "store", [kp_get](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto kp = kp_get(v, tv);
        return kp ? kp->store() : Value::void_();
    });
    vm_.define_native_method(kp_cls, "restore", [kp_get, kp_sync](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto kp = kp_get(v, tv);
        if (!kp || a.empty()) return Value::void_();
        kp->restore(a[0]);
        kp_sync(v, tv, *kp);
        return Value::void_();
    });
    vm_.define_native_method(kp_cls, "assign", [kp_get, kp_sync](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto kp = kp_get(v, tv);
        if (!kp || a.empty()) return Value::void_();
        auto src = kp_get(v, a[0]);
        if (!src) v.raise("KAGParser.assign: not a KAGParser");
        kp->assign_from(*src);
        kp_sync(v, tv, *kp);
        return Value::void_();
    });
    vm_.define_native_method(kp_cls, "clear", [kp_get, kp_sync](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto kp = kp_get(v, tv);
        if (kp) { kp->clear(); kp_sync(v, tv, *kp); }
        return Value::void_();
    });
    vm_.define_native_method(kp_cls, "clearCallStack", [kp_get, kp_sync](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto kp = kp_get(v, tv);
        if (kp) { kp->clear_call_stack(); kp_sync(v, tv, *kp); }
        return Value::void_();
    });
    vm_.define_native_method(kp_cls, "popMacroArgs", [kp_get, kp_sync](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto kp = kp_get(v, tv);
        if (kp) { kp->pop_macro_args(); kp_sync(v, tv, *kp); }
        return Value::void_();
    });
    vm_.define_native_method(kp_cls, "interrupt", [kp_get](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto kp = kp_get(v, tv);
        if (kp) kp->interrupt();
        return Value::void_();
    });
    vm_.define_native_method(kp_cls, "resetInterrupt", [kp_get](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto kp = kp_get(v, tv);
        if (kp) kp->reset_interrupt();
        return Value::void_();
    });
    vm_.set_global("KAGParser", Value::object(kp_cls));

    // ---------------- 声音 / 视频 / 其他占位类 ----------------
    auto wsb = vm_.define_native_class("WaveSoundBuffer", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto& wave = host_of(v)->wave_buffers_[tv.o.get()];
        wave = WaveBuffer{};
        wave.owner = tv.o;
        set_prop(tv.o.get(), "_vg_action_owner", (!a.empty() && a[0].isObj()) ? a[0] : tv);
        set_prop(tv.o.get(), "_wave_status", S("unload"));
        set_prop(tv.o.get(), "_wave_volume", I(100000));
        set_prop(tv.o.get(), "volume2", I(100000));
        set_prop(tv.o.get(), "pan", I(0));
        set_prop(tv.o.get(), "looping", I(0));
        set_prop(tv.o.get(), "paused", I(0));
        // KiriKiri WaveSoundBuffer.filters 集合（SoundBuffer.play 在 createFilter 时调用 .filters.clear()/.filters.add()）。
        set_prop(tv.o.get(), "filters", Value::object(v.make_array()));
        return Value::void_();
    });
    {
        auto pv = vm_.define_native_class("PhaseVocoder", [](Vm&, const Value& tv, std::vector<Value>&) {
            set_prop(tv.o.get(), "time", R(1.0));
            set_prop(tv.o.get(), "pitch", R(0.0));
            set_prop(tv.o.get(), "speed", R(1.0));
            return Value::void_();
        });
        set_prop(wsb.get(), "PhaseVocoder", Value::object(pv));
    }
    auto wave_find = [](Vm& v, const Value& tv) -> WaveBuffer* {
        auto& buffers = host_of(v)->wave_buffers_;
        auto it = buffers.find(tv.o.get());
        return it == buffers.end() ? nullptr : &it->second;
    };
    auto wave_property = [&](const char* name, tjs2::NativeFn get, tjs2::NativeFn set = {}) {
        Property p;
        p.kind = Property::Kind::Accessor;
        p.getter = vm_.make_native(name, std::move(get));
        if (set) p.setter = vm_.make_native(name, std::move(set));
        wsb->cls->accessors[name] = std::move(p);
    };
    wave_property("status", [](Vm&, const Value& tv, std::vector<Value>&) {
        return S(prop_str(tv.o, "_wave_status", "unload"));
    });
    wave_property("volume", [](Vm&, const Value& tv, std::vector<Value>&) {
        return I(int64_t(prop_num(tv.o, "_wave_volume", 100000)));
    }, [](Vm&, const Value& tv, std::vector<Value>& a) {
        set_prop(tv.o.get(), "_wave_volume", I(std::clamp<int64_t>(arg_i(a, 0), 0, 100000)));
        return Value::void_();
    });
    wave_property("panning", [](Vm&, const Value& tv, std::vector<Value>&) {
        return I(int64_t(prop_num(tv.o, "pan", 0)));
    }, [](Vm&, const Value& tv, std::vector<Value>& a) {
        set_prop(tv.o.get(), "pan", I(std::clamp<int64_t>(arg_i(a, 0), -100000, 100000)));
        return Value::void_();
    });
    for (const bool milliseconds : {false, true}) {
        const char* name = milliseconds ? "position" : "samplePosition";
        wave_property(name, [wave_find, milliseconds](Vm& v, const Value& tv, std::vector<Value>&) {
            auto* wave = wave_find(v, tv);
            if (!wave || !wave->pcm.sample_rate) return I(0);
            const uint64_t pos = wave->cursor / krkr_audio_rate;
            return I(int64_t(milliseconds ? pos * 1000 / wave->pcm.sample_rate : pos));
        }, [wave_find, milliseconds](Vm& v, const Value& tv, std::vector<Value>& a) {
            if (auto* wave = wave_find(v, tv)) {
                uint64_t pos = uint64_t(std::max<int64_t>(0, arg_i(a, 0)));
                const uint64_t end = wave->pcm.frames();
                if (milliseconds && wave->pcm.sample_rate > 0) {
                    const uint64_t rate = wave->pcm.sample_rate;
                    pos = std::min(pos, end * 1000 / rate + 1) * rate / 1000;
                }
                wave->cursor = std::min(pos, end) * krkr_audio_rate;
            }
            return Value::void_();
        });
    }
    vm_.define_native_method(wsb, "open", [wave_find](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto* h = host_of(v);
        auto* wave = wave_find(v, tv);
        if (!wave) return Value::void_();
        const std::string storage = a.empty() ? std::string{} : a[0].asString();
        const bool same = prop_str(tv.o, "_wave_storage") == storage && wave->pcm.frames() != 0;
        wave->playing = false;
        wave->fading = false;
        wave->cursor = 0;
        if (!same) {
            const auto dec_t0 = std::chrono::steady_clock::now();
            wave->pcm = OggPcm{};
            std::vector<uint8_t> data;
            const bool got = h->read_storage(storage, data);
            std::string trace;
            if (got && !data.empty()) {
                if (data.size() >= 4 && !std::memcmp(data.data(), "OggS", 4)) {
                    OggPcm decoded;
                    const bool is_opus = ogg_first_packet_is_opus(data);
                    const char* codec = is_opus ? "opus" : "vorbis";
                    bool ok = false;
                    if (is_opus) {
                        ok = decode_ogg_opus(data.data(), data.size(), decoded) && decoded.sample_rate > 0 &&
                             decoded.channels >= 1 && decoded.channels <= 2;
                    } else {
                        ok = decode_ogg(data.data(), data.size(), decoded) && decoded.sample_rate > 0 &&
                             decoded.channels >= 1 && decoded.channels <= 2;
                        // 首包非标准（如带额外头）时仍尝试 Opus 拆包
                        if (!ok && decode_ogg_opus(data.data(), data.size(), decoded) && decoded.sample_rate > 0 &&
                            decoded.channels >= 1 && decoded.channels <= 2) { ok = true; codec = "opus"; }
                    }
                    if (ok) wave->pcm = std::move(decoded);
                    trace = std::string(" ogg=") + codec + " ogg_ok=" + std::to_string(wave->pcm.frames() != 0) +
                            " sr=" + std::to_string(wave->pcm.sample_rate) + " ch=" + std::to_string(wave->pcm.channels);
                    if (!wave->pcm.frames()) {
                        char hx[3 * 40 + 1];
                        int n = (int)std::min<size_t>(data.size(), 40);
                        for (int k = 0; k < n; ++k) std::snprintf(hx + k * 3, 4, "%02x ", data[k]);
                        hx[n * 3] = 0;
                        trace += std::string(" ogg_fail_head=") + hx;
                    }
                } else if (decode_wave_pcm(data, wave->pcm)) {
                    trace = " wav_ok=1";
                } else {
                    char hx[64];
                    int n = (int)std::min<size_t>(data.size(), 12);
                    for (int k = 0; k < n; ++k) std::snprintf(hx + k * 3, 4, "%02x ", data[k]);
                    hx[n * 3] = 0;
                    trace = std::string(" unsupported_head=") + hx;
                }
            }
            if (std::getenv("VG_TRACE_AUDIO")) {
                const double dec_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - dec_t0).count();
                char msbuf[48];
                std::snprintf(msbuf, sizeof msbuf, " decode_ms=%.1f", dec_ms);
                h->log_line("[wave] open " + storage + " read=" + std::to_string(got) + " bytes=" +
                            std::to_string(data.size()) + trace + " source_frames=" + std::to_string(wave->pcm.frames()) + msbuf);
            }
        }
        set_prop(tv.o.get(), "_wave_storage", S(storage));
        // Missing/unsupported sound must not stall KAG's wait-for-sound tags.
        h->wave_status(tv.o, wave->pcm.frames() ? "stop" : "unload");
        return Value::void_();
    });
    vm_.define_native_method(wsb, "play", [wave_find](Vm& v, const Value& tv, std::vector<Value>&) {
        if (auto* wave = wave_find(v, tv); wave && wave->pcm.frames()) {
            if (wave->cursor >= uint64_t(wave->pcm.frames()) * krkr_audio_rate) wave->cursor = 0;
            wave->playing = true;
            host_of(v)->wave_status(tv.o, "play");
        }
        return Value::void_();
    });
    vm_.define_native_method(wsb, "stop", [wave_find](Vm& v, const Value& tv, std::vector<Value>&) {
        if (auto* wave = wave_find(v, tv)) {
            wave->playing = false;
            wave->fading = false;
            wave->cursor = 0;
            set_prop(tv.o.get(), "paused", I(0));
            host_of(v)->wave_status(tv.o, wave->pcm.frames() ? "stop" : "unload");
        }
        return Value::void_();
    });
    for (const char* name : {"close", "clear", "finalize"}) {
        vm_.define_native_method(wsb, name, [wave_find](Vm& v, const Value& tv, std::vector<Value>&) {
            if (auto* wave = wave_find(v, tv)) {
                *wave = WaveBuffer{};
                wave->owner = tv.o;
                host_of(v)->wave_status(tv.o, "unload");
            }
            return Value::void_();
        });
    }
    for (auto action : {WaveBuffer::FadeAction::None, WaveBuffer::FadeAction::Stop, WaveBuffer::FadeAction::Pause}) {
        const char* name = action == WaveBuffer::FadeAction::None ? "fade" :
                           action == WaveBuffer::FadeAction::Stop ? "fadeOutAndStop" : "fadeOutAndPause";
        vm_.define_native_method(wsb, name, [wave_find, action](Vm& v, const Value& tv, std::vector<Value>& a) {
            if (auto* wave = wave_find(v, tv)) {
                const bool normal = action == WaveBuffer::FadeAction::None;
                const int time_arg = normal ? 1 : 0;
                wave->fade_from = int(prop_num(tv.o, "_wave_volume", 100000));
                wave->fade_to = normal ? int(std::clamp<int64_t>(arg_i(a, 0), 0, 100000)) : 0;
                wave->fade_start = host_of(v)->now_ms_ + std::clamp<int64_t>(arg_i(a, time_arg + 1), 0, INT32_MAX);
                wave->fade_end = wave->fade_start + std::clamp<int64_t>(arg_i(a, time_arg), 0, INT32_MAX);
                wave->fade_action = action;
                wave->fading = true;
            }
            return Value::void_();
        });
    }
    vm_.define_native_method(wsb, "stopFade", [wave_find](Vm& v, const Value& tv, std::vector<Value>&) {
        if (auto* wave = wave_find(v, tv)) wave->fading = false;
        return Value::void_();
    });
    for (const auto& pair : {std::pair{"setVolume", "volume"}, {"setVolume2", "volume2"},
                             {"setPanning", "panning"}, {"setLooping", "looping"},
                             {"setPosition", "position"}}) {
        vm_.define_native_method(wsb, pair.first, [key = pair.second](Vm& v, const Value& tv, std::vector<Value>& a) {
            if (!a.empty()) v.set_property(tv, key, a[0]);
            return Value::void_();
        });
    }
    for (const char* m : {"reopen", "prepare", "setBufferCount", "getViseme", "onStatusChanged", "onFadeCompleted"}) {
        vm_.define_native_method(wsb, m, [](Vm&, const Value&, std::vector<Value>&) { return Value::void_(); });
    }
    vm_.set_global("WaveSoundBuffer", Value::object(wsb));

    auto snd = vm_.define_native_class("Sound", [](Vm& v, const Value& tv, std::vector<Value>& a) { return Value::void_(); });
    vm_.set_global("Sound", Value::object(snd));
    for (const char* clsname : {"MIDISoundBuffer", "CDDASoundBuffer"}) {
        auto c = vm_.define_native_class(clsname, [](Vm& v, const Value& tv, std::vector<Value>& a) {
            set_prop(tv.o.get(), "status", S("stop"));
            set_prop(tv.o.get(), "volume", I(100000));
            set_prop(tv.o.get(), "panning", I(0));
            set_prop(tv.o.get(), "looping", I(0));
            return Value::void_();
        });
        for (const char* m : {"play", "stop", "fade", "fadeOutAndStop", "setVolume", "setPanning", "setLooping", "setPosition", "finalize"}) {
            vm_.define_native_method(c, m, [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
        }
        vm_.set_global(clsname, Value::object(c));
    }

    auto vo = vm_.define_native_class("VideoOverlay", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        set_prop(tv.o.get(), "left", I(0));
        set_prop(tv.o.get(), "top", I(0));
        set_prop(tv.o.get(), "width", I(0));
        set_prop(tv.o.get(), "height", I(0));
        set_prop(tv.o.get(), "visible", I(1));
        set_prop(tv.o.get(), "status", S("unload"));
        set_prop(tv.o.get(), "numberOfAudioStream", I(0));
        set_prop(tv.o.get(), "audioVolume", I(100000));
        set_prop(tv.o.get(), "paused", I(0));
        set_prop(tv.o.get(), "_vg_file", S(""));
        auto* h = host_of(v);
        h->video_states_.push_back(KrkrHost::VideoState{tv, 0, false, false});
        return Value::void_();
    });
    auto vo_has = [](Vm& v, const Value& tv) -> bool {
        if (!tv.isObj()) return false;
        for (auto& vs : host_of(v)->video_states_)
            if (vs.obj.isObj() && vs.obj.o == tv.o) return true;
        return false;
    };
    vm_.define_native_method(vo, "open", [vo_has](Vm& v, const Value& tv, std::vector<Value>& a) {
        if (!vo_has(v, tv)) return Value::void_();
        std::string file = a.empty() ? std::string() : a[0].asString();
        if (std::getenv("VG_TRACE_VIDEO")) std::fprintf(stderr, "[video] open file='%s'\n", file.c_str());
        set_prop(tv.o.get(), "_vg_file", S(file));
        set_prop(tv.o.get(), "status", S("stop"));
        set_prop(tv.o.get(), "numberOfAudioStream", I(0));
        return Value::void_();
    });
    vm_.define_native_method(vo, "close", [vo_has](Vm& v, const Value& tv, std::vector<Value>&) {
        if (!vo_has(v, tv)) return Value::void_();
        for (auto& vs : host_of(v)->video_states_)
            if (vs.obj.isObj() && vs.obj.o == tv.o) { vs.playing = false; vs.stop_notified = false; }
        set_prop(tv.o.get(), "status", S("unload"));
        return Value::void_();
    });
    vm_.define_native_method(vo, "play", [vo_has](Vm& v, const Value& tv, std::vector<Value>&) {
        if (!vo_has(v, tv)) return Value::void_();
        auto* h = host_of(v);
        if (std::getenv("VG_TRACE_VIDEO"))
            std::fprintf(stderr, "[video] play file='%s' now=%llu states=%zu\n", prop_str(tv.o, "_vg_file", "").c_str(),
                         (unsigned long long)h->now_ms_, h->video_states_.size());
        for (auto& vs : h->video_states_) {
            if (vs.obj.isObj() && vs.obj.o == tv.o) {
                // 无法解码 WMV/MPEG 过场：按固定时长模拟播放完成，触发 onStatusChanged("stop")。
                uint64_t dur = 900;
                std::string f = prop_str(tv.o, "_vg_file", "");
                if (f.find("MintCUBE") != std::string::npos) dur = 900;
                vs.playing = true;
                vs.stop_notified = false;
                vs.stop_at = h->now_ms_ + dur;
            }
        }
        set_prop(tv.o.get(), "status", S("play"));
        set_prop(tv.o.get(), "paused", I(0));
        return Value::void_();
    });
    auto vo_stop_notify = [vo_has](Vm& v, const Value& tv) {
        if (!vo_has(v, tv)) return;
        for (auto& vs : host_of(v)->video_states_) {
            if (vs.obj.isObj() && vs.obj.o == tv.o) {
                if (vs.stop_notified) return;
                vs.playing = false;
                vs.stop_notified = true;
            }
        }
        set_prop(tv.o.get(), "status", S("stop"));
        try {
            v.call_method(tv, "onStatusChanged", {S("stop")});
        } catch (tjs2::ThrowSignal& ts) {
            host_of(v)->log_line("VideoOverlay onStatusChanged exception: " + ts.v.asString());
        }
    };
    vm_.define_native_method(vo, "stop", [vo_stop_notify](Vm& v, const Value& tv, std::vector<Value>&) {
        vo_stop_notify(v, tv);
        return Value::void_();
    });
    vm_.define_native_method(vo, "pause", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        set_prop(tv.o.get(), "paused", I(!a.empty() ? (a[0].truthy() ? 1 : 0) : 0));
        return Value::void_();
    });
    for (const char* m : {"setPos", "setSize", "setBounds", "selectAudioStream"}) {
        vm_.define_native_method(vo, m, [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
    }
    vm_.set_global("VideoOverlay", Value::object(vo));

    auto rect = vm_.define_native_class("Rect", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        set_prop(tv.o.get(), "left", a.size() > 0 ? a[0] : I(0));
        set_prop(tv.o.get(), "top", a.size() > 1 ? a[1] : I(0));
        set_prop(tv.o.get(), "right", a.size() > 2 ? a[2] : I(0));
        set_prop(tv.o.get(), "bottom", a.size() > 3 ? a[3] : I(0));
        return Value::void_();
    });
    for (const char* m : {"set", "clear", "addRect", "intersect"}) {
        vm_.define_native_method(rect, m, [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
    }
    vm_.set_global("Rect", Value::object(rect));

    auto mi = vm_.define_native_class("MenuItem", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        set_prop(tv.o.get(), "caption", a.size() > 1 ? a[1] : S(""));
        set_prop(tv.o.get(), "checked", I(0));
        set_prop(tv.o.get(), "enabled", I(1));
        set_prop(tv.o.get(), "visible", I(1));
        return Value::void_();
    });
    for (const char* m : {"add", "insert", "remove", "popup", "setCaption", "clear"}) {
        vm_.define_native_method(mi, m, [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
    }
    vm_.set_global("MenuItem", Value::object(mi));

    auto font = vm_.define_native_class("Font", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        set_prop(tv.o.get(), "face", S(""));
        set_prop(tv.o.get(), "height", I(24));
        set_prop(tv.o.get(), "size", I(24));
        set_prop(tv.o.get(), "bold", I(0));
        set_prop(tv.o.get(), "italic", I(0));
        set_prop(tv.o.get(), "angle", I(0));
        set_prop(tv.o.get(), "color", I(0xFFFFFF));
        set_prop(tv.o.get(), "outlineColor", I(0));
        set_prop(tv.o.get(), "shadowColor", I(0));
        set_prop(tv.o.get(), "antialias", I(1));
        return Value::void_();
    });
    auto font_height = [](Vm& v, const Value& tv) -> int {
        return font_spec_of(tv.o).height;
    };
    vm_.define_native_method(font, "getTextWidth", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        if (a.empty()) return I(0);
        KrkrFontSpec fs = font_spec_of(tv.o);
        return I((int64_t)host_of(v)->measure_text_width(a[0].asString(), fs.face, fs.height, fs.bold, fs.italic,
                                                         fs.antialias));
    });
    vm_.define_native_method(font, "getTextHeight", [font_height](Vm& v, const Value& tv, std::vector<Value>& a) {
        return I((int64_t)font_height(v, tv));
    });
    for (const char* m : {"getEscWidthX", "getEscWidthY", "getEscHeightX", "getEscHeightY"}) {
        vm_.define_native_method(font, m, [](Vm& v, const Value& tv, std::vector<Value>& a) {
            if (a.empty()) return I(0);
            KrkrFontSpec fs = font_spec_of(tv.o);
            return I((int64_t)host_of(v)->measure_text_width(a[0].asString(), fs.face, fs.height, fs.bold, fs.italic,
                                                             fs.antialias));
        });
    }
    vm_.define_native_method(font, "getGlyphDrawRect", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto r = v.make_object("Rect");
        int left = 0, top = 0, right = 0, bottom = 0;
        if (!a.empty()) {
            KrkrFontSpec fs = font_spec_of(tv.o);
            std::string text = a[0].asString();
            auto* h = host_of(v);
            int pen = 0;
            bool first = true;
            for (size_t i = 0; i < text.size();) {
                uint32_t cp = next_codepoint(text, i);
                if (cp == '\n' || cp == '\r') continue;
                const KrkrGlyph* g = h->fetch_glyph(cp, fs.face, fs.height, fs.bold, fs.italic, fs.antialias);
                if (g->width > 0 && g->height > 0) {
                    int l = pen + g->origin_x, t = g->origin_y, rr = l + g->width, bb = t + g->height;
                    if (first) {
                        left = l; top = t; right = rr; bottom = bb; first = false;
                    } else {
                        left = std::min(left, l); top = std::min(top, t);
                        right = std::max(right, rr); bottom = std::max(bottom, bb);
                    }
                }
                pen += g->advance;
            }
        }
        set_prop(r.get(), "left", I(left));
        set_prop(r.get(), "top", I(top));
        set_prop(r.get(), "right", I(right));
        set_prop(r.get(), "bottom", I(bottom));
        return Value::object(r);
    });
    vm_.set_global("Font", Value::object(font));

    auto imgfn = vm_.define_native_class("ImageFunction", [](Vm& v, const Value& tv, std::vector<Value>& a) { return Value::void_(); });
    vm_.set_global("ImageFunction", Value::object(imgfn));

    auto kag3_plugin = vm_.define_native_class("KAGPlugin", [](Vm& v, const Value& tv, std::vector<Value>& a) { return Value::void_(); });
    vm_.set_global("KAGPlugin", Value::object(kag3_plugin));
}

// ============================================================ 启动与帧推进

bool KrkrHost::run_startup(std::string* err) {
    std::vector<uint8_t> raw;
    if (!read_storage("startup.tjs", raw)) {
        err_ = "startup.tjs not found in storages";
        if (err) *err = err_;
        return false;
    }
    if (raw.size() >= 4 && std::string(raw.begin(), raw.begin() + 4) == "TJS2") {
        err_ = "startup.tjs 是 TJS2 字节码，目前仅支持文本脚本";
        if (err) *err = err_;
        return false;
    }
    std::string src = tjs2::decode_script_text(raw);
    src = krkr_preprocess_tjs(src, tjs_preproc_vars_);
    if (const char* dd = std::getenv("VG_DUMP_TJS")) write_file_utf8(std::string(dd) + "/startup.tjs.txt", src.data(), src.size());
    if (std::getenv("VG_TRACE_SCRIPT"))
        std::fprintf(stderr, "[script] run_startup raw=%zu src=%zu head=%.80s\n", raw.size(), src.size(), src.c_str());
    try {
        Value sr = vm_.eval_script(src, "startup.tjs");
        if (sr.isObj() && sr.o && sr.o->cls_name == "Exception") {
            err_ = "startup.tjs parse error: " + vm_.last_error;
            if (err) *err = err_;
            return false;
        }
    } catch (tjs2::ThrowSignal& ts) {
        std::string msg = ts.v.asString();
        if (ts.v.isObj()) {
            Value m = vm_.get_property(ts.v, "message");
            if (!m.isVoid()) msg = m.asString();
        }
        err_ = "startup.tjs error: " + msg;
        if (std::getenv("VG_TRACE_SCRIPT")) err_ += " | stack:" + vm_.stack_trace();
        if (err) *err = err_;
        return false;
    }
    if (std::getenv("VG_TRACE_SCRIPT")) std::fprintf(stderr, "[script] startup done\n");
    return true;
}

namespace tjs2 {
std::string prof_report(bool reset);  // R11-07 诊断：tjs2_vm.cpp 热点采样报告（env VG_TRACE_PROF）
}

void KrkrHost::tick(uint64_t now_ms) {
    const auto perf_t0 = std::chrono::steady_clock::now();
    now_ms_ = now_ms;
    ++frame_no_;
    auto trace_on = [this]() {
        if (!std::getenv("VG_TRACE_KAG_TAGS")) return false;
        const char* from = std::getenv("VG_TRACE_KAG_FROM");
        return !from || (uint64_t)std::strtoull(from, nullptr, 10) <= frame_no_;
    };
    // Timer/AsyncTrigger accept either a callable or a method name plus actionOwner.
    // Resolve named actions at dispatch time so they see the owner as `this`.
    auto invoke_deferred_action = [this](const Value& holder) {
        Value action = vm_.get_property(holder, "action");
        Value owner = vm_.get_property(holder, "actionOwner");
        const bool has_explicit_owner = owner.isObj();
        if (!has_explicit_owner) owner = Value::object(vm_.global);
        if (action.t == tjs2::VT::String) {
            Value method = vm_.get_property(owner, action.asString());
            if (method.isObj() && method.o->func) {
                vm_.call(method.o->func, owner, {});
                return true;
            }
            if (method.isObj() && method.o->native) {
                std::vector<Value> noargs;
                method.o->native(vm_, owner, noargs);
                return true;
            }
            vm_.raise("deferred action method not callable: " + action.asString());
        }
        if (action.isObj() && action.o->func) {
            if (has_explicit_owner) {
                // Timer(action, actionOwner) uses actionOwner as the explicit callback context,
                // overriding any incidental binding added when reading the action property.
                auto callback = std::make_shared<tjs2::Function>(*action.o->func);
                callback->bound_this.reset();
                vm_.call(callback, owner, {});
            } else {
                // Preserve an intentional `incontextof`/member binding; otherwise `this` is the holder.
                vm_.call(action.o->func, Value::object(holder.o), {});
            }
            return true;
        }
        if (action.isObj() && action.o->native) {
            std::vector<Value> noargs;
            action.o->native(vm_, owner, noargs);
            return true;
        }
        return false;
    };
    // VideoOverlay：模拟过场播放完成 → onStatusChanged("stop")
    if (std::getenv("VG_TRACE_VIDEO") && !video_states_.empty())
        std::fprintf(stderr, "[video] tick now=%llu states=%zu playing=%d stop_at=%llu notified=%d\n",
                     (unsigned long long)now_ms, video_states_.size(), (int)video_states_[0].playing,
                     (unsigned long long)video_states_[0].stop_at, (int)video_states_[0].stop_notified);
    if (!video_states_.empty()) {
        for (auto& vs : video_states_) {
            if (!vs.obj.isObj()) continue;
            // VideoOverlay.visible 代理到 layer1.visible（MovieLayer 脚本在播放结束置 _movie.visible=false 隐藏黑幕层）。
            {
                Value layer1 = vm_.get_property(vs.obj, "layer1");
                if (layer1.isObj() && layer1.o) {
                    Value vis = vm_.get_property(vs.obj, "visible");
                    if (!vis.isVoid()) vm_.set_property(layer1, "visible", I(vis.truthy() ? 1 : 0));
                }
            }
            if (vs.playing && now_ms >= vs.stop_at && !vs.stop_notified) {
                vs.playing = false;
                vs.stop_notified = true;
                set_prop(vs.obj.o.get(), "status", S("stop"));
                try {
                    vm_.call_method(vs.obj, "onStatusChanged", {S("stop")});
                } catch (tjs2::ThrowSignal& ts) {
                    std::string msg = ts.v.asString();
                    if (ts.v.isObj()) {
                        Value m = vm_.get_property(ts.v, "message");
                        if (!m.isVoid()) msg = m.asString();
                    }
                    log_line("VideoOverlay onStatusChanged exception: " + msg);
                }
            }
        }
    }
    // AsyncTrigger：派发上一帧 trigger() 排队的回调
    if (!pending_async_.empty()) {
        std::vector<Value> q;
        q.swap(pending_async_);
        for (auto& tv : q) {
            if (exited_) break;
            if (!tv.isObj()) continue;
            if (!vm_.get_property(tv, "enabled").truthy()) continue;
            Value act = vm_.get_property(tv, "action");
            if (trace_on())
                std::fprintf(stderr, "[async] fire act=%d at %llu\n", (int)(act.isObj() && act.o->func), (unsigned long long)now_ms);
            try {
                if (!invoke_deferred_action(tv)) continue;
            } catch (tjs2::ThrowSignal& ts) {
                std::string msg = ts.v.asString();
                if (ts.v.isObj()) {
                    Value m = vm_.get_property(ts.v, "message");
                    if (!m.isVoid()) msg = m.asString();
                }
                log_line("AsyncTrigger callback exception: " + msg);
            }
        }
    }
    // Timer：按 interval 周期调用 action（enabled/interval 由脚本直接赋值，读当前属性）
    if (!timers_.empty() && !exited_) {
        auto timers = timers_;
        for (auto& tv : timers) {
            if (exited_) break;
            if (!tv.isObj()) continue;
            int id = (int)vm_.get_property(tv, "_id").asInt();
            bool en = vm_.get_property(tv, "enabled").truthy();
            bool prev = timer_prev_enabled_[id];
            int64_t interval = vm_.get_property(tv, "interval").asInt();
            if (interval < 0) interval = 0;
            if (en && !prev) timer_next_[id] = now_ms + (uint64_t)interval;
            timer_prev_enabled_[id] = en;
            if (trace_on())
                std::fprintf(stderr, "[timer] state id=%d en=%d interval=%lld at %llu\n", id, (int)en, (long long)interval,
                             (unsigned long long)now_ms);
            if (!en) continue;
            auto it = timer_next_.find(id);
            uint64_t due = it != timer_next_.end() ? it->second : now_ms;
            if (now_ms < due) continue;
            timer_next_[id] = now_ms + (uint64_t)std::max<int64_t>(1, interval);
            if (trace_on())
                std::fprintf(stderr, "[timer] fire id=%d interval=%lld at %llu\n", id, (long long)interval, (unsigned long long)now_ms);
            Value act = vm_.get_property(tv, "action");
            if (trace_on())
                std::fprintf(stderr, "[async] fire act=%d at %llu\n", (int)(act.isObj() && act.o->func), (unsigned long long)now_ms);
            const auto cb_t0 = std::chrono::steady_clock::now();
            try {
                // TJS2 子类（如 OnceTimer extends Timer）覆写 onTimer()：Timer 到时调用派生方法，
                // 由派生方法自行 cancel/转发（否则 OnceTimer 永不复位 enabled，会按 interval 反复触发）。
                Value on_timer = vm_.get_property(tv, "onTimer");
                bool fired = false;
                if (on_timer.isObj() && on_timer.o->func) {
                    vm_.call(on_timer.o->func, tv, {});
                    fired = true;
                } else {
                    fired = invoke_deferred_action(tv);
                }
                (void)fired;
            } catch (tjs2::ThrowSignal& ts) {
                std::string msg = ts.v.asString();
                if (ts.v.isObj()) {
                    Value m = vm_.get_property(ts.v, "message");
                    if (!m.isVoid()) msg = m.asString();
                }
                log_line("Timer callback exception: " + msg);
            }
            if (std::getenv("VG_TRACE_SLOW")) {
                const long long cb_ms = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                                            std::chrono::steady_clock::now() - cb_t0)
                                            .count();
                if (cb_ms >= 15) {
                    std::string name = act.t == tjs2::VT::String ? act.asString()
                                        : (act.isObj() && act.o->func ? act.o->func->name : std::string("?"));
                    log_line("[perf.slow] timer id=" + std::to_string(id) + " interval=" + std::to_string((long long)interval) +
                             " ms=" + std::to_string(cb_ms) + " action=" + name + " frame=" + std::to_string((unsigned long long)frame_no_));
                }
            }
        }
    }
    // 连续处理器（System.addContinuousHandler）
    // 回调可能注册新回调，下一帧才调度，避免迭代中扩容。
    const auto handlers = continuous_handlers_;
    for (const auto& fn : handlers) {
        if (exited_) break;
        if (fn.isObj() && fn.o->func) {
            const auto ch_t0 = std::chrono::steady_clock::now();
            try {
                vm_.call(fn.o->func, Value::object(vm_.global), {Value::real((double)now_ms)});
            } catch (tjs2::ThrowSignal& ts) {
                std::string msg = ts.v.asString();
                if (ts.v.isObj()) {
                    Value m = vm_.get_property(ts.v, "message");
                    if (!m.isVoid()) msg = m.asString();
                }
                if (std::getenv("VG_TRACE_CONT"))
                    msg += " | " + fn.o->func->name + " @" + (fn.o->func->bound_this ? fn.o->func->bound_this->cls_name : std::string("?")) +
                           " | " + vm_.stack_trace();
                log_line("continuous handler exception: " + msg);
            }
            if (std::getenv("VG_TRACE_SLOW")) {
                const long long ch_ms = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                                            std::chrono::steady_clock::now() - ch_t0)
                                            .count();
                if (ch_ms >= 15)
                    log_line("[perf.slow] continuous ms=" + std::to_string(ch_ms) + " fn=" + fn.o->func->name +
                             " frame=" + std::to_string((unsigned long long)frame_no_));
            }
        }
    }
    // 异步图层转场（Layer.beginTransition）：到 time 时完成 Exchange 并回调 onTransitionCompleted
    process_transitions();
    // 定时器 / AsyncTrigger
    for (auto& pc : pending_calls_) {
        if (pc.at_ms <= now_ms) {
            if (pc.fn.isObj() && pc.fn.o->func) {
                try {
                    vm_.call(pc.fn.o->func, Value::object(vm_.global), {});
                } catch (tjs2::ThrowSignal& ts) {
                    log_line("timer callback exception: " + ts.v.asString());
                }
            }
        }
    }
    pending_calls_.erase(std::remove_if(pending_calls_.begin(), pending_calls_.end(),
                                        [now_ms](const PendingCall& p) { return p.at_ms <= now_ms; }),
                         pending_calls_.end());
    if (std::getenv("VG_TRACE_TICK")) {
        const long long tick_ms = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now() - perf_t0)
                                      .count();
        if (tick_ms >= 8 || (frame_no_ % 200) == 0)
            log_line("[tick] f=" + std::to_string((unsigned long long)frame_no_) + " ms=" + std::to_string(tick_ms) +
                     " handlers=" + std::to_string(continuous_handlers_.size()) + " timers=" + std::to_string(timers_.size()) +
                     " pending=" + std::to_string(pending_calls_.size()) + " transitions=" + std::to_string(pending_transitions_.size()));
    }
    if (std::getenv("VG_TRACE_PROF")) {
        // R11-07 诊断：慢 tick（>=150ms）输出该 tick 的 TJS 函数 self/incl 排行并清零；快 tick 直接丢弃采样。
        const long long tick_ms_p = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now() - perf_t0)
                                        .count();
        if (tick_ms_p >= 150) {
            std::string rep = tjs2::prof_report(true);
            log_line("[prof] f=" + std::to_string((unsigned long long)frame_no_) + " tick_ms=" + std::to_string(tick_ms_p) + "\n" + rep);
        } else {
            tjs2::prof_report(true);
        }
    }
    {
        const uint64_t ns = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now() - perf_t0)
                                .count();
        perf_tick_ns_ += ns;
        if (ns > perf_max_tick_ns_) perf_max_tick_ns_ = ns;
    }
}

namespace {
inline uint32_t krkr_swap_rb(uint32_t s) {
    return ((s & 0x000000FFu) << 16) | (s & 0x0000FF00u) | ((s & 0x00FF0000u) >> 16);
}
// dst 为 RGBA 逐字节指针；s 为 BGRA 源像素；sa∈(0,255)。与原逐通道实现同样的整数运算。
inline void krkr_blend_pixel(uint8_t* dst, uint32_t s, int sa) {
    const uint32_t inv = 255u - (uint32_t)sa;
    const uint32_t sr = (s >> 16) & 0xFFu, sg = (s >> 8) & 0xFFu, sb = s & 0xFFu;
    const uint32_t r = (sr * (uint32_t)sa + (uint32_t)dst[0] * inv) / 255u;
    const uint32_t g = (sg * (uint32_t)sa + (uint32_t)dst[1] * inv) / 255u;
    const uint32_t b = (sb * (uint32_t)sa + (uint32_t)dst[2] * inv) / 255u;
    const uint32_t v = r | (g << 8) | (b << 16) | 0xFF000000u;
    std::memcpy(dst, &v, 4);
}
}  // namespace

void KrkrHost::render_layer(const std::shared_ptr<KrkrLayer>& layer, Frame& frame, int off_x, int off_y,
                            int parent_opacity) {
    if (!layer || !layer->tjs) return;
    auto& o = layer->tjs;
    const char* trace_frame = std::getenv("VG_TRACE_RENDER_FRAME");
    bool trace_render = std::getenv("VG_TRACE_RENDER") != nullptr &&
                        (!trace_frame || (uint64_t)std::strtoull(trace_frame, nullptr, 10) == frame_no_);
    if (trace_render)
    {
        int nz = 0;
        uint32_t sample = 0;
        if (layer->bmp) {
            for (size_t k = 3; k < layer->bmp->bgra.size(); k += 4)
                if (layer->bmp->bgra[k]) ++nz;
            if (layer->bmp->bgra.size() >= 4) std::memcpy(&sample, layer->bmp->bgra.data(), 4);
        }
        std::string nm = prop_str(o, "name", "");
        std::fprintf(stderr, "[render] f=%llu layer id=%d name='%s' visible=%d isPrim=%d opacity=%d left=%d top=%d type=%d bmp=%dx%d nz=%d sample=%08x children=%zu\n",
                     (unsigned long long)frame_no_, layer->id, nm.c_str(), (int)prop_num(o, "visible", 1), (int)prop_num(o, "isPrimary", 0),
                     (int)prop_num(o, "opacity", 255), (int)prop_num(o, "left", 0), (int)prop_num(o, "top", 0),
                     (int)prop_num(o, "type", 1),
                     layer->bmp ? layer->bmp->w : 0, layer->bmp ? layer->bmp->h : 0, nz, sample,
                     layer->children.size());
    }
    const bool is_primary = layer->is_primary || prop_num(o, "isPrimary", 0) != 0;
    if (!is_primary && prop_num(o, "visible", 1) == 0) return;
    // R11-07：krkr2 的 Layer 构造默认 Visible=false。本实现全局保留 visible 属性默认=1（R9/R10 兼容：脚本从不显式置
    // visible 的层属性读出来仍是 1）；渲染时对“从未被脚本显式赋过 visible”的非主层按 krkr2 语义视为隐藏（连同子树）：
    //   · 献神：SystemMenu 下的 QuickSaveMenu / JumpMenu / ConfigSubMenu / SubMenu×8 及 ConfigSliderH/ToggleButton/SliderTrim
    //     模板（左上 CONFIG 滑块面板 + NEW 面板）——它们以 o!=null 构造，SubMenu 不调用 show()，krkr2 中不可见；
    //     而底部系统栏 SystemMenu 自身（SubMenu.show() → visible=true）与按钮（Button.create() → visible=true）已显式可见。
    //   · 甘神：主层直接子层 IMG_SAVEDATA_* 模板（id 4..24）、SavedataHeader 模板链、被注释掉 `.visible = true` 的 _sprLogo。
    // explicit_visible 由 TJS 成员写入钩子维护（set_member / instance_set(隐式 this) / super 代理 / Layer.setVisible），
    // 与 find_front_layer 命中过滤同口径。VG_LEGACY_IMPLICIT_VISIBLE=1 可回到 R10 的“隐式层照画”行为做对照。
    static const bool r11_legacy_implicit_visible = std::getenv("VG_LEGACY_IMPLICIT_VISIBLE") != nullptr;
    // R12-03 误伤白名单：R11-07 的“从未显式赋 visible 的非主层不画”会误伤真 krkr2 中本就隐式可见的 KAGEX 对象，
    // 在空闲机三作复跑中实测到两处：
    //   · 献神 开场汉化组通知：Logo 51 → ActivateLayer 52 → ADVObject 53/57/61/65/69/73（构造函数从不给自身赋
    //     visible=true，只给子 _base/_spr 赋值）→ 整棵通知子树（文字+Q版角色）被滤掉（f299 mean 254.8 vs R10 239.4）。
    //   · 甘神 Logo 过场：Logo 25 → Sprite/Layer 26/27/28…34（FRM_0504/0506/0512 等）与 System.tjs 全局白幕
    //     SPR_COVER（id35 Sprite + 子 id36 Layer；CreateSprCover() 只配 absolute/type/opacity，从不赋 visible）。
    // 白名单：自身或祖先类为 ADVObject / ADVObjectChapter / Logo；以及 TJS 全局 SPR_COVER 对象及其直接子层。
    // 模板层（甘神 IMG_SAVEDATA_* id4..24、SavedataHeader、_sprLogo；献神 QuickSaveMenu/SubMenu 系）不在白名单内，仍隐藏。
    // 可用 VG_NO_IMPLICIT_WHITELIST=1 关闭白名单回到 R11-07 的纯过滤行为做 A/B。
    static const bool r11_no_implicit_whitelist = std::getenv("VG_NO_IMPLICIT_WHITELIST") != nullptr;
    bool r11_implicit_ok = layer->explicit_visible || r11_legacy_implicit_visible;
    if (!r11_implicit_ok && !r11_no_implicit_whitelist) {
        for (const KrkrLayer* p = layer.get(); p && !r11_implicit_ok; p = p->parent.get()) {
            if (!p->tjs) continue;
            const std::string& c = p->tjs->cls_name;
            if (c == "ADVObject" || c == "ADVObjectChapter" || c == "Logo") r11_implicit_ok = true;
        }
        if (!r11_implicit_ok) {
            Value sc = vm_.get_global("SPR_COVER");
            if (sc.isObj() && sc.o &&
                (layer->tjs.get() == sc.o.get() || (layer->parent && layer->parent->tjs.get() == sc.o.get())))
                r11_implicit_ok = true;
        }
    }
    if (!is_primary && !r11_implicit_ok) return;
    int opacity = (int)prop_num(o, "opacity", 255);
    if (is_primary) opacity = 255;  // 主图层不允许透明/不可见（KiriKiri 约束）
    opacity = opacity * parent_opacity / 255;
    if (opacity <= 0) return;
    int lx = off_x + (int)prop_num(o, "left", 0);
    int ly = off_y + (int)prop_num(o, "top", 0);
    if (layer->bmp && layer->bmp->w > 0 && layer->bmp->h > 0) {
        auto& src = *layer->bmp;
        // 图层可见区域：宽高 width×height，图像在图层内的偏移为 (imageLeft, imageTop)（通常 <=0）
        int lw = (int)prop_num(o, "width", 0);
        int lh = (int)prop_num(o, "height", 0);
        if (lw <= 0) lw = src.w;
        if (lh <= 0) lh = src.h;
        int il = (int)prop_num(o, "imageLeft", 0);
        int it = (int)prop_num(o, "imageTop", 0);
        int x0 = std::max(0, il), x1 = std::min(lw, il + src.w);
        int y0 = std::max(0, it), y1 = std::min(lh, it + src.h);
        if (x0 < x1 && y0 < y1) {
            // 目标列裁剪：tx = lx + x 必须落在 [0, frame.width) 内
            const int cx0 = std::max(x0, -lx);
            const int cx1 = std::min(x1, frame.width - lx);
            if (cx0 < cx1) {
                const int n = cx1 - cx0;
                // 每像素 32 位读改写（源 BGRA → 目标 RGBA，Alpha 混合算术与原逐字节实现一致）
                uint8_t amap[256];
                for (int a = 0; a < 256; ++a) amap[a] = (uint8_t)(a * opacity / 255);
                const bool full_opacity = (opacity == 255);
                for (int y = y0; y < y1; ++y) {
                    const int sy = y - it;
                    const int ty = ly + y;
                    if (ty < 0 || ty >= frame.height) continue;
                    const uint8_t* srow = src.bgra.data() + ((size_t)sy * src.w + (size_t)(cx0 - il)) * 4;
                    uint8_t* drow = frame.rgba.data() + ((size_t)ty * frame.width + (size_t)(lx + cx0)) * 4;
                    if (full_opacity) {
                        int k = 0;
                        // 快路径：连续 8 像素全部不透明 → 仅做 R/B 交换后 32 位直写
                        for (; k + 8 <= n; k += 8) {
                            uint32_t s[8];
                            for (int j = 0; j < 8; ++j) std::memcpy(&s[j], srow + (size_t)(k + j) * 4, 4);
                            if (((s[0] & s[1] & s[2] & s[3] & s[4] & s[5] & s[6] & s[7]) >> 24) == 0xFFu) {
                                for (int j = 0; j < 8; ++j) {
                                    const uint32_t v = krkr_swap_rb(s[j]) | 0xFF000000u;
                                    std::memcpy(drow + (size_t)(k + j) * 4, &v, 4);
                                }
                                continue;
                            }
                            for (int j = 0; j < 8; ++j) {
                                const uint32_t a = s[j] >> 24;
                                if (a == 255u) {
                                    const uint32_t v = krkr_swap_rb(s[j]) | 0xFF000000u;
                                    std::memcpy(drow + (size_t)(k + j) * 4, &v, 4);
                                } else if (a != 0u) {
                                    krkr_blend_pixel(drow + (size_t)(k + j) * 4, s[j], (int)a);
                                }
                            }
                        }
                        for (; k < n; ++k) {
                            uint32_t s;
                            std::memcpy(&s, srow + (size_t)k * 4, 4);
                            const uint32_t a = s >> 24;
                            if (a == 255u) {
                                const uint32_t v = krkr_swap_rb(s) | 0xFF000000u;
                                std::memcpy(drow + (size_t)k * 4, &v, 4);
                            } else if (a != 0u) {
                                krkr_blend_pixel(drow + (size_t)k * 4, s, (int)a);
                            }
                        }
                    } else {
                        for (int k = 0; k < n; ++k) {
                            uint32_t s;
                            std::memcpy(&s, srow + (size_t)k * 4, 4);
                            const int sa = amap[s >> 24];
                            if (sa <= 0) continue;
                            if (sa >= 255) {
                                const uint32_t v = krkr_swap_rb(s) | 0xFF000000u;
                                std::memcpy(drow + (size_t)k * 4, &v, 4);
                            } else {
                                krkr_blend_pixel(drow + (size_t)k * 4, s, sa);
                            }
                        }
                    }
                }
            }
        }
    }
    if (std::getenv("VG_TRACE_DRAWN") && layer->bmp && layer->bmp->w > 0 && layer->bmp->h > 0) {
        // R11-07 诊断：列出实际进入绘制的带位图层（id/cls/显式可见/位置/尺寸/透明度/纹理）。
        std::fprintf(stderr, "[drawn] f=%llu id=%d parent=%d cls=%s exp=%d vis=%d op=%d l=%d t=%d w=%d h=%d bmp=%dx%d\n",
                     (unsigned long long)frame_no_, layer->id, layer->parent ? layer->parent->id : -1,
                     layer->tjs->cls_name.c_str(), (int)layer->explicit_visible, (int)prop_num(o, "visible", 1),
                     (int)prop_num(o, "opacity", 255), lx, ly, (int)prop_num(o, "width", 0),
                     (int)prop_num(o, "height", 0), layer->bmp->w, layer->bmp->h);
    }
    // AffineLayer/Sprite 的内部暂存子层 `_image`：其内容已由 onPaint 拷贝到父层自身，不再单独渲染（否则双绘/偏移翻倍）。
    std::shared_ptr<tjs2::Object> scratch_child;
    {
        auto ii = o->props.find("_image");
        if (ii != o->props.end() && ii->second.value.isObj()) scratch_child = ii->second.value.o;
    }
    for (auto& c : ordered_children(layer)) {
        if (scratch_child && c && c->tjs == scratch_child) continue;
        render_layer(c, frame, lx, ly, opacity);
    }
}

void KrkrHost::render(Frame& frame) {
    const auto perf_t0 = std::chrono::steady_clock::now();
    if (const char* dl = std::getenv("VG_DUMP_LAYERS")) {
        if ((uint64_t)std::strtoull(dl, nullptr, 10) == frame_no_) {
            std::function<void(const std::shared_ptr<KrkrLayer>&, int)> dump = [&](const std::shared_ptr<KrkrLayer>& l, int depth) {
                if (!l || !l->tjs) return;
                std::string cls = l->tjs->cls_name, nm = prop_str(l->tjs, "name", "");
                std::fprintf(stderr,
                             "[layers] d=%d id=%d parent=%d cls=%s name='%s' vis=%.0f op=%.0f abs=%.0f l=%.0f t=%.0f w=%.0f h=%.0f "
                             "iw=%.0f ih=%.0f il=%.0f it=%.0f hitType=%.0f hitThr=%.0f type=%.0f bmp=%dx%d kids=%zu exp=%d\n",
                             depth, l->id, l->parent ? l->parent->id : -1, cls.c_str(), nm.c_str(),
                             prop_num(l->tjs, "visible", 1), prop_num(l->tjs, "opacity", 255), prop_num(l->tjs, "absolute", 0),
                             prop_num(l->tjs, "left", 0), prop_num(l->tjs, "top", 0), prop_num(l->tjs, "width", 0),
                             prop_num(l->tjs, "height", 0), prop_num(l->tjs, "imageWidth", 0), prop_num(l->tjs, "imageHeight", 0),
                             prop_num(l->tjs, "imageLeft", 0), prop_num(l->tjs, "imageTop", 0), prop_num(l->tjs, "hitType", 0),
                             prop_num(l->tjs, "hitThreshold", 0), prop_num(l->tjs, "type", 0),
                             l->bmp ? l->bmp->w : 0, l->bmp ? l->bmp->h : 0, l->children.size(), (int)l->explicit_visible);
                for (auto& c : ordered_children(l)) dump(c, depth + 1);
            };
            auto roots = root_layers_;
            for (auto& l : roots)
                if (!root_layers_.empty() && l && !l->parent) dump(l, 0);
            if (root_layers_.empty() && primary_layer_) dump(primary_layer_, 0);
        }
    }
    frame.width = win_w_;
    frame.height = win_h_;
    {
        // 黑底不透明：RGBA 字节序下每像素为 0xFF000000；复用已有缓冲区时只做一次 32 位填充。
        const size_t bytes = (size_t)win_w_ * win_h_ * 4;
        if (frame.rgba.size() != bytes) frame.rgba.resize(bytes);
        const size_t npx = bytes / 4;
        uint32_t* p = reinterpret_cast<uint32_t*>(frame.rgba.data());
        for (size_t i = 0; i < npx; ++i) p[i] = 0xFF000000u;
    }
    const auto perf_t_clear = std::chrono::steady_clock::now();
    // KiriKiri 在绘制每个图层前触发 TJS 覆写的 onPaint（如 AffineLayer/Sprite 把 _image 拷贝到自身并更新位置/尺寸）。
    {
        std::function<void(const std::shared_ptr<KrkrLayer>&)> paint = [&](const std::shared_ptr<KrkrLayer>& l) {
            if (!l || !l->tjs) return;
            // KiriKiri 只在实际绘制图层时触发 onPaint：不可见（或祖先不可见）或透明度为 0 的
            // 图层不触发。星相町 BaseLayer.onPaint 以 PaintFlag 标记“已绘制”，DefaultFunc 依据
            // EffectObj.CaptureLayer.PaintFlag（该层初始 visible=false）决定是否回滚 ActiveObj。
            const bool is_primary_l = l->is_primary || prop_num(l->tjs, "isPrimary", 0) != 0;
            if (!is_primary_l) {
                if (prop_num(l->tjs, "visible", 1) == 0) return;
                if ((int)prop_num(l->tjs, "opacity", 255) <= 0) return;
            }
            // krkr2 语义：仅当脚本调用过 update()（CallOnPaint）才触发一次 onPaint（BeforeCompletion），
            // 不是每帧无条件触发。星相町 BaseLayer.onPaint 的 PaintFlag 依赖这一点（见 update() 注释）。
            if (!l->call_on_paint) {
                auto kids0 = ordered_children(l);
                for (auto& c : kids0) paint(c);
                return;
            }
            l->call_on_paint = false;
            Value fn = vm_.get_property(Value::object(l->tjs), "onPaint");
            if (std::getenv("VG_TRACE_PAINT")) {
                std::fprintf(stderr, "[paint] id=%d fn=%d native=%d before left=%lld top=%lld w=%lld h=%lld vis=%lld op=%lld\n",
                             l->id, (int)(fn.isObj() && fn.o->func != nullptr),
                             (int)(fn.isObj() && fn.o->func && fn.o->func->is_native), (long long)prop_num(l->tjs, "left", 0),
                             (long long)prop_num(l->tjs, "top", 0), (long long)prop_num(l->tjs, "width", 0),
                             (long long)prop_num(l->tjs, "height", 0), (long long)prop_num(l->tjs, "visible", 1),
                             (long long)prop_num(l->tjs, "opacity", 255));
            }
            if (fn.isObj() && fn.o->func) {
                try {
                    vm_.call(fn.o->func, Value::object(l->tjs), {});
                } catch (tjs2::ThrowSignal& ts) {
                    std::string msg = ts.v.asString();
                    if (ts.v.isObj()) {
                        Value m = vm_.get_property(ts.v, "message");
                        if (!m.isVoid()) msg = m.asString();
                    }
                    log_line("onPaint exception: " + msg);
                }
            }
            auto kids = ordered_children(l);
            for (auto& c : kids) paint(c);
        };
        if (!root_layers_.empty()) {
            auto roots = root_layers_;
            for (auto& l : roots)
                if (!l->parent) paint(l);
        } else if (primary_layer_) {
            paint(primary_layer_);
        }
    }
    const auto perf_t_paint = std::chrono::steady_clock::now();
    if (!root_layers_.empty()) {
        auto roots = root_layers_;
        // 只渲染没有父图层的根层（已被 add 到其它层的根层由其父层递归绘制，避免重复混合）
        for (auto& l : roots)
            if (!l->parent) render_layer(l, frame, 0, 0, 255);
    } else if (primary_layer_) {
        render_layer(primary_layer_, frame, 0, 0, 255);
    }
    {
        using namespace std::chrono;
        const auto perf_t_end = steady_clock::now();
        const uint64_t paint_ns = (uint64_t)duration_cast<nanoseconds>(perf_t_paint - perf_t_clear).count();
        const uint64_t blit_ns = (uint64_t)duration_cast<nanoseconds>(perf_t_end - perf_t_paint).count();
        const uint64_t clear_ns = (uint64_t)duration_cast<nanoseconds>(perf_t_clear - perf_t0).count();
        if (std::getenv("VG_TRACE_TICK") && (paint_ns + blit_ns) > 30000000ULL)
            log_line("[render.slow] f=" + std::to_string((unsigned long long)frame_no_) + " paint_ms=" +
                     std::to_string(paint_ns / 1000000) + " blit_ms=" + std::to_string(blit_ns / 1000000) +
                     " roots=" + std::to_string(root_layers_.size()));
        perf_paint_ns_ += paint_ns;
        perf_blit_ns_ += blit_ns;
        perf_clear_ns_ += clear_ns;
        if (paint_ns > perf_max_paint_ns_) perf_max_paint_ns_ = paint_ns;
        if (blit_ns > perf_max_blit_ns_) perf_max_blit_ns_ = blit_ns;
        ++perf_frames_;
        if (perf_frames_ >= 120) {
            const double n = (double)perf_frames_;
            const double tick_ms = perf_tick_ns_ / 1e6 / n, tick_max = perf_max_tick_ns_ / 1e6;
            const double mix_ms = perf_mix_ns_ / 1e6 / n;
            const double clear_ms = perf_clear_ns_ / 1e6 / n;
            const double paint_ms = perf_paint_ns_ / 1e6 / n, paint_max = perf_max_paint_ns_ / 1e6;
            const double blit_ms = perf_blit_ns_ / 1e6 / n, blit_max = perf_max_blit_ns_ / 1e6;
            const double frame_ms = tick_ms + mix_ms + clear_ms + paint_ms + blit_ms;
            char line[384];
            std::snprintf(line, sizeof line,
                          "perf.frame n=%u size=%dx%d tick_ms=%.2f(max %.2f) mix_ms=%.2f clear_ms=%.2f "
                          "paint_ms=%.2f(max %.2f) blit_ms=%.2f(max %.2f) frame_ms=%.2f",
                          perf_frames_, win_w_, win_h_, tick_ms, tick_max, mix_ms, clear_ms, paint_ms, paint_max,
                          blit_ms, blit_max, frame_ms);
            log_line(line);
            perf_tick_ns_ = perf_mix_ns_ = perf_clear_ns_ = perf_paint_ns_ = perf_blit_ns_ = 0;
            perf_max_tick_ns_ = perf_max_paint_ns_ = perf_max_blit_ns_ = 0;
            perf_frames_ = 0;
        }
    }
}

// ============================================================ 转场图层交换

void KrkrHost::exchange_layers(const std::shared_ptr<KrkrLayer>& a, const std::shared_ptr<KrkrLayer>& b,
                               bool with_children) {
    if (!a || !b || a == b || !a->tjs || !b->tjs) return;
    auto get_prop_val = [](const std::shared_ptr<KrkrLayer>& l, const char* name) -> Value {
        auto it = l->tjs->props.find(name);
        return it == l->tjs->props.end() ? Value::void_() : it->second.value;
    };
    auto swap_prop = [&](const std::shared_ptr<KrkrLayer>& x, const std::shared_ptr<KrkrLayer>& y, const char* name) {
        Value vx = get_prop_val(x, name), vy = get_prop_val(y, name);
        set_prop(x->tjs.get(), name, vy);
        set_prop(y->tjs.get(), name, vx);
    };
    if (!with_children) {
        // 对应 krkr2 Swap：仅交换图层图像内容
        std::swap(a->bmp, b->bmp);
        for (const char* k : {"imageWidth", "imageHeight", "imageLeft", "imageTop", "hasImage", "type", "face"})
            swap_prop(a, b, k);
    } else {
        auto pa = a->parent, pb = b->parent;
        bool a_anc_b = false, b_anc_a = false;  // a 是 b 的祖先 / b 是 a 的祖先
        for (auto p = pb; p; p = p->parent)
            if (p == a) { a_anc_b = true; break; }
        for (auto p = pa; p; p = p->parent)
            if (p == b) { b_anc_a = true; break; }
        auto detach = [this](const std::shared_ptr<KrkrLayer>& l) {
            if (l->parent) {
                auto& ch = l->parent->children;
                ch.erase(std::remove(ch.begin(), ch.end(), l), ch.end());
            } else {
                auto& rl = root_layers_;
                rl.erase(std::remove(rl.begin(), rl.end(), l), rl.end());
            }
            l->parent.reset();
        };
        auto attach = [this](const std::shared_ptr<KrkrLayer>& l, const std::shared_ptr<KrkrLayer>& p) {
            l->parent = p;
            if (p) p->children.push_back(l);
            else root_layers_.push_back(l);
        };
        // krkr2 转场完成调用 Exchange(src)（keepchild 默认 false）：两个图层互换在树中的位置，
        // 各自保留自己的子层（KAG 随后用 exchangeForeBack 交换 fore/back 字典，要求新 fore 对象
        // 带着自己的子层出现在可见位置）。
        detach(a);
        detach(b);
        if (a_anc_b) {
            attach(b, pa);
            attach(a, b);
        } else if (b_anc_a) {
            attach(a, pb);
            attach(b, a);
        } else {
            attach(a, pb);
            attach(b, pa);
        }
        // 同步 TJS 侧的 parent / children 属性
        auto sync = [this](const std::shared_ptr<KrkrLayer>& l) {
            if (!l || !l->tjs) return;
            Value arr = Value::object(vm_.make_array());
            for (auto& c : l->children)
                if (c->tjs) arr.o->arr.push_back(Value::object(c->tjs));
            set_prop(l->tjs.get(), "children", arr);
            set_prop(l->tjs.get(), "parent", l->parent && l->parent->tjs ? Value::object(l->parent->tjs) : Value::void_());
        };
        sync(a);
        sync(b);
    }
    // 交换可见性与坐标（krkr2: this->SetPosition(src 的位置); src->SetPosition(this 的位置); 交换 visible）
    for (const char* k : {"left", "top", "visible"}) swap_prop(a, b, k);
    // 主层（窗口 LayerManager 的 primary layer = 树根）更新
    std::shared_ptr<KrkrLayer> new_root;
    for (auto& l : root_layers_)
        if (!l->parent) { new_root = l; break; }
    if (new_root) {
        primary_layer_ = new_root;
        set_prop(new_root->tjs.get(), "isPrimary", I(1));
        new_root->is_primary = true;
        if (main_window_) set_prop(main_window_.get(), "primaryLayer", Value::object(new_root->tjs));
        for (auto& l : root_layers_)
            if (l != new_root && l->tjs) set_prop(l->tjs.get(), "isPrimary", I(0));
        if (a != new_root && a->tjs) { set_prop(a->tjs.get(), "isPrimary", I(0)); a->is_primary = false; }
        if (b != new_root && b->tjs) { set_prop(b->tjs.get(), "isPrimary", I(0)); b->is_primary = false; }
    }
}

// ============================================================ 输入（对照 krkr2 LayerManager：命中测试 → 最前子层 → 事件）

bool KrkrHost::hit_test_layer(const std::shared_ptr<KrkrLayer>& l, int lx, int ly) {
    if (!l || !l->tjs) return false;
    int hit_type = (int)prop_num(l->tjs, "hitType", 0);
    int threshold = (int)prop_num(l->tjs, "hitThreshold", 0);
    bool base = false;
    if (hit_type == 0) {  // htMask
        if (l->bmp && l->bmp->w > 0 && l->bmp->h > 0) {
            int il = (int)prop_num(l->tjs, "imageLeft", 0), it = (int)prop_num(l->tjs, "imageTop", 0);
            int px = lx - il, py = ly - it;
            if (px >= 0 && py >= 0 && px < l->bmp->w && py < l->bmp->h) {
                if (threshold <= 0) {
                    base = true;
                } else {
                    int a = l->bmp->bgra[((size_t)py * l->bmp->w + px) * 4 + 3];
                    base = a >= threshold;
                }
            }
        } else {
            int w = (int)prop_num(l->tjs, "width", 0), h = (int)prop_num(l->tjs, "height", 0);
            if (lx >= 0 && ly >= 0 && lx < w && ly < h) base = threshold <= 0;
        }
    } else if (hit_type == 1) {  // htProvince：尚未维护 province 图
        base = false;
    } else {
        base = true;
    }
    // TJS 子类覆盖的 onHitTest(x, y, b)（如 MessageLayer）返回最终命中结果
    Value m = vm_.get_property(Value::object(l->tjs), "onHitTest");
    if (m.isObj() && m.o->func) {
        try {
            Value r = vm_.call(m.o->func, Value::object(l->tjs), {I(lx), I(ly), I(base ? 1 : 0)});
            if (std::getenv("VG_TRACE_INPUT"))
                std::fprintf(stderr, "[input] hitTest layer id=%d local=(%d,%d) base=%d -> %d\n", l->id, lx, ly,
                             (int)base, (int)r.truthy());
            return r.truthy();
        } catch (tjs2::ThrowSignal&) {
            return base;
        }
    }
    return base;
}

bool KrkrHost::find_front_layer(const std::shared_ptr<KrkrLayer>& l, int px, int py,
                                std::shared_ptr<KrkrLayer>& out, int& ox, int& oy, bool test_self) {
    if (!l || !l->tjs) return false;
    if (test_self && prop_num(l->tjs, "visible", 1) == 0) return false;
    // opacity 0（或祖先 opacity 0）的图层不可见，不参与命中（如全屏渐隐 Cover 层）
    if (test_self && (int)prop_num(l->tjs, "opacity", 255) <= 0) return false;
    // krkr2 的 Layer 构造默认 Visible=false：从未被脚本显式赋 visible 的图层在真实引擎里不可见、不参与命中。
    // 本实现渲染仍默认可见（见 Layer 构造注释），命中测试对模板层做等价过滤：
    // (一) 直接挂在 primaryLayer 下且无子层、从未显式赋过 visible 的纯原生 Layer（甘神 IMG_SAVEDATA_* 模板）；
    // (二) 从未显式赋过 visible 的 SavedataHeader 模板层（含其子层）。
    if (test_self && l->parent && l->parent == primary_layer_ && l->children.empty() && l->tjs->cls_name == "Layer" &&
        !l->explicit_visible)
        return false;
    if (test_self && l->tjs->cls_name == "SavedataHeader" && !l->explicit_visible) return false;
    int lx = px - (int)prop_num(l->tjs, "left", 0);
    int ly = py - (int)prop_num(l->tjs, "top", 0);
    int w = (int)prop_num(l->tjs, "width", 0), h = (int)prop_num(l->tjs, "height", 0);
    if (std::getenv("VG_TRACE_HIT"))
        std::fprintf(stderr, "[hit] visit id=%d parent=%d cls=%s lx=%d ly=%d w=%d h=%d vis=%.0f abs=%.0f op=%.0f thr=%.0f test_self=%d kids=%zu\n",
                     l->id, l->parent ? l->parent->id : -1, l->tjs->cls_name.c_str(), lx, ly, w, h,
                     prop_num(l->tjs, "visible", 1), prop_num(l->tjs, "absolute", 0),
                     prop_num(l->tjs, "opacity", 255), prop_num(l->tjs, "hitThreshold", 16), (int)test_self,
                     l->children.size());
    if (test_self) {
        if (w <= 0 || h <= 0) {
            if (l->children.empty()) return false;
        } else if (lx < 0 || ly < 0 || lx >= w || ly >= h) {
            return false;
        }
    }
    auto ord = ordered_children(l);
    for (auto it = ord.rbegin(); it != ord.rend(); ++it) {
        if (find_front_layer(*it, lx, ly, out, ox, oy, true)) return true;
    }
    if (test_self && hit_test_layer(l, lx, ly)) {
        out = l;
        ox = lx;
        oy = ly;
        return true;
    }
    return false;
}

std::shared_ptr<KrkrLayer> KrkrHost::layer_at(int x, int y, int* ox, int* oy) {
    auto roots = root_layers_;
    for (auto it = roots.rbegin(); it != roots.rend(); ++it) {
        if ((*it)->parent) continue;
        std::shared_ptr<KrkrLayer> out;
        int lx = 0, ly = 0;
        if (find_front_layer(*it, x, y, out, lx, ly, true)) {
            if (ox) *ox = lx;
            if (oy) *oy = ly;
            return out;
        }
    }
    return nullptr;
}

void KrkrHost::fire_layer_event(const std::shared_ptr<KrkrLayer>& l, const char* name, std::vector<Value> args) {
    if (!l || !l->tjs) return;
    if (std::getenv("VG_TRACE_INPUT")) {
        std::string nm = prop_str(l->tjs, "name", "");
        std::fprintf(stderr, "[input] fire %s -> layer id=%d name='%s' cls=%s args=%zu\n", name, l->id, nm.c_str(),
                     l->tjs->cls_name.c_str(), args.size());
    }
    fire_event(l->tjs, name, std::move(args));
}

void KrkrHost::mouse_move(int x, int y) {
    mouse_x_ = x;
    mouse_y_ = y;
    int lx = 0, ly = 0;
    auto hit = layer_at(x, y, &lx, &ly);
    if (std::getenv("VG_TRACE_INPUT"))
        std::fprintf(stderr, "[input] move (%d,%d) hit=%d local=(%d,%d)\n", x, y, hit ? hit->id : -1, lx, ly);
    if (hit != hover_layer_) {
        if (hover_layer_) fire_layer_event(hover_layer_, "onMouseLeave", {});
        hover_layer_ = hit;
        if (hover_layer_) fire_layer_event(hover_layer_, "onMouseEnter", {});
        // Enter/Leave 可能改变层级，重新取一次
        lx = ly = 0;
        hit = layer_at(x, y, &lx, &ly);
    }
    if (hit) fire_layer_event(hit, "onMouseMove", {I(lx), I(ly), I(0)});
}

void KrkrHost::mouse_down(int x, int y, int button) {
    mouse_move(x, y);
    mouse_x_ = x;
    mouse_y_ = y;
    int lx = 0, ly = 0;
    std::shared_ptr<KrkrLayer> target = capture_owner_;
    if (target) {
        lx = x - (int)prop_num(target->tjs, "left", 0);
        ly = y - (int)prop_num(target->tjs, "top", 0);
    } else {
        target = layer_at(x, y, &lx, &ly);
    }
    int flags = 1 << (3 + button);  // ssLeft/ssRight/ssMiddle
    if (std::getenv("VG_TRACE_INPUT")) {
        std::fprintf(stderr, "[input] down (%d,%d) btn=%d target=%d local=(%d,%d)\n", x, y, button,
                     target ? target->id : -1, lx, ly);
        if (target && target->tjs)
            std::fprintf(stderr, "[input]   target name='%s' cls=%s parent=%d w=%.0f h=%.0f left=%.0f top=%.0f abs=%.0f vis=%.0f hitType=%.0f hitThr=%.0f bmp=%dx%d isPrim=%d\n",
                         prop_str(target->tjs, "name", "").c_str(), target->tjs->cls_name.c_str(),
                         target->parent ? target->parent->id : -1, prop_num(target->tjs, "width", 0),
                         prop_num(target->tjs, "height", 0), prop_num(target->tjs, "left", 0),
                         prop_num(target->tjs, "top", 0), prop_num(target->tjs, "absolute", 0),
                         prop_num(target->tjs, "visible", 1), prop_num(target->tjs, "hitType", 0),
                         prop_num(target->tjs, "hitThreshold", 0), target->bmp ? target->bmp->w : 0,
                         target->bmp ? target->bmp->h : 0, (int)target->is_primary);
        for (auto& r : root_layers_)
            if (r && r->tjs)
                std::fprintf(stderr, "[input]   root id=%d name='%s' cls=%s w=%.0f h=%.0f abs=%.0f vis=%.0f children=%zu\n",
                             r->id, prop_str(r->tjs, "name", "").c_str(), r->tjs->cls_name.c_str(),
                             prop_num(r->tjs, "width", 0), prop_num(r->tjs, "height", 0),
                             prop_num(r->tjs, "absolute", 0), prop_num(r->tjs, "visible", 1), r->children.size());
    }
    if (main_window_) fire_event(main_window_, "onMouseDown", {I(x), I(y), I(button), I(flags)});
    if (target) {
        if (!capture_owner_) capture_owner_ = target;
        fire_layer_event(target, "onMouseDown", {I(lx), I(ly), I(button), I(flags)});
    }
}

void KrkrHost::mouse_up(int x, int y, int button) {
    mouse_x_ = x;
    mouse_y_ = y;
    int flags = 1 << (3 + button);
    std::shared_ptr<KrkrLayer> target = capture_owner_;
    int lx = 0, ly = 0;
    if (target) {
        lx = x - (int)prop_num(target->tjs, "left", 0);
        ly = y - (int)prop_num(target->tjs, "top", 0);
    } else {
        target = layer_at(x, y, &lx, &ly);
    }
    // KiriKiri/SDL：先派发 onClick（指针下的层 == 捕获层），再派发 onMouseUp
    int hx = 0, hy = 0;
    auto hit = layer_at(x, y, &hx, &hy);
    if (std::getenv("VG_TRACE_INPUT"))
        std::fprintf(stderr, "[input] up (%d,%d) btn=%d target=%d hit=%d capture=%d\n", x, y, button,
                     target ? target->id : -1, hit ? hit->id : -1, capture_owner_ ? capture_owner_->id : -1);
    if (hit && capture_owner_ && hit == capture_owner_) fire_layer_event(hit, "onClick", {I(hx), I(hy), I(button), I(flags)});
    if (main_window_) fire_event(main_window_, "onMouseUp", {I(x), I(y), I(button), I(flags)});
    if (target) fire_layer_event(target, "onMouseUp", {I(lx), I(ly), I(button), I(flags)});
    capture_owner_.reset();
    // 释放捕获后重新检查悬停层（会触发 onMouseMove）
    hover_layer_.reset();
    mouse_move(x, y);
}

void KrkrHost::key_down(int vk) {
    key_state_[vk] = true;
    if (std::getenv("VG_TRACE_INPUT")) std::fprintf(stderr, "[input] key_down vk=%d\n", vk);
    if (main_window_) {
        fire_event(main_window_, "onKeyDown", {I(vk), I(0)});
        // A focused layer owns the event. With none, KAG handles it in the Window;
        // keep delivering to the primary layer for simple non-KAG TJS scripts/smoke.
        Value focused = vm_.get_property(Value::object(main_window_), "focusedLayer");
        if (focused.isObj() && !(primary_layer_ && focused.o == primary_layer_->tjs)) fire_event(focused.o, "onKeyDown", {I(vk), I(0)});
        else if (!focused.isObj() && primary_layer_) fire_layer_event(primary_layer_, "onKeyDown", {I(vk), I(0)});
    }
}

void KrkrHost::key_up(int vk) {
    key_state_[vk] = false;
    if (main_window_) {
        fire_event(main_window_, "onKeyUp", {I(vk), I(0)});
        Value focused = vm_.get_property(Value::object(main_window_), "focusedLayer");
        if (focused.isObj() && !(primary_layer_ && focused.o == primary_layer_->tjs)) fire_event(focused.o, "onKeyUp", {I(vk), I(0)});
        else if (!focused.isObj() && primary_layer_) fire_layer_event(primary_layer_, "onKeyUp", {I(vk), I(0)});
    }
}

void KrkrHost::shutdown() {
    started_ = false;
    continuous_handlers_.clear();
    pending_calls_.clear();
    timers_.clear();
    async_triggers_.clear();
    pending_async_.clear();
    video_states_.clear();
    timer_next_.clear();
    timer_prev_enabled_.clear();
    wave_buffers_.clear();
    audio_remainder_ = 0;
    kag_parsers_.clear();
    for (auto& item : layers_) {
        item.second->parent.reset();
        item.second->children.clear();
    }
    layers_.clear();
    bitmaps_.clear();
    primary_layer_.reset();
    root_layers_.clear();
    capture_owner_.reset();
    hover_layer_.reset();
    main_window_.reset();
}
