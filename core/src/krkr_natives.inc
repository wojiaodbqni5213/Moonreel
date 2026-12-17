// KiriKiri 原生图形/音频/KAGParser 类 + 帧推进/渲染/输入（被 krkr_host.cpp 末尾 #include）
// 注意：本文件位于 namespace vgemu 内部。

namespace {

inline Value mk_layer_arg(Vm& v, std::vector<Value>& a, size_t idx) {
    return idx < a.size() ? a[idx] : Value::void_();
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
int approx_text_width(const std::string& utf8, int font_height) {
    int h = font_height < 0 ? -font_height : font_height;
    if (h <= 0) h = 24;
    int w = 0;
    for (size_t i = 0; i < utf8.size();) {
        unsigned char c = (unsigned char)utf8[i];
        uint32_t cp = c;
        size_t len = 1;
        if (c >= 0xF0) { len = 4; cp = (c & 7u); }
        else if (c >= 0xE0) { len = 3; cp = (c & 0xFu); }
        else if (c >= 0xC0) { len = 2; cp = (c & 0x1Fu); }
        for (size_t k = 1; k < len && i + k < utf8.size(); ++k) cp = (cp << 6) | ((unsigned char)utf8[i + k] & 0x3Fu);
        i += len;
        bool wide = (cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0xA4CF) || (cp >= 0xAC00 && cp <= 0xD7A3) ||
                    (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0xFE30 && cp <= 0xFE4F) || (cp >= 0xFF00 && cp <= 0xFF60) ||
                    (cp >= 0xFFE0 && cp <= 0xFFE6) || (cp >= 0x20000 && cp <= 0x3FFFD);
        w += wide ? h : (h + 1) / 2;
    }
    return w;
}

// 确保 Layer 的位图与 imageWidth/imageHeight（或 width/height）一致；尺寸变化时保留重叠区域
std::shared_ptr<KrkrBitmap> ensure_layer_bmp(Vm& v, const Value& tv, const std::shared_ptr<KrkrLayer>& l) {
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
    } else if (l->bmp->w != iw || l->bmp->h != ih) {
        auto nb = std::make_shared<KrkrBitmap>();
        nb->resize(iw, ih);
        int cw = std::min(iw, l->bmp->w), ch = std::min(ih, l->bmp->h);
        for (int y = 0; y < ch; ++y)
            std::memcpy(&nb->bgra[(size_t)y * iw * 4], &l->bmp->bgra[(size_t)y * l->bmp->w * 4], (size_t)cw * 4);
        l->bmp = nb;
    }
    return l->bmp;
}

}  // namespace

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
        set_prop(tv.o.get(), "host_id", I(layer->id));
        set_prop(tv.o.get(), "left", I(0));
        set_prop(tv.o.get(), "top", I(0));
        set_prop(tv.o.get(), "width", I(0));
        set_prop(tv.o.get(), "height", I(0));
        set_prop(tv.o.get(), "opacity", I(255));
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
            set_prop(tv.o.get(), "isPrimary", I(1));
            h->root_layers_.push_back(layer);
            if (!h->primary_layer_) h->primary_layer_ = layer;
            Value cur_pl = v.get_property(a[0], "primaryLayer");
            if (!cur_pl.isObj()) {
                set_prop(a[0].o.get(), "primaryLayer", tv);
                set_prop(a[0].o.get(), "focusedLayer", tv);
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
    vm_.define_native_method(layer_cls, "setPos", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        set_prop(tv.o.get(), "left", a.size() > 0 ? a[0] : I(0));
        set_prop(tv.o.get(), "top", a.size() > 1 ? a[1] : I(0));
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
        set_prop(tv.o.get(), "imageWidth", I(img.width));
        set_prop(tv.o.get(), "imageHeight", I(img.height));
        set_prop(tv.o.get(), "imageLeft", I(0));
        set_prop(tv.o.get(), "imageTop", I(0));
        set_prop(tv.o.get(), "hasImage", I(1));
        return Value::void_();
    });
    vm_.define_native_method(layer_cls, "loadProvinceImage", [layer_of](Vm& v, const Value& tv, std::vector<Value>& a) {
        return Value::void_();
    });
    vm_.define_native_method(layer_cls, "fillRect", [layer_of](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto l = layer_of(v, tv);
        auto bmp = ensure_layer_bmp(v, tv, l);
        if (!bmp) return Value::void_();
        // 颜色格式：0xAARRGGBB（KiriKiri 格式）
        fill_rect(*bmp, (int)arg_i(a, 0), (int)arg_i(a, 1), (int)arg_i(a, 2), (int)arg_i(a, 3), (uint32_t)arg_i(a, 4),
                  (int)arg_i(a, 5, 255));
        return Value::void_();
    });
    vm_.define_native_method(layer_cls, "colorRect", [layer_of](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto l = layer_of(v, tv);
        auto bmp = ensure_layer_bmp(v, tv, l);
        if (!bmp) return Value::void_();
        // colorRect(x,y,w,h,color)：按 alpha 混合覆盖（color 为 0xAARRGGBB）
        uint32_t color = (uint32_t)arg_i(a, 4);
        int alpha = (int)((color >> 24) & 0xFF);
        fill_rect(*bmp, (int)arg_i(a, 0), (int)arg_i(a, 1), (int)arg_i(a, 2), (int)arg_i(a, 3), color, alpha);
        return Value::void_();
    });
    auto layer_font_height = [](Vm& v, const Value& tv) -> int {
        Value f = v.get_property(tv, "font");
        int h = 24;
        if (f.isObj()) {
            h = (int)v.get_property(f, "height").asInt();
            if (h < 0) h = -h;
            if (h <= 0) h = 24;
        }
        return h;
    };
    vm_.define_native_method(layer_cls, "drawText", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        // 文字渲染待接入字体光栅（先忽略绘制，保持流程可运行；排版度量由 Font.getTextWidth 提供）
        return Value::void_();
    });
    vm_.define_native_method(layer_cls, "getTextWidth", [layer_font_height](Vm& v, const Value& tv, std::vector<Value>& a) {
        if (a.empty()) return I(0);
        return I((int64_t)approx_text_width(a[0].asString(), layer_font_height(v, tv)));
    });
    vm_.define_native_method(layer_cls, "getTextHeight", [layer_font_height](Vm& v, const Value& tv, std::vector<Value>& a) {
        return I((int64_t)layer_font_height(v, tv));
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
    vm_.define_native_method(layer_cls, "setMode", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        if (!a.empty()) set_prop(tv.o.get(), "type", a[0]);
        return Value::void_();
    });
    vm_.define_native_method(layer_cls, "focus", [](Vm& v, const Value& tv, std::vector<Value>&) { return Value::void_(); });
    vm_.define_native_method(layer_cls, "bringToFront", [](Vm& v, const Value& tv, std::vector<Value>&) { return Value::void_(); });
    vm_.define_native_method(layer_cls, "bringToBack", [](Vm& v, const Value& tv, std::vector<Value>&) { return Value::void_(); });
    vm_.define_native_method(layer_cls, "beginTransition", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        // beginTransition(method, withchildren, src, elm)：暂不实现动画，立即完成转场并回调 onTransitionCompleted
        Value src = a.size() > 2 ? a[2] : Value::void_();
        if (std::getenv("VG_TRACE_KAG_TAGS"))
            std::fprintf(stderr, "[layer] beginTransition args=%zu srcObj=%d\n", a.size(), (int)(src.isObj()));
        Value m = v.get_property(tv, "onTransitionCompleted");
        if (m.isObj() && (m.o->func || m.o->native)) {
            try {
                Value r = v.call_method(tv, "onTransitionCompleted", {tv, src});
                if (std::getenv("VG_TRACE_RENDER"))
                    std::fprintf(stderr, "[layer] onTransitionCompleted done r=%d win=%d\n", (int)r.isObj(),
                                 (int)v.get_property(tv, "window").isObj());
            } catch (tjs2::ThrowSignal& ts) {
                std::fprintf(stderr, "[layer] onTransitionCompleted THREW: %s\n", ts.v.asString().c_str());
                throw;
            }
        } else if (std::getenv("VG_TRACE_RENDER")) {
            std::fprintf(stderr, "[layer] no onTransitionCompleted method\n");
        }
        return Value::void_();
    });
    vm_.define_native_method(layer_cls, "stopTransition", [](Vm& v, const Value& tv, std::vector<Value>&) {
        Value m = v.get_property(tv, "onTransitionCompleted");
        // 停止转场：若处于转场中直接视为完成（避免 KAG transCount 卡住）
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
    vm_.define_native_method(layer_cls, "update", [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
    vm_.define_native_method(layer_cls, "setVisible", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        set_prop(tv.o.get(), "visible", I(!a.empty() && a[0].truthy() ? 1 : 0));
        return Value::void_();
    });
    // 其余 Layer 原生方法（暂为无操作占位，保证脚本流程可推进）
    for (const char* m : {"adjustGamma", "affineBlend", "affineCopy", "affinePile", "blendRect", "convertType",
                          "copy9Patch", "copyFromBitmapToMainImage", "copyToBitmapFromMainImage", "doBoxBlur",
                          "doGrayScale", "doUserSelect", "drawGlyph", "dump", "focusNext", "focusPrev",
                          "gaussianBlur", "getEscHeightX", "getEscHeightY", "getEscWidthX", "getEscWidthY",
                          "getGlyphDrawRect", "getLayerAt", "getList", "getMaskPixel", "getProvincePixel",
                          "independMainImage", "independProvinceImage", "light", "mapPrerenderedFont",
                          "moveBefore", "moveBehind", "pileRect", "piledCopy", "releaseCapture", "releaseTouchCapture",
                          "removeMode", "saveLayerImage", "setAttentionPos", "setCursorPos", "setImagePos",
                          "setMainPixel", "setMaskPixel", "setProvincePixel", "stretchBlend", "stretchCopy",
                          "stretchPile", "unmapPrerenderedFont", "onBeforeFocus", "onBlur", "onClick",
                          "onDoubleClick", "onFocus", "onHitTest", "onKeyDown", "onKeyPress", "onKeyUp",
                          "onMouseDown", "onMouseEnter", "onMouseLeave", "onMouseMove", "onMouseUp",
                          "onMouseWheel", "onMultiTouch", "onNodeDisabled", "onNodeEnabled", "onPaint",
                          "onSearchNextFocusable", "onSearchPrevFocusable", "onTouchDown", "onTouchMove",
                          "onTouchRotate", "onTouchScaling", "onTouchUp", "onTransitionCompleted",
                          "onFadeCompleted", "onStatusChanged"}) {
        vm_.define_native_method(layer_cls, m, [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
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
        // 窗口自带的根图层（Window.primaryLayer）：KiriKiri 的 Window 构造即创建主图层
        set_prop(tv.o.get(), "primaryLayer", Value::void_());
        set_prop(tv.o.get(), "focusedLayer", Value::void_());
        Value layer_cls_v = v.get_global("Layer");
        if (layer_cls_v.isObj() && layer_cls_v.o->is_class) {
            Value lv = v.new_instance(layer_cls_v.o, {tv, Value::void_()});
            set_prop(lv.o.get(), "width", I(w));
            set_prop(lv.o.get(), "height", I(hh));
        }
        // 窗口菜单（KAG3 的 menu.add(...) 用）
        Value mi_cls = v.get_global("MenuItem");
        if (mi_cls.isObj() && mi_cls.o->is_class) {
            Value menu = v.new_instance(mi_cls.o, {tv, S("")});
            set_prop(tv.o.get(), "menu", menu);
        }
        set_prop(tv.o.get(), "title", S(""));
        set_prop(tv.o.get(), "zoom", I(100));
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
        return Value::void_();
    });
    vm_.define_native_method(win_cls, "add", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        if (a.empty() || !a[0].isObj()) return Value::void_();
        Value pl = v.get_property(tv, "primaryLayer");
        if (pl.isObj() && pl.o) {
            Value m = v.get_property(pl, "add");
            if (m.isObj() && (m.o->func || m.o->native)) v.call_method(pl, "add", {a[0]});
        }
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
    vm_.define_native_method(win_cls, "setSize", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        int w = (int)arg_i(a, 0, 1280), hh = (int)arg_i(a, 1, 720);
        set_prop(tv.o.get(), "width", I(w));
        set_prop(tv.o.get(), "height", I(hh));
        Value pl = v.get_property(tv, "primaryLayer");
        if (pl.isObj()) {
            set_prop(pl.o.get(), "width", I(w));
            set_prop(pl.o.get(), "height", I(hh));
        }
        auto* h = host_of(v);
        h->win_w_ = w;
        h->win_h_ = hh;
        return Value::void_();
    });
    vm_.define_native_method(win_cls, "setInnerSize", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        return Value::void_();
    });
    vm_.define_native_method(win_cls, "hideMouseCursor", [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
    vm_.define_native_method(win_cls, "setZoom", [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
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
                          "setInnerSize", "setZoom", "setPos", "setSize", "getInnerSize", "getZoom", "setFullScreen",
                          "setBorderStyle", "update"}) {
        vm_.define_native_method(win_cls, m, [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
    }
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
        if (std::getenv("VG_TRACE_KAG_TAGS")) {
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
        set_prop(tv.o.get(), "status", S("stop"));
        set_prop(tv.o.get(), "volume", I(100000));
        set_prop(tv.o.get(), "panning", I(0));
        set_prop(tv.o.get(), "looping", I(0));
        return Value::void_();
    });
    vm_.define_native_method(wsb, "play", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        set_prop(tv.o.get(), "status", S("play"));
        return Value::void_();
    });
    vm_.define_native_method(wsb, "stop", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        set_prop(tv.o.get(), "status", S("stop"));
        return Value::void_();
    });
    vm_.define_native_method(wsb, "fade", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        set_prop(tv.o.get(), "status", S("play"));
        return Value::void_();
    });
    vm_.define_native_method(wsb, "fadeOutAndStop", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        set_prop(tv.o.get(), "status", S("stop"));
        return Value::void_();
    });
    vm_.define_native_method(wsb, "fadeOutAndPause", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        set_prop(tv.o.get(), "status", S("pause"));
        return Value::void_();
    });
    for (const char* m : {"stopFade", "setVolume", "setPanning", "setLooping", "setPosition", "open", "close", "reopen",
                          "prepare", "setBufferCount", "setVolume2", "clear", "getViseme"}) {
        vm_.define_native_method(wsb, m, [](Vm& v, const Value& tv, std::vector<Value>& a) { return Value::void_(); });
    }
    vm_.define_native_method(wsb, "finalize", [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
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
        set_prop(tv.o.get(), "visible", I(0));
        return Value::void_();
    });
    for (const char* m : {"open", "close", "play", "stop", "pause", "setPos", "setSize", "setBounds", "selectAudioStream"}) {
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
        int h = (int)v.get_property(tv, "height").asInt();
        if (h < 0) h = -h;
        if (h <= 0) h = 24;
        return h;
    };
    vm_.define_native_method(font, "getTextWidth", [font_height](Vm& v, const Value& tv, std::vector<Value>& a) {
        if (a.empty()) return I(0);
        return I((int64_t)approx_text_width(a[0].asString(), font_height(v, tv)));
    });
    vm_.define_native_method(font, "getTextHeight", [font_height](Vm& v, const Value& tv, std::vector<Value>& a) {
        return I((int64_t)font_height(v, tv));
    });
    for (const char* m : {"getEscWidthX", "getEscWidthY", "getEscHeightX", "getEscHeightY"}) {
        vm_.define_native_method(font, m, [font_height](Vm& v, const Value& tv, std::vector<Value>& a) {
            if (a.empty()) return I(0);
            return I((int64_t)approx_text_width(a[0].asString(), font_height(v, tv)));
        });
    }
    vm_.define_native_method(font, "getGlyphDrawRect", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto r = v.make_object("Rect");
        set_prop(r.get(), "left", I(0));
        set_prop(r.get(), "top", I(0));
        set_prop(r.get(), "right", I(0));
        set_prop(r.get(), "bottom", I(0));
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
    try {
        vm_.eval_script(src, "startup.tjs");
    } catch (tjs2::ThrowSignal& ts) {
        std::string msg = ts.v.asString();
        if (ts.v.isObj()) {
            Value m = vm_.get_property(ts.v, "message");
            if (!m.isVoid()) msg = m.asString();
        }
        err_ = "startup.tjs error: " + msg;
        if (err) *err = err_;
        return false;
    }
    return true;
}

void KrkrHost::tick(uint64_t now_ms) {
    now_ms_ = now_ms;
    // AsyncTrigger：派发上一帧 trigger() 排队的回调
    if (!pending_async_.empty()) {
        std::vector<Value> q;
        q.swap(pending_async_);
        for (auto& tv : q) {
            if (exited_) break;
            if (!tv.isObj()) continue;
            if (!vm_.get_property(tv, "enabled").truthy()) continue;
            Value act = vm_.get_property(tv, "action");
            if (std::getenv("VG_TRACE_KAG_TAGS"))
                std::fprintf(stderr, "[async] fire act=%d at %llu\n", (int)(act.isObj() && act.o->func), (unsigned long long)now_ms);
            if (!(act.isObj() && (act.o->func || act.o->native))) continue;
            try {
                if (act.o->func) vm_.call(act.o->func, Value::object(vm_.global), {});
                else { std::vector<Value> noargs; act.o->native(vm_, Value::object(vm_.global), noargs); }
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
            if (std::getenv("VG_TRACE_KAG_TAGS"))
                std::fprintf(stderr, "[timer] state id=%d en=%d interval=%lld at %llu\n", id, (int)en, (long long)interval,
                             (unsigned long long)now_ms);
            if (!en) continue;
            auto it = timer_next_.find(id);
            uint64_t due = it != timer_next_.end() ? it->second : now_ms;
            if (now_ms < due) continue;
            timer_next_[id] = now_ms + (uint64_t)std::max<int64_t>(1, interval);
            if (std::getenv("VG_TRACE_KAG_TAGS"))
                std::fprintf(stderr, "[timer] fire id=%d interval=%lld at %llu\n", id, (long long)interval, (unsigned long long)now_ms);
            Value act = vm_.get_property(tv, "action");
            if (std::getenv("VG_TRACE_KAG_TAGS"))
                std::fprintf(stderr, "[async] fire act=%d at %llu\n", (int)(act.isObj() && act.o->func), (unsigned long long)now_ms);
            if (!(act.isObj() && (act.o->func || act.o->native))) continue;
            try {
                if (act.o->func) vm_.call(act.o->func, Value::object(vm_.global), {});
                else { std::vector<Value> noargs; act.o->native(vm_, Value::object(vm_.global), noargs); }
            } catch (tjs2::ThrowSignal& ts) {
                std::string msg = ts.v.asString();
                if (ts.v.isObj()) {
                    Value m = vm_.get_property(ts.v, "message");
                    if (!m.isVoid()) msg = m.asString();
                }
                log_line("Timer callback exception: " + msg);
            }
        }
    }
    // 连续处理器（System.addContinuousHandler）
    // 回调可能注册新回调，下一帧才调度，避免迭代中扩容。
    const auto handlers = continuous_handlers_;
    for (const auto& fn : handlers) {
        if (exited_) break;
        if (fn.isObj() && fn.o->func) {
            try {
                vm_.call(fn.o->func, Value::object(vm_.global), {Value::real((double)now_ms)});
            } catch (tjs2::ThrowSignal& ts) {
                log_line("continuous handler exception: " + ts.v.asString());
            }
        }
    }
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
}

void KrkrHost::render_layer(const std::shared_ptr<KrkrLayer>& layer, Frame& frame, int off_x, int off_y,
                            int parent_opacity) {
    if (!layer || !layer->tjs) return;
    auto& o = layer->tjs;
    if (std::getenv("VG_TRACE_RENDER"))
    {
        int nz = 0;
        uint32_t sample = 0;
        if (layer->bmp) {
            for (size_t k = 3; k < layer->bmp->bgra.size(); k += 4)
                if (layer->bmp->bgra[k]) ++nz;
            if (layer->bmp->bgra.size() >= 4) std::memcpy(&sample, layer->bmp->bgra.data(), 4);
        }
        std::fprintf(stderr, "[render] layer id=%d visible=%d isPrim=%d opacity=%d left=%d top=%d bmp=%dx%d nz=%d sample=%08x children=%zu\n",
                     layer->id, (int)prop_num(o, "visible", 1), (int)prop_num(o, "isPrimary", 0),
                     (int)prop_num(o, "opacity", 255), (int)prop_num(o, "left", 0), (int)prop_num(o, "top", 0),
                     layer->bmp ? layer->bmp->w : 0, layer->bmp ? layer->bmp->h : 0, nz, sample,
                     layer->children.size());
    }
    const bool is_primary = layer->is_primary || prop_num(o, "isPrimary", 0) != 0;
    if (!is_primary && prop_num(o, "visible", 1) == 0) return;
    int opacity = (int)prop_num(o, "opacity", 255);
    if (is_primary) opacity = 255;  // 主图层不允许透明/不可见（KiriKiri 约束）
    opacity = opacity * parent_opacity / 255;
    if (opacity <= 0) return;
    int lx = off_x + (int)prop_num(o, "left", 0);
    int ly = off_y + (int)prop_num(o, "top", 0);
    if (layer->bmp && layer->bmp->w > 0 && layer->bmp->h > 0) {
        auto& src = *layer->bmp;
        for (int y = 0; y < src.h; ++y) {
            int ty = ly + y;
            if (ty < 0 || ty >= frame.height) continue;
            for (int x = 0; x < src.w; ++x) {
                int tx = lx + x;
                if (tx < 0 || tx >= frame.width) continue;
                const uint8_t* sp = &src.bgra[((size_t)y * src.w + x) * 4];
                int sa = sp[3] * opacity / 255;
                if (sa <= 0) continue;
                uint8_t* dp = &frame.rgba[((size_t)ty * frame.width + tx) * 4];
                if (sa >= 255) {
                    dp[0] = sp[2];
                    dp[1] = sp[1];
                    dp[2] = sp[0];
                    dp[3] = 255;
                } else {
                    int inv = 255 - sa;
                    dp[0] = (uint8_t)((sp[2] * sa + dp[0] * inv) / 255);
                    dp[1] = (uint8_t)((sp[1] * sa + dp[1] * inv) / 255);
                    dp[2] = (uint8_t)((sp[0] * sa + dp[2] * inv) / 255);
                    dp[3] = 255;
                }
            }
        }
    }
    for (auto& c : layer->children) render_layer(c, frame, lx, ly, opacity);
}

void KrkrHost::render(Frame& frame) {
    frame.width = win_w_;
    frame.height = win_h_;
    frame.rgba.assign((size_t)win_w_ * win_h_ * 4, 0);
    for (size_t i = 3; i < frame.rgba.size(); i += 4) frame.rgba[i] = 255;
    if (!root_layers_.empty()) {
        auto roots = root_layers_;
        for (auto& l : roots) render_layer(l, frame, 0, 0, 255);
    } else if (primary_layer_) {
        render_layer(primary_layer_, frame, 0, 0, 255);
    }
}

// ============================================================ 输入

void KrkrHost::mouse_move(int x, int y) {
    mouse_x_ = x;
    mouse_y_ = y;
    if (primary_layer_ && primary_layer_->tjs) fire_event(primary_layer_->tjs, "onMouseMove", {I(x), I(y)});
}

void KrkrHost::mouse_down(int x, int y, int button) {
    mouse_x_ = x;
    mouse_y_ = y;
    if (primary_layer_ && primary_layer_->tjs) fire_event(primary_layer_->tjs, "onMouseDown", {I(x), I(y), I(button)});
}

void KrkrHost::mouse_up(int x, int y, int button) {
    mouse_x_ = x;
    mouse_y_ = y;
    if (primary_layer_ && primary_layer_->tjs) fire_event(primary_layer_->tjs, "onMouseUp", {I(x), I(y), I(button)});
}

void KrkrHost::key_down(int vk) {
    key_state_[vk] = true;
    if (primary_layer_ && primary_layer_->tjs) fire_event(primary_layer_->tjs, "onKeyDown", {I(vk), I(0)});
}

void KrkrHost::key_up(int vk) {
    key_state_[vk] = false;
    if (primary_layer_ && primary_layer_->tjs) fire_event(primary_layer_->tjs, "onKeyUp", {I(vk), I(0)});
}

void KrkrHost::shutdown() {
    started_ = false;
    continuous_handlers_.clear();
    pending_calls_.clear();
    timers_.clear();
    async_triggers_.clear();
    pending_async_.clear();
    timer_next_.clear();
    timer_prev_enabled_.clear();
    kag_parsers_.clear();
    for (auto& item : layers_) {
        item.second->parent.reset();
        item.second->children.clear();
    }
    layers_.clear();
    bitmaps_.clear();
    primary_layer_.reset();
    root_layers_.clear();
}
