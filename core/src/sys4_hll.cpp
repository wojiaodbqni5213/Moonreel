// VGEmu core — System4 HLL (system library) implementations
// Clean-room implementations of the subset of System4 HLL libraries needed to
// start the games and draw their title / ADV screens. Unimplemented functions
// fall through to a logged default stub (see Vm::hll_call / note_missing).
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <random>

#include "vgemu/fsutil.h"
#include "vgemu/image_io.h"
#include "vgemu/soft_surface.h"
#include "vgemu/zip.h"
#include "vgemu/sys4_internal.h"

namespace vgemu {
namespace sys4 {

namespace {

// ---------------------------------------------------------------- image helpers
void ensure_image(Image& im, int w, int h) {
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (im.width != w || im.height != h || im.bgra.size() < (size_t)w * h * 4) {
        im.width = w;
        im.height = h;
        im.bgra.assign((size_t)w * h * 4, 0);
    }
}

inline void blend_px(Image& im, int x, int y, uint8_t sb, uint8_t sg, uint8_t sr, int sa) {
    if (x < 0 || y < 0 || x >= im.width || y >= im.height) return;
    if (sa <= 0) return;
    uint8_t* p = &im.bgra[((size_t)y * im.width + x) * 4];
    if (sa >= 255) {
        p[0] = sb;
        p[1] = sg;
        p[2] = sr;
        p[3] = 255;
        return;
    }
    // standard source-over (dest is opaque RGB unless it has alpha)
    int da = p[3];
    int ia = 255 - sa;
    int outa = sa + da * ia / 255;
    if (outa <= 0) {
        p[0] = p[1] = p[2] = p[3] = 0;
        return;
    }
    p[0] = (uint8_t)((sb * sa + p[0] * da * ia / 255) / outa);
    p[1] = (uint8_t)((sg * sa + p[1] * da * ia / 255) / outa);
    p[2] = (uint8_t)((sr * sa + p[2] * da * ia / 255) / outa);
    p[3] = (uint8_t)outa;
}

Image* dst_image(Vm& vm, int no) {
    GfxState* g = vm.gfx;
    if (!g) return nullptr;
    if (no < 0) {
        ensure_image(g->screen, g->width, g->height);
        return &g->screen;
    }
    auto& sp = g->sprites[no];
    sp.exists = true;
    if (!sp.img) sp.img = std::make_shared<Image>();
    return sp.img.get();
}

const Image* src_image(Vm& vm, int no) {
    GfxState* g = vm.gfx;
    if (!g) return nullptr;
    if (no < 0) return g->screen.bgra.empty() ? nullptr : &g->screen;
    auto it = g->sprites.find(no);
    if (it == g->sprites.end() || !it->second.img) return nullptr;
    return it->second.img.get();
}

void draw_rect(Vm& vm, int dst, int dx, int dy, const Image* src, int sx, int sy, int w, int h, int mode, int alpha) {
    // mode 0: copy (src alpha map applied for dest alpha-less surfaces via blend too)
    // mode 1: blend with alpha (0..255)
    // mode 2: copy using src alpha as mask over dest (BlendAMap)
    Image* d = dst_image(vm, dst);
    if (!d || !src || w <= 0 || h <= 0) return;
    if (alpha <= 0) return;
    for (int y = 0; y < h; y++) {
        int ty = dy + y, fy = sy + y;
        if (ty < 0 || ty >= d->height || fy < 0 || fy >= src->height) continue;
        for (int x = 0; x < w; x++) {
            int tx = dx + x, fx = sx + x;
            if (tx < 0 || tx >= d->width || fx < 0 || fx >= src->width) continue;
            const uint8_t* s = &src->bgra[((size_t)fy * src->width + fx) * 4];
            uint8_t* dp = &d->bgra[((size_t)ty * d->width + tx) * 4];
            int sa = src->has_alpha ? s[3] : 255;
            if (mode == 1) sa = sa * alpha / 255;
            else if (mode == 2) sa = s[3] * alpha / 255;
            if (mode == 0 && dst >= 0) {
                dp[0] = s[0];
                dp[1] = s[1];
                dp[2] = s[2];
                dp[3] = src->has_alpha ? s[3] : 255;
            } else if (sa >= 255) {
                dp[0] = s[0];
                dp[1] = s[1];
                dp[2] = s[2];
                dp[3] = 255;
            } else if (sa > 0) {
                if (d->bgra[((size_t)ty * d->width + tx) * 4 + 3] == 0) {
                    dp[0] = s[0];
                    dp[1] = s[1];
                    dp[2] = s[2];
                    dp[3] = (uint8_t)sa;
                } else {
                    blend_px(*d, tx, ty, s[0], s[1], s[2], sa);
                }
            }
        }
    }
}

// Priority of a CG archive file for overrides (higher wins):
//   3: *Ex.afa / *Ex.ald        (Rance9 2.0 patch extra archives, Rance9CGEx / Rance9FlatEx)
//   2: *追加*.afa / add / patch / chs / cn, Rance6 GA/GB/GZ (Chinese patch overlays over GM)
//   1: base archives
static int cg_archive_priority(const std::string& base_norm) {
    std::string b = base_norm;
    size_t sl = b.find_last_of('/');
    if (sl != std::string::npos) b = b.substr(sl + 1);
    auto has = [&](const char* x) { return b.find(x) != std::string::npos; };
    if (has("ex.afa") || has("ex.ald") || has("_ex.") || has("cgex") || has("flatex")) return 3;
    if (has("\xe8\xbf\xbd\xe5\x8a\xa0") /* UTF-8 追加 */ || has("add") || has("patch") || has("chs") || has("_cn")) return 2;
    if (has("rance6ga") || has("rance6gb") || has("rance6gz")) return 2;  // patch overlay ALDs (GM is the renamed original)
    return 1;
}

bool load_cg_by_number(Vm& vm, int cg_no, Image& out) {
    std::string err;
    struct Cand { const Archive* ar; std::string base; int prio; };
    std::vector<Cand> cands;
    // AFA CG archives
    for (const auto& ar : vm.ars.archives) {
        if (ar.kind != 0) continue;
        std::string p = sys4_norm_name(ar.path);
        size_t sl = p.find_last_of('/');
        std::string base = sl == std::string::npos ? p : p.substr(sl + 1);
        if (base.find("cg") == std::string::npos) continue;
        if (base.find("cgpact") != std::string::npos) continue;
        cands.push_back({&ar, base, cg_archive_priority(base)});
    }
    // CG ALD archives (e.g. Rance6 *GA.ald / *GB.ald / *GM.ald / *GZ.ald)
    for (const auto& ar : vm.ars.archives) {
        if (ar.kind != 1) continue;
        std::string p = sys4_norm_name(ar.path);
        size_t sl = p.find_last_of('/');
        std::string base = sl == std::string::npos ? p : p.substr(sl + 1);
        bool cg_ald = base.find("ga.ald") != std::string::npos || base.find("gm.ald") != std::string::npos ||
                      base.find("gz.ald") != std::string::npos || base.find("gb.ald") != std::string::npos ||
                      base.find("cg.ald") != std::string::npos;
        if (!cg_ald) continue;
        cands.push_back({&ar, base, cg_archive_priority(base)});
    }
    // Stable: higher priority (patch) first; original scan order within same priority.
    std::stable_sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.prio > b.prio; });
    for (const auto& c : cands) {
        std::vector<uint8_t> data;
        bool got = false;
        if (c.ar->kind == 0) got = vm.ars.read_afa_number(c.base, cg_no, data);
        else got = vm.ars.read_ald_number(c.base, cg_no, data);
        bool dec = got && decode_sys4_image(data, out, &err);
        if (std::getenv("VG_SYS4_CGDBG")) std::fprintf(stderr, "[CG] no=%d base=%s got=%d size=%zu dec=%d err=%s\n", cg_no, c.base.c_str(), (int)got, data.size(), (int)dec, err.c_str());
        if (dec) return true;
    }
    if (std::getenv("VG_SYS4_CGDBG") && cands.empty()) std::fprintf(stderr, "[CG] no=%d no candidate archives\n", cg_no);
    // Loose CG files (e.g. Rance7 NSPic/cg10001.QNT, FnL pictures "cg%05d.qnt/.png").
    if (cg_no > 0) {
        static const char* pats[] = {"NSPic/cg%05d.QNT", "NSPic/cg%d.QNT", "cg%05d.QNT", "cg%d.QNT", "cg%05d.PNG", "cg%d.PNG",
                                     "NSPic/cg%05d.png", "NSPic/cg%05d.qnt"};
        for (const char* pat : pats) {
            char name[128];
            std::snprintf(name, sizeof(name), pat, cg_no);
            std::vector<uint8_t> data;
            if (vm.ars.read_file(name, data) && decode_sys4_image(data, out, &err)) return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------- soft text
void draw_text_into(Image& img, int x, int y, const std::string& text, int size, uint32_t color, int edge_w,
                    uint32_t edge_color) {
    SoftSurface surf;
    surf.width = img.width;
    surf.height = img.height;
    surf.rgba.resize((size_t)img.width * img.height * 4);
    // convert BGRA -> RGBA
    for (size_t i = 0; i < (size_t)img.width * img.height; i++) {
        surf.rgba[i * 4 + 0] = img.bgra[i * 4 + 2];
        surf.rgba[i * 4 + 1] = img.bgra[i * 4 + 1];
        surf.rgba[i * 4 + 2] = img.bgra[i * 4 + 0];
        surf.rgba[i * 4 + 3] = img.bgra[i * 4 + 3];
    }
    // built-in tiny ASCII 5x7 fallback if no raster is injected
    SoftGlyphRaster raster = [](uint32_t cp, int sz, SoftGlyph& g) -> bool {
        if (cp >= 0x80) return false;
        g.width = sz / 2 + 1;
        g.height = sz;
        g.alpha.assign((size_t)g.width * g.height, 0);
        // draw a simple hollow box for non-ASCII-less: use 5x7 bitmap font for A-Z0-9 basic
        static const uint8_t fontDummy = 0;
        (void)fontDummy;
        // minimal 5x7 glyphs for digits/uppercase would be verbose; fallback draws block
        for (int yy = 1; yy < sz - 1; yy++)
            for (int xx = 1; xx < g.width - 1; xx++) {
                if (yy == 1 || yy == sz - 2 || xx == 1 || xx == g.width - 2) g.alpha[yy * g.width + xx] = 160;
            }
        return true;
    };
    SoftTextStyle st;
    st.size = size;
    st.r = (uint8_t)(color & 0xff);
    st.g = (uint8_t)((color >> 8) & 0xff);
    st.b = (uint8_t)((color >> 16) & 0xff);
    st.a = 255;
    if (edge_w > 0) {
        SoftTextStyle es = st;
        es.r = (uint8_t)(edge_color & 0xff);
        es.g = (uint8_t)((edge_color >> 8) & 0xff);
        es.b = (uint8_t)((edge_color >> 16) & 0xff);
        for (int oy = -edge_w; oy <= edge_w; oy++)
            for (int ox = -edge_w; ox <= edge_w; ox++)
                if (ox || oy) soft_draw_text(surf, raster, text, x + ox, y + oy, 0, es);
    }
    soft_draw_text(surf, raster, text, x, y, 0, st);
    for (size_t i = 0; i < (size_t)img.width * img.height; i++) {
        uint8_t a = surf.rgba[i * 4 + 3];
        if (a) {
            img.bgra[i * 4 + 0] = surf.rgba[i * 4 + 2];
            img.bgra[i * 4 + 1] = surf.rgba[i * 4 + 1];
            img.bgra[i * 4 + 2] = surf.rgba[i * 4 + 0];
            img.bgra[i * 4 + 3] = 255;
        }
    }
}

std::recursive_mutex& dummy_gfx_mu() {
    static std::recursive_mutex m;
    return m;
}

std::mt19937& rng() {
    static std::mt19937 r(12345);
    return r;
}

bool contains_ci(const std::string& s, const char* needle) {
    std::string n = needle;
    std::string ls = s;
    for (auto& c : ls) c = (char)std::tolower((unsigned char)c);
    for (auto& c : n) c = (char)std::tolower((unsigned char)c);
    return ls.find(n) != std::string::npos;
}

}  // namespace

// ================================================================ MainEXFile (.ex) data
// Clean-room reader for the System4 EX container (HEAD/EXTF/DATA, byte-rotated
// zlib stream, typed blocks: int/float/string/table/list/tree), written from
// the public format description / observed reference behaviour. Only facts
// about the on-disk layout and API semantics were studied; no third-party
// code is copied.
struct ExVal {
    int type = 0;  // 1 int, 2 float, 3 string, 4 table, 5 list, 6 tree
    int id = 0;
    int32_t i = 0;
    float f = 0.0f;
    std::string s;
    std::shared_ptr<struct ExTable> table;
    std::shared_ptr<struct ExList> list;
    std::shared_ptr<struct ExTree> tree;
};
struct ExField {
    int type = 0;
    std::string name;
    int has_value = 0;
    ExVal value;
    int is_index = 0;
    std::vector<ExField> subfields;
};
struct ExTable {
    std::vector<ExField> fields;
    uint32_t cols = 0, rows = 0;
    std::vector<ExVal> cells;  // row-major: rows * cols
};
struct ExList {
    std::vector<ExVal> items;
};
struct ExTree {
    std::string name;
    bool is_leaf = false;
    std::vector<std::shared_ptr<ExTree>> children;
    // leaf fields
    std::string leaf_name;
    ExVal value;
};
struct ExBlock {
    std::string name;
    ExVal val;
};

// EX names/strings and AIN string tables are not consistently encoded across
// fan patches (CP932 / GBK / UTF-8). Compare by decoding to UTF-8 candidates.
inline std::vector<std::string> ex_name_cands(const std::string& raw) {
    std::vector<std::string> v;
    v.push_back(raw);
    if (is_valid_utf8(raw)) v.push_back(raw);
    bool ok = false;
    std::string g = gbk_to_utf8(raw, &ok);
    if (ok && !g.empty()) v.push_back(g);
    ok = false;
    std::string c = cp932_to_utf8(raw, &ok);
    if (ok && !c.empty()) v.push_back(c);
    return v;
}
inline bool ex_name_eq(const std::string& a, const std::string& b) {
    if (a == b) return true;
    auto ca = ex_name_cands(a);
    auto cb = ex_name_cands(b);
    for (const auto& x : ca)
        for (const auto& y : cb)
            if (x == y) return true;
    return false;
}
inline std::string ex_str_utf8(const std::string& raw) {
    if (is_valid_utf8(raw)) return raw;
    bool ok = false;
    std::string g = gbk_to_utf8(raw, &ok);
    if (ok && !g.empty()) return g;
    ok = false;
    std::string c = cp932_to_utf8(raw, &ok);
    if (ok && !c.empty()) return c;
    return raw;
}

struct ExFile {
    std::vector<ExBlock> blocks;
    std::vector<ExVal*> handles;  // indexed by handle id (0 unused)
    ExVal* get(const std::string& name) {
        std::string key = name;
        while (!key.empty() && key.back() == '\0') key.pop_back();
        for (auto& b : blocks)
            if (b.name == key) return &b.val;
        for (auto& b : blocks)
            if (ex_name_eq(b.name, key)) return &b.val;
        return nullptr;
    }
    ExVal* by_id(int id) {
        if (id <= 0 || id >= (int)handles.size()) return nullptr;
        return handles[(size_t)id];
    }
};

namespace {
struct ExReader {
    const uint8_t* d = nullptr;
    size_t n = 0, p = 0;
    bool bad = false;
    bool need(size_t k) {
        if (bad || p + k > n) { bad = true; return false; }
        return true;
    }
    int32_t i32() {
        if (!need(4)) return 0;
        int32_t v;
        std::memcpy(&v, d + p, 4);
        p += 4;
        return v;
    }
    float f32() {
        int32_t v = i32();
        float f;
        std::memcpy(&f, &v, 4);
        return f;
    }
    std::string pstr() {
        int32_t len = i32();
        if (len < 0 || !need((size_t)len)) return std::string();
        std::string s((const char*)d + p, (size_t)len);
        p += (size_t)len;
        // names/strings are NUL-padded to 4-byte alignment in the container
        while (!s.empty() && s.back() == '\0') s.pop_back();
        return s;
    }
};

void ex_read_fields(ExReader& r, std::vector<ExField>& out);
void ex_read_value_body(ExReader& r, ExVal& v, const std::vector<ExField>* subfields);

void ex_read_tree(ExReader& r, std::shared_ptr<ExTree> t) {
    t->name = r.pstr();
    int32_t leaf = r.i32();
    t->is_leaf = leaf != 0;
    if (!t->is_leaf) {
        int32_t nc = r.i32();
        if (nc < 0 || nc > 1000000) { r.bad = true; return; }
        t->children.reserve((size_t)nc);
        for (int32_t k = 0; k < nc && !r.bad; k++) {
            auto c = std::make_shared<ExTree>();
            ex_read_tree(r, c);
            t->children.push_back(std::move(c));
        }
    } else {
        t->value.type = r.i32();
        size_t sz = (size_t)(uint32_t)r.i32();
        size_t start = r.p;
        t->leaf_name = r.pstr();
        ex_read_value_body(r, t->value, nullptr);
        if (r.p - start != sz) r.bad = true;
        r.i32();  // trailing zero
    }
}

void ex_read_list(ExReader& r, ExList& l) {
    int32_t ni = r.i32();
    if (ni < 0 || ni > 2000000) { r.bad = true; return; }
    l.items.resize((size_t)ni);
    for (int32_t k = 0; k < ni && !r.bad; k++) {
        ExVal& v = l.items[(size_t)k];
        v.type = r.i32();
        int32_t sz = r.i32();
        (void)sz;
        ex_read_value_body(r, v, nullptr);
    }
}

void ex_read_fields(ExReader& r, std::vector<ExField>& out);
void ex_read_one_field(ExReader& r, ExField& fl) {
    fl.type = r.i32();
    fl.name = r.pstr();
    fl.has_value = r.i32();
    fl.is_index = r.i32();
    if (fl.has_value) {
        fl.value.type = fl.type;
        ex_read_value_body(r, fl.value, nullptr);
    }
    if (fl.type == 4) {
        int32_t ns = r.i32();
        if (ns < 0 || ns > 255) { r.bad = true; return; }
        fl.subfields.resize((size_t)ns);
        for (int32_t j = 0; j < ns && !r.bad; j++) ex_read_one_field(r, fl.subfields[(size_t)j]);
    }
}

void ex_read_fields(ExReader& r, std::vector<ExField>& out) {
    int32_t nf = r.i32();
    if (nf < 0 || nf > 100000) { r.bad = true; return; }
    out.resize((size_t)nf);
    for (int32_t k = 0; k < nf && !r.bad; k++) ex_read_one_field(r, out[(size_t)k]);
}

void ex_read_table(ExReader& r, ExTable& t) {
    uint32_t a = (uint32_t)r.i32(), b = (uint32_t)r.i32();
    uint32_t cols = a, rows = b;
    if (cols != t.fields.size() && rows == t.fields.size()) std::swap(cols, rows);
    t.cols = cols;
    t.rows = rows;
    if ((uint64_t)cols * rows > 20000000ull) { r.bad = true; return; }
    t.cells.resize((size_t)cols * rows);
    for (uint32_t row = 0; row < rows && !r.bad; row++) {
        for (uint32_t col = 0; col < cols && !r.bad; col++) {
            ExVal& v = t.cells[(size_t)row * cols + col];
            v.type = r.i32();
            const std::vector<ExField>* sf = (col < t.fields.size() && t.fields[col].type == 4) ? &t.fields[col].subfields : nullptr;
            ex_read_value_body(r, v, sf);
        }
    }
}

void ex_read_value_body(ExReader& r, ExVal& v, const std::vector<ExField>* subfields) {
    switch (v.type) {
        case 1: v.i = r.i32(); break;
        case 2: v.f = r.f32(); break;
        case 3: v.s = r.pstr(); break;
        case 4: {
            v.table = std::make_shared<ExTable>();
            if (!subfields || subfields->empty()) {
                ex_read_fields(r, v.table->fields);
            } else {
                v.table->fields = *subfields;
            }
            ex_read_table(r, *v.table);
            break;
        }
        case 5: v.list = std::make_shared<ExList>(); ex_read_list(r, *v.list); break;
        case 6: v.tree = std::make_shared<ExTree>(); ex_read_tree(r, v.tree); break;
        default: r.bad = true; break;
    }
}

int ex_assign_ids(ExVal& v, int id) {
    v.id = id++;
    if (v.type == 4 && v.table) {
        for (auto& c : v.table->cells) id = ex_assign_ids(c, id);
    } else if (v.type == 5 && v.list) {
        for (auto& c : v.list->items) id = ex_assign_ids(c, id);
    } else if (v.type == 6 && v.tree) {
        std::function<int(ExTree&, int)> walk = [&](ExTree& t, int nid) -> int {
            if (t.is_leaf) return ex_assign_ids(t.value, nid);
            for (auto& ch : t.children) nid = walk(*ch, nid);
            return nid;
        };
        id = walk(*v.tree, id);
    }
    return id;
}
void ex_map_handles(ExVal& v, std::vector<ExVal*>& h) {
    if (v.id > 0 && v.id < (int)h.size()) h[(size_t)v.id] = &v;
    if (v.type == 4 && v.table) {
        for (auto& c : v.table->cells) ex_map_handles(c, h);
    } else if (v.type == 5 && v.list) {
        for (auto& c : v.list->items) ex_map_handles(c, h);
    } else if (v.type == 6 && v.tree) {
        std::function<void(ExTree&)> walk = [&](ExTree& t) {
            if (t.is_leaf) { ex_map_handles(t.value, h); return; }
            for (auto& ch : t.children) walk(*ch);
        };
        walk(*v.tree);
    }
}

ExVal* ex_table_cell(ExTable* t, int row, int col) {
    if (!t || row < 0 || col < 0 || (uint32_t)row >= t->rows || (uint32_t)col >= t->cols) return nullptr;
    return &t->cells[(size_t)row * t->cols + (size_t)col];
}
ExVal* ex_list_item(ExList* l, int idx) {
    if (!l || idx < 0 || (uint32_t)idx >= l->items.size()) return nullptr;
    return &l->items[(size_t)idx];
}
int ex_col_from_name(ExTable* t, const std::string& name) {
    if (!t) return -1;
    std::string n = name;
    while (!n.empty() && n.back() == '\0') n.pop_back();
    for (size_t k = 0; k < t->fields.size(); k++)
        if (t->fields[k].name == n) return (int)k;
    for (size_t k = 0; k < t->fields.size(); k++)
        if (ex_name_eq(t->fields[k].name, n)) return (int)k;
    return -1;
}
int ex_row_at_int_key(ExTable* t, int key) {
    if (!t) return -1;
    int col = -1;
    for (size_t k = 0; k < t->fields.size(); k++)
        if (t->fields[k].is_index) { col = (int)k; break; }
    if (col < 0 || t->fields[(size_t)col].type != 1) return -1;
    for (uint32_t row = 0; row < t->rows; row++) {
        const ExVal* c = ex_table_cell(t, (int)row, col);
        if (c && c->i == key) return (int)row;
    }
    return -1;
}
int ex_row_at_string_key(ExTable* t, const std::string& key0) {
    if (!t) return -1;
    std::string key = key0;
    while (!key.empty() && key.back() == '\0') key.pop_back();
    int col = -1;
    for (size_t k = 0; k < t->fields.size(); k++)
        if (t->fields[k].is_index) { col = (int)k; break; }
    if (col < 0 || t->fields[(size_t)col].type != 3) return -1;
    for (uint32_t row = 0; row < t->rows; row++) {
        const ExVal* c = ex_table_cell(t, (int)row, col);
        if (c && (c->s == key || ex_name_eq(c->s, key))) return (int)row;
    }
    return -1;
}
}  // namespace

std::shared_ptr<ExFile> sys4_ex_parse_bytes(const std::vector<uint8_t>& raw) {
    if (raw.size() < 36) return nullptr;
    if (std::memcmp(raw.data(), "HEAD", 4) != 0 || std::memcmp(raw.data() + 8, "EXTF", 4) != 0 ||
        std::memcmp(raw.data() + 20, "DATA", 4) != 0)
        return nullptr;
    uint32_t csize = 0, usize = 0, nblocks = 0;
    std::memcpy(&nblocks, raw.data() + 16, 4);
    std::memcpy(&csize, raw.data() + 24, 4);
    std::memcpy(&usize, raw.data() + 28, 4);
    if (32 + (uint64_t)csize > raw.size() || usize > (1u << 30)) return nullptr;
    // Build the byte rotation table (bit-count based).
    static uint8_t table[256];
    static bool init = false;
    if (!init) {
        for (int i = 0; i < 256; i++) {
            int t = i;
            t = (t & 0x55) + ((t >> 1) & 0x55);
            t = (t & 0x33) + ((t >> 2) & 0x33);
            t = (t & 0x0F) + ((t >> 4) & 0x0F);
            int r;
            if ((t & 1) == 0) r = ((i << (8 - t)) | (i >> t)) & 0xFF;
            else r = ((i >> (8 - t)) | (i << t)) & 0xFF;
            table[i] = (uint8_t)r;
        }
        init = true;
    }
    std::vector<uint8_t> comp(raw.begin() + 32, raw.begin() + 32 + csize);
    for (auto& b : comp) b = table[b];
    std::vector<uint8_t> plain;
    if (!sys4_zlib_inflate_impl(comp.data(), comp.size(), plain, usize) || plain.size() < usize) return nullptr;
    plain.resize(usize);
    ExReader r;
    r.d = plain.data();
    r.n = plain.size();
    auto ex = std::make_shared<ExFile>();
    ex->blocks.resize(nblocks);
    for (uint32_t k = 0; k < nblocks && !r.bad; k++) {
        ExBlock& b = ex->blocks[k];
        b.val.type = r.i32();
        uint32_t bsize = (uint32_t)r.i32();
        size_t start = r.p;
        b.name = r.pstr();
        ex_read_value_body(r, b.val, nullptr);
        if (r.p - start != bsize) { /* tolerant: keep parsed data */ }
    }
    int id = 1;
    for (auto& b : ex->blocks) id = ex_assign_ids(b.val, id);
    ex->handles.assign((size_t)id, nullptr);
    for (auto& b : ex->blocks) ex_map_handles(b.val, ex->handles);
    if (std::getenv("VG_SYS4_EXDBG")) {
        std::fprintf(stderr, "[ex load] blocks=%u bad=%d pos=%zu/%zu ids=%d\n", nblocks, (int)r.bad, r.p, r.n, id);
        for (uint32_t k = 0; k < nblocks; k++) {
            std::fprintf(stderr, "[ex block %u] type=%d name_hex=", k, ex->blocks[k].val.type);
            for (unsigned char ch : ex->blocks[k].name) std::fprintf(stderr, "%02x", ch);
            std::fprintf(stderr, "\n");
        }
    }
    return ex;
}

std::shared_ptr<ExFile> sys4_ex_load_file(const std::string& path) {
    std::vector<uint8_t> raw;
    if (!read_file_utf8(path, raw)) return nullptr;
    return sys4_ex_parse_bytes(raw);
}

// ================================================================ dispatcher
bool Vm::hll_impl(int libno, int fno) {
    // AIN v11+ (System4.2): generic Array / String libraries and friends.
    if (ain.version >= 11 && hll_impl_v11(libno, fno)) return true;
    const std::string& lib = ain.libs[libno].name;
    const std::string& fn = ain.libs[libno].funcs[fno].name;
    HllState& s = *hs;
    GfxState* g = gfx;
    std::unique_lock<std::recursive_mutex> glk(g ? g->mu : dummy_gfx_mu());
    auto set_surface = [&](int no, int w, int h) -> Image* {
        Image* im = dst_image(*this, no);
        if (im && w > 0 && h > 0) ensure_image(*im, w, h);
        return im;
    };

    // ---------------- Math ----------------
    if (lib == "Math") {
        const double D2R = 3.14159265358979323846 / 180.0;
        if (fn == "Cos") { ret_float((float)std::cos(hfloat(0) * D2R)); return true; }
        if (fn == "Sin") { ret_float((float)std::sin(hfloat(0) * D2R)); return true; }
        if (fn == "Tan") { ret_float((float)std::tan(hfloat(0) * D2R)); return true; }
        if (fn == "Sqrt") { ret_float(std::sqrt(std::max(0.0f, hfloat(0)))); return true; }
        if (fn == "Asin") { ret_float((float)(std::asin(std::clamp(hfloat(0), -1.0f, 1.0f)) / D2R)); return true; }
        if (fn == "Acos") { ret_float((float)(std::acos(std::clamp(hfloat(0), -1.0f, 1.0f)) / D2R)); return true; }
        if (fn == "Atan") { ret_float((float)(std::atan(hfloat(0)) / D2R)); return true; }
        if (fn == "Atan2") { ret_float((float)(std::atan2(hfloat(0), hfloat(1)) / D2R)); return true; }
        const HllFunc& mf = ain.libs[libno].funcs[fno];
        int mat0 = mf.args.empty() ? 0 : mf.args[0].type.data;
        bool mfloat = mat0 == T_FLOAT || mf.ret.data == T_FLOAT;
        int mnargs = (int)mf.args.size();
        if (fn == "Abs") { if (mfloat) ret_float(std::fabs(hfloat(0))); else ret_int(std::abs(hint(0))); return true; }
        if (fn == "AbsF") { ret_float(std::fabs(hfloat(0))); return true; }
        if (fn == "Round") { ret_int((int32_t)std::lround(hfloat(0))); return true; }
        if (fn == "Pow") { ret_float((float)std::pow(hfloat(0), hfloat(1))); return true; }
        if (fn == "Log") { ret_float((float)std::log(hfloat(0))); return true; }
        if (fn == "Log10") { ret_float((float)std::log10(hfloat(0))); return true; }
        if (fn == "Ceil") { ret_int((int32_t)std::ceil(hfloat(0))); return true; }
        if (fn == "Floor") { ret_int((int32_t)std::floor(hfloat(0))); return true; }
        if (fn == "SetSeed" || fn == "MTSetSeed") { rng().seed((uint32_t)hint(0)); ret_void(); return true; }
        if (fn == "SetSeedByCurrentTime" || fn == "MTSetSeedByCurrentTime") { rng().seed((uint32_t)std::time(nullptr)); ret_void(); return true; }
        if (fn == "Rand" || fn == "MTRand") { ret_int((int32_t)(rng()() & 0x7fffffff)); return true; }
        if (fn == "RandF" || fn == "MTRandF") { std::uniform_real_distribution<float> d(0.0f, 1.0f); ret_float(d(rng())); return true; }
        if (fn == "MTRandFInclude1") { std::uniform_real_distribution<float> d(0.0f, 1.0f); ret_float(d(rng())); return true; }
        if (fn == "Min" && mfloat) { float m = hfloat(0); for (int k = 1; k < mnargs && k < 4; k++) m = std::min(m, hfloat(k)); ret_float(m); return true; }
        if (fn == "Max" && mfloat) { float m = hfloat(0); for (int k = 1; k < mnargs && k < 4; k++) m = std::max(m, hfloat(k)); ret_float(m); return true; }
        if (fn == "Min") { int m = hint(0); for (int k = 1; k < mnargs && k < 4; k++) m = std::min(m, hint(k)); ret_int(m); return true; }
        if (fn == "Max") { int m = hint(0); for (int k = 1; k < mnargs && k < 4; k++) m = std::max(m, hint(k)); ret_int(m); return true; }
        if (fn == "Clamp") { if (mfloat) ret_float(std::clamp(hfloat(0), hfloat(1), hfloat(2))); else ret_int(std::clamp(hint(0), hint(1), hint(2))); return true; }
        if (fn == "MinF") { ret_float(std::min(hfloat(0), hfloat(1))); return true; }
        if (fn == "MaxF") { ret_float(std::max(hfloat(0), hfloat(1))); return true; }
        if (fn == "Swap") { int32_t t = href_i(0); href_i(0) = href_i(1); href_i(1) = t; ret_void(); return true; }
        if (fn == "SwapF") { float t = href_f(0); href_setf(0, href_f(1)); href_setf(1, t); ret_void(); return true; }
        return false;
    }

    // ---------------- SystemService ----------------
    if (lib == "SystemService") {
        if (fn == "GetMixerNumof") { ret_int(8); return true; }
        if (fn == "GetMixerName") { set_str(hargs[1].raw, "Master"); ret_bool(true); return true; }
        if (fn == "GetMixerVolume" || fn == "GetMixerDefaultVolume") { href_i(1) = 100; ret_bool(true); return true; }
        if (fn == "GetMixerMute") { href_i(1) = 0; ret_bool(true); return true; }
        if (fn == "SetMixerName" || fn == "SetMixerVolume" || fn == "SetMixerMute") { ret_bool(true); return true; }
        if (fn == "GetGameVersion") { ret_int(ain.gver ? ain.gver : 100); return true; }
        if (fn == "GetGameName") { set_str(hargs[0].raw, sys4_from_utf8(game_name, encoding)); ret_void(); return true; }
        // Rance03's main() validates the title token returned by the game exe's
        // SystemService.GetGameTitle (substring digit checks: T[7]==T[31],
        // T[4..10]+T[14..18]+T[32..34] == "oi@64sd54di8zd5", T[13]*T[19]==21).
        // The token embedded in Rance03.exe satisfies it; other titles (none of
        // the tested ones expose GetGameTitle) fall back to the folder name.
        if (fn == "GetGameTitle") {
            static const char* kRance03Title = "4aluoi@64sdfg354di87sd6f5g4s8e46zd5f4gs987gas";
            set_str(hargs[0].raw, sys4_from_utf8(kRance03Title, encoding));
            ret_void();
            return true;
        }
        if (fn == "GetGameFolderPath") { set_str(hargs[0].raw, root_dir); ret_void(); return true; }
        if (fn == "GetViewWidth" || fn == "GetScreenWidth") { ret_int(g ? g->width : 800); return true; }
        if (fn == "GetViewHeight" || fn == "GetScreenHeight") { ret_int(g ? g->height : 600); return true; }
        if (fn == "IsFullScreen") { ret_bool(false); return true; }
        if (fn == "GetUsePower2Texture") { ret_bool(false); return true; }
        if (fn == "GetAntiAliasingMode" || fn == "GetWaitVSyncMode") { ret_int(0); return true; }
        if (fn == "GetWindowSetting" || fn == "GetMouseCursorConfig") { if (hargs.size() > 1) href_i(1) = 0; ret_bool(true); return true; }
        if (fn == "GetDate") {
            std::time_t t = std::time(nullptr);
            std::tm tm{};
#ifdef _WIN32
            localtime_s(&tm, &t);
#else
            localtime_r(&t, &tm);
#endif
            if (hargs.size() >= 4) { href_i(0) = tm.tm_year + 1900; href_i(1) = tm.tm_mon + 1; href_i(2) = tm.tm_mday; href_i(3) = tm.tm_wday; }
            ret_void();
            return true;
        }
        if (fn == "GetTime") {
            std::time_t t = std::time(nullptr);
            std::tm tm{};
#ifdef _WIN32
            localtime_s(&tm, &t);
#else
            localtime_r(&t, &tm);
#endif
            if (hargs.size() >= 3) { href_i(0) = tm.tm_hour; href_i(1) = tm.tm_min; href_i(2) = tm.tm_sec; }
            ret_void();
            return true;
        }
        if (fn == "IsResetOnce" || fn == "IsExistPlayingManual" || fn == "IsExistSystemMessage") { ret_bool(false); return true; }
        if (fn == "PopSystemMessage") { ret_bool(false); return true; }
        if (fn == "Debug_GetUseVideoMemorySize") { ret_int(64 * 1024 * 1024); return true; }
        if (fn == "UpdateView" || fn == "ChangeNormalScreen" || fn == "ChangeFullScreen" || fn == "InitMainWindowPosAndSize" ||
            fn == "SetUsePower2Texture" || fn == "SetAntiAliasingMode" || fn == "SetWaitVSyncMode" || fn == "SetWindowSetting" ||
            fn == "SetMouseCursorConfig" || fn == "MoveMouseCursorPosImmediately" || fn == "SetHideMouseCursorByGame" ||
            fn == "RestrainScreensaver" || fn == "OpenPlayingManual") { ret_bool(true); return true; }
        if (fn == "GetHideMouseCursorByGame" || fn == "RunProgram" || fn == "IsOpenedMutex") { ret_bool(false); return true; }
        // Built-in "trial / integrity" helpers used by several AliceSoft titles.
        if (fn == "Rance0123456789") { set_str(hargs[0].raw, "-RANCE010ECNAR-"); ret_void(); return true; }
        if (fn == "XXXXX01XXXXXXXX") { set_str(hargs[0].raw, "RANCE01RANCEKAKKOII"); ret_void(); return true; }
        if (fn == "Rance96161988") { set_str(hargs[0].raw, "=Rance99/RANCE99="); ret_void(); return true; }
        if (fn == "Test") { set_str(hargs[0].raw, "DELETE ALL 758490275489207548093"); ret_void(); return true; }
        if (fn == "DRPKT") { set_str(hargs[0].raw, "DRPKT QWERTY NUFUAUEO 75849027582754829"); ret_void(); return true; }
        if (fn == "XXX") { set_str(hargs[0].raw, "FORMAT HDD ERASE 578205024758284076520478254092784789752384758204687293"); ret_void(); return true; }
        return false;
    }

    // ---------------- IbisInputEngine / input ----------------
    if (lib == "IbisInputEngine") {
        if (fn == "Mouse_GetPos") {
            if (hargs.size() >= 2) { href_i(0) = mouse_x; href_i(1) = mouse_y; }
            ret_bool(true);
            return true;
        }
        if (fn == "Mouse_MovePosImmediately") { mouse_x = hint(0); mouse_y = hint(1); ret_bool(true); return true; }
        if (fn == "Mouse_HideCursorByGame") { ret_bool(true); return true; }
        if (fn == "Mouse_IsHideCursorByGame") { ret_bool(false); return true; }
        if (fn == "Mouse_HideByStepMessage" || fn == "MouseWheel_ClearCount") { mouse_wheel = 0; ret_void(); return true; }
        if (fn == "MouseWheel_GetCount") { if (hargs.size() >= 2) { href_i(0) = 0; href_i(1) = 0; } ret_void(); return true; }
        if (fn == "Key_IsDown") {
            int kc = hint(0);
            bool down = (kc >= 0 && kc < 256) ? key_state[kc] != 0 : false;
            ret_bool(down || (auto_mode && (kc == 0x1c || kc == 0x0d || kc == 0x20)));
            return true;
        }
        if (fn == "Joystick_ClearCaptureFlag") { ret_void(); return true; }
        if (fn == "Joystick_GetNumofDevice") { ret_int(0); return true; }
        if (fn == "Joystick_IsKeyDown") { ret_bool(false); return true; }
        if (fn == "Joystick_GetAxis") { ret_float(0.0f); return true; }
        if (fn == "GetKeyState" || fn == "Keyboard_GetState") { ret_bool(false); return true; }
        return false;
    }

    // ---------------- FileOperation / File / File2 / TextFile / VSFile ----------------
    if (lib == "FileOperation") {
        if (fn == "ExistFile") {
            std::string nm = hutf8(0);
            bool ex = ars.file_exists(nm) || path_exists_utf8(root_dir + "/" + nm);
            ret_bool(ex);
            return true;
        }
        if (fn == "ExistFolder") { ret_bool(path_exists_utf8(root_dir + "/" + hutf8(0))); return true; }
        if (fn == "GetFileSize") {
            std::vector<uint8_t> d;
            if (ars.read_file(hutf8(0), d)) { ret_int((int32_t)d.size()); return true; }
            uint64_t sz = 0;
            if (file_size_utf8(root_dir + "/" + hutf8(0), sz)) { ret_int((int32_t)sz); return true; }
            ret_int(0);
            return true;
        }
        if (fn == "GetFileCreationTime" || fn == "GetFileLastAccessTime" || fn == "GetFileLastWriteTime") { ret_int(0); return true; }
        if (fn == "CreateFolder" || fn == "DeleteFile" || fn == "DeleteFolder" || fn == "CopyFile") { ret_bool(false); return true; }
        return false;
    }
    if (lib == "File" || lib == "File2" || lib == "VSFile" || lib == "TextFile" || fn == "TextFileWriter") {
        // Not needed for the title path; minimal defaults
        if (fn == "Exist" || fn == "IsExist") { ret_bool(ars.file_exists(hutf8(0))); return true; }
        return false;
    }

    // ---------------- legacy GUI parts engine (GUIEngine.Parts_* / GoatGUIEngine.*) ----------------
    // Minimal clean-room model: each part maps onto one GfxState sprite so the
    // existing sprite compositor (with parent-relative positions and text
    // overlay) renders it. Covers CG/text/font/position/z/alpha/show/parent and
    // the parts construction process (fill/rect/CG/draw/cut-CG).
    if (lib == "GUIEngine" || lib == "GoatGUIEngine" || lib == "PartsEngine") {
        HllState& s = *hs;
        const bool goat = lib == "GoatGUIEngine";
        const bool pe = lib == "PartsEngine";
        std::string f = fn;
        if (!goat && f.rfind("Parts_", 0) == 0) f = f.substr(6);
        auto A = [&](int i) -> int { return i < (int)hargs.size() ? hint(i) : 0; };
        auto F = [&](int i) -> float { return i < (int)hargs.size() ? hfloat(i) : 0.0f; };
        auto S = [&](int i) -> std::string { return i < (int)hargs.size() ? hraw(i) : std::string(); };
        auto part_exists = [&](int no) -> bool { auto it = s.parts.find(no); return it != s.parts.end() && it->second.exists; };
        auto getp = [&](int no) -> HllPart& { HllPart& p = s.parts[no]; p.exists = true; return p; };
        auto sync = [&](int no) {
            GfxState* gg = gfx;
            if (!gg) return;
            auto it = s.parts.find(no);
            auto& sp = gg->sprites[no];
            if (it == s.parts.end() || !it->second.exists) {
                sp.exists = false;
                sp.show = false;
                sp.img.reset();
                sp.text.clear();
                sp.text_img.reset();
                sp.parent = -1;
                return;
            }
            HllPart& p = it->second;
            sp.id = no;
            sp.exists = p.exists;
            sp.show = p.show;
            sp.z = p.z;
            sp.x = p.x;
            sp.y = p.y;
            sp.parent = p.parent;
            sp.alpha = std::clamp(p.alpha, 0, 255);
            sp.blend_rate = 255;
            sp.bright = 0;
            if (p.dirty) {
                sp.text_img.reset();
                sp.img.reset();
                p.dirty = false;
            }
            if (p.img) {
                // Surface area (Rance03): Parts_SetPartsCGSurfaceArea selects the visible
                // rectangle of a CG part; Parts_SetPartsConstructionSurfaceArea selects the
                // rectangle of a construction-process-built part. Without this the whole
                // source image is drawn (e.g. a 128x256 four-frame button strip instead
                // of its 128x64 frame). Clamped to the source bounds.
                int ax = 0, ay = 0, aw = 0, ah = 0;
                if (p.area_w > 0 && p.area_h > 0) { ax = p.area_x; ay = p.area_y; aw = p.area_w; ah = p.area_h; }
                else if (p.cp_area_w > 0 && p.cp_area_h > 0) { ax = p.cp_area_x; ay = p.cp_area_y; aw = p.cp_area_w; ah = p.cp_area_h; }
                ax = std::clamp(ax, 0, p.img->width);
                ay = std::clamp(ay, 0, p.img->height);
                aw = std::clamp(aw, 0, p.img->width - ax);
                ah = std::clamp(ah, 0, p.img->height - ay);
                if (aw > 0 && ah > 0 && (ax != 0 || ay != 0 || aw != p.img->width || ah != p.img->height)) {
                    auto crop = std::make_shared<Image>();
                    crop->width = aw; crop->height = ah; crop->has_alpha = p.img->has_alpha;
                    crop->bgra.resize((size_t)aw * ah * 4);
                    for (int y = 0; y < ah; y++)
                        std::memcpy(&crop->bgra[(size_t)y * aw * 4], &p.img->bgra[((size_t)(ay + y) * p.img->width + ax) * 4], (size_t)aw * 4);
                    sp.img = crop;
                    sp.w = aw;
                    sp.h = ah;
                } else {
                    sp.img = p.img;
                    sp.w = p.img->width;
                    sp.h = p.img->height;
                }
            } else {
                sp.img.reset();
            }
            sp.text = p.text;
            sp.text_overlay = !p.text.empty() && (bool)p.img;
            // OriginPosMode (PartsEngine numpad layout: 7=top-left 8=top 9=top-right
            // 4=left 5=center 6=right 1=bottom-left 2=bottom 3=bottom-right; 0 = none).
            // The renderer places the part at pos - origin.
            {
                int ow = 0, oh = 0;
                if (sp.img) { ow = sp.img->width; oh = sp.img->height; }
                else if (!p.text.empty()) {
                    int size = p.font_size > 0 ? p.font_size : 24;
                    for (uint32_t cp : utf8_codepoints(p.text)) if (cp != '\n' && cp != '\r') ow += (cp < 0x80 ? size / 2 : size) + p.char_space;
                    oh = size + 4;
                }
                int ox = 0, oy = 0;
                switch (p.origin_mode) {
                    case 1: ox = 0; oy = oh; break;
                    case 2: ox = ow / 2; oy = oh; break;
                    case 3: ox = ow; oy = oh; break;
                    case 4: ox = 0; oy = oh / 2; break;
                    case 5: ox = ow / 2; oy = oh / 2; break;
                    case 6: ox = ow; oy = oh / 2; break;
                    case 8: ox = ow / 2; oy = 0; break;
                    case 9: ox = ow; oy = 0; break;
                    default: break;
                }
                sp.origin_x = ox;
                sp.origin_y = oy;
            }
            sp.font_size = p.font_size > 0 ? p.font_size : 24;
            sp.font_color = (std::clamp(p.font_r, 0, 255) << 16) | (std::clamp(p.font_g, 0, 255) << 8) | std::clamp(p.font_b, 0, 255);
            sp.font_edge = (std::clamp(p.edge_r, 0, 255) << 16) | (std::clamp(p.edge_g, 0, 255) << 8) | std::clamp(p.edge_b, 0, 255);
            sp.font_edge_w = std::clamp(p.edge_w, 0, 8);
            sp.font_weight = p.bold;
            sp.font_space = p.char_space;
            sp.add_r = p.add_r; sp.add_g = p.add_g; sp.add_b = p.add_b;
            sp.mul_r = p.mul_r; sp.mul_g = p.mul_g; sp.mul_b = p.mul_b;
        };
        auto name_candidates = [&](const std::string& raw) -> std::vector<std::string> {
            std::vector<std::string> v;
            if (is_valid_utf8(raw)) v.push_back(raw);
            std::string a = sys4_to_utf8(raw, "cp932");
            if (!a.empty() && a != raw) v.push_back(a);
            std::string b = sys4_to_utf8(raw, "gbk");
            if (!b.empty() && b != raw && b != a) v.push_back(b);
            if (v.empty()) v.push_back(raw);
            return v;
        };
        auto try_read_cg = [&](const std::string& nm, Image& im) -> bool {
            static const char* exts[] = {"", ".QNT", ".qnt", ".PNG", ".png", ".JPG", ".jpg", ".JPEG", ".jpeg", ".WEBP", ".webp", ".BMP", ".bmp"};
            for (const char* e : exts) {
                std::vector<uint8_t> d;
                if (ars.read_file(nm + e, d) && decode_sys4_image(d, im, nullptr)) return true;
            }
            return false;
        };
        auto load_cg = [&](const std::string& raw_name, Image& im) -> bool {
            for (const auto& nm : name_candidates(raw_name))
                if (try_read_cg(nm, im)) return true;
            // Rance03 CG archive carries some system art under a "trim_" prefix.
            for (const auto& nm : name_candidates(raw_name)) {
                std::string bn = nm;
                size_t sl = bn.find_last_of("/\\");
                std::string dir = sl == std::string::npos ? std::string() : bn.substr(0, sl + 1);
                std::string base = sl == std::string::npos ? bn : bn.substr(sl + 1);
                if (try_read_cg(dir + "trim_" + base, im)) return true;
            }
            bool all_digits = !raw_name.empty();
            for (char c : raw_name) if (c < '0' || c > '9') { all_digits = false; break; }
            if (all_digits) {
                int no = std::atoi(raw_name.c_str());
                for (const auto& ar : ars.archives) {
                    if (ar.kind != 0) continue;
                    std::string p = sys4_norm_name(ar.path);
                    size_t sl = p.find_last_of('/');
                    std::string base = sl == std::string::npos ? p : p.substr(sl + 1);
                    std::vector<uint8_t> d;
                    if (ars.read_afa_number(base, no, d) && decode_sys4_image(d, im, nullptr)) return true;
                }
            }
            if (std::getenv("VG_SYS4_CGDBG"))
                std::fprintf(stderr, "[parts CG] not found: %s\n", name_candidates(raw_name).empty() ? raw_name.c_str() : name_candidates(raw_name)[0].c_str());
            return false;
        };
        auto text_width = [&](const HllPart& p) -> int {
            if (p.img) return p.img->width;
            int size = p.font_size > 0 ? p.font_size : 24;
            int w = 0;
            for (uint32_t cp : utf8_codepoints(p.text)) w += (cp < 0x80 ? size / 2 : size) + p.char_space;
            return w;
        };
        auto text_height = [&](const HllPart& p) -> int {
            if (p.img) return p.img->height;
            int size = p.font_size > 0 ? p.font_size : 24;
            return size + 4;
        };
        auto blit_img = [&](Image& dst, const Image& src, int dx, int dy, int sx, int sy, int dw, int dh, int sw, int sh) -> bool {
            if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return false;
            for (int y = 0; y < dh; y++) {
                int ty = dy + y, fy = sy + (int)((long long)y * sh / dh);
                if (ty < 0 || ty >= dst.height || fy < 0 || fy >= src.height) continue;
                for (int x = 0; x < dw; x++) {
                    int tx = dx + x, fx = sx + (int)((long long)x * sw / dw);
                    if (tx < 0 || tx >= dst.width || fx < 0 || fx >= src.width) continue;
                    const uint8_t* sp = &src.bgra[((size_t)fy * src.width + fx) * 4];
                    int sa = src.has_alpha ? sp[3] : 255;
                    if (sa <= 0) continue;
                    blend_px(dst, tx, ty, sp[0], sp[1], sp[2], sa);
                }
            }
            return true;
        };

        // AIN v11+ PartsEngine (Rance03/09/10) exposes GoatGUIEngine-like parts
        // under "Parts_*" plus "Component" aliases and a few no-op setters.
        if (pe) {
            if (f == "SetComponentPos") { HllPart& p = getp(A(0)); p.x = (int)std::lround(F(1)); p.y = (int)std::lround(F(2)); sync(A(0)); ret_void(); return true; }
            if (f == "SetComponentPosZ") { HllPart& p = getp(A(0)); p.z = (int)std::lround(F(1)); sync(A(0)); ret_void(); return true; }
            if (f == "SetComponentShow") { HllPart& p = getp(A(0)); p.show = A(1) != 0; sync(A(0)); ret_void(); return true; }
            if (f == "SetComponentAlpha") { HllPart& p = getp(A(0)); p.alpha = A(1); sync(A(0)); ret_void(); return true; }
            if (f == "SetComponentOriginPosMode") { HllPart& p = getp(A(0)); p.origin_mode = A(1); sync(A(0)); ret_void(); return true; }
            if (f == "SetComponentMessageWindowShowLink") { HllPart& p = getp(A(0)); p.msg_link = A(1); ret_void(); return true; }
            if (f == "SetComponentAddColor") { HllPart& p = getp(A(0)); p.add_r = A(1); p.add_g = A(2); p.add_b = A(3); ret_void(); return true; }
            if (f == "SetComponentMulColor") { HllPart& p = getp(A(0)); p.mul_r = A(1); p.mul_g = A(2); p.mul_b = A(3); ret_void(); return true; }
            if (f == "SetComponentType" || f == "SetWantSaveBackScene" || f == "SetDelegateIndex" || f == "SetComponentDrawFilter" ||
                f == "SetComponentMagX" || f == "SetComponentMagY" || f == "SetComponentRotateX" || f == "SetComponentRotateY" ||
                f == "SetComponentRotateZ" || f == "SetComponentMargin" || f == "SetComponentAlphaClipper" ||
                f == "SetComponentTextureFilterType" || f == "SetComponentMipmap" || f == "SetComponentSpeedupRateByMessageSkip" ||
                f == "SetFuncIndex" || f == "SetComponentPickable") {
                getp(A(0));
                ret_void();
                return true;
            }
            if (f == "SetComment") { ret_bool(true); return true; }
            if (f == "PartsFunc") { ret_int(0); return true; }
            if (f == "GetActiveController") { ret_int(0); return true; }
        }
        if (f == "Init") { ret_bool(true); return true; }
        if (f == "Update" || f == "UpdateComponent" || f == "UpdateParts" || f == "BeginInput" || f == "EndInput" ||
            f == "UpdateInputState" || f == "SetFocus" || f == "PushController" || f == "PopController" ||
            f == "StopSoundWithoutSystemSound" || f == "ReleaseMessage" || f == "PopMessage" ||
            f == "BeginClick" || f == "EndClick" || f == "BeginMotion" || f == "EndMotion" || f == "SetMotionTime" ||
            f == "SetThumbnailReductionSize" || f == "SetThumbnailMode" || f == "SetClickMissSoundNumber") {
            ret_void();
            return true;
        }
        if (f == "IsFocus") { ret_bool(true); return true; }
        if (f == "IsMotion") { ret_bool(false); return true; }
        if (f == "GetMotionEndTime") { ret_int(0); return true; }
        if (f == "GetMessageType") {
            // legacy GUIEngine enum: 0 = no message; AIN v11+ PartsEngine: -1 = no message
            ret_int(pe && ain.version >= 11 ? -1 : 0);
            return true;
        }
        if (f == "GetMessagePartsNumber" || f == "GetMessageDelegateIndex" || f == "GetDelegateIndex") { ret_int(0); return true; }
        if (f == "GetMessageVariableCount") { ret_int(0); return true; }
        if (f == "GetMessageVariableType" || f == "GetMessageVariableInt" || f == "GetMessageVariableBool") { ret_int(0); return true; }
        if (f == "GetMessageVariableFloat") { ret_float(0.0f); return true; }
        if (f == "GetMessageVariableString") { if (hargs.size() > 1) set_str(hargs[1].raw, ""); ret_void(); return true; }
        if (f == "GetComputePartsNumber" || f == "GetClickPartsNumber") { ret_int(s.click_parts_no); return true; }
        if (f == "GetFreeNumber") {
            int32_t& nxt = s.part_next[lib];
            if (nxt == 0) nxt = pe ? 1 : 100000;
            int n = nxt;
            while (s.parts.count(n)) n++;
            nxt = n + 1;
            ret_int(n);
            return true;
        }
        if (f == "IsExist") { ret_bool(part_exists(A(0))); return true; }
        if (f == "Release" || f == "ReleaseParts") {
            int no = A(0);
            s.parts.erase(no);
            sync(no);
            ret_bool(true);
            return true;
        }
        if (f == "ReleaseAll" || f == "ReleaseAllParts" || f == "ReleaseAllPartsWithoutSystem") {
            std::vector<int> nos;
            for (auto& kv : s.parts) nos.push_back(kv.first);
            s.parts.clear();
            for (int no : nos) sync(no);
            ret_void();
            return true;
        }
        if (f == "SetPos") { HllPart& p = getp(A(0)); p.x = A(1); p.y = A(2); sync(A(0)); ret_void(); return true; }
        if (f == "SetZ") { HllPart& p = getp(A(0)); p.z = A(1); sync(A(0)); ret_void(); return true; }
        if (f == "SetShow") { HllPart& p = getp(A(0)); p.show = A(1) != 0; sync(A(0)); ret_void(); return true; }
        if (f == "SetAlpha") { HllPart& p = getp(A(0)); p.alpha = A(1); sync(A(0)); ret_void(); return true; }
        if (f == "SetDrawFilter" || f == "SetSpeedupRateByMessageSkip") { ret_void(); return true; }
        if (f == "SetAddColor") { HllPart& p = getp(A(0)); p.add_r = A(1); p.add_g = A(2); p.add_b = A(3); sync(A(0)); ret_void(); return true; }
        if (f == "SetMultiplyColor") { HllPart& p = getp(A(0)); p.mul_r = A(1); p.mul_g = A(2); p.mul_b = A(3); sync(A(0)); ret_void(); return true; }
        if (f == "GetAddColor" || f == "GetMultiplyColor") {
            HllPart& p = getp(A(0));
            bool add = f == "GetAddColor";
            if (hargs.size() >= 4) { href_i(1) = add ? p.add_r : p.mul_r; href_i(2) = add ? p.add_g : p.mul_g; href_i(3) = add ? p.add_b : p.mul_b; }
            ret_void();
            return true;
        }
        if (f == "SetClickable") { HllPart& p = getp(A(0)); p.clickable = A(1) != 0; ret_void(); return true; }
        if (f == "SetPassCursor") { HllPart& p = getp(A(0)); p.pass_cursor = A(1) != 0; ret_void(); return true; }
        if (f == "SetDrag") { HllPart& p = getp(A(0)); p.drag = A(1) != 0; ret_void(); return true; }
        if (f == "SetPartsOriginPosMode") { HllPart& p = getp(A(0)); p.origin_mode = A(1); sync(A(0)); ret_void(); return true; }
        if (f == "SetParentPartsNumber") { HllPart& p = getp(A(0)); p.parent = A(1); sync(A(0)); ret_void(); return true; }
        if (f == "GetPartsX") { ret_int(part_exists(A(0)) ? s.parts[A(0)].x : 0); return true; }
        if (f == "GetPartsY") { ret_int(part_exists(A(0)) ? s.parts[A(0)].y : 0); return true; }
        if (f == "GetPartsZ") { ret_int(part_exists(A(0)) ? s.parts[A(0)].z : 0); return true; }
        if (f == "GetPartsShow") { ret_bool(part_exists(A(0)) ? s.parts[A(0)].show : false); return true; }
        if (f == "GetPartsAlpha") { ret_int(part_exists(A(0)) ? s.parts[A(0)].alpha : 0); return true; }
        if (f == "GetPartsClickable") { ret_bool(part_exists(A(0)) ? s.parts[A(0)].clickable : false); return true; }
        if (f == "GetPartsOriginPosMode") { ret_int(part_exists(A(0)) ? s.parts[A(0)].origin_mode : 0); return true; }
        if (f == "GetPartsMessageWindowShowLink") { ret_bool(part_exists(A(0)) ? s.parts[A(0)].msg_link != 0 : false); return true; }
        if (f == "SetPartsMessageWindowShowLink") { HllPart& p = getp(A(0)); p.msg_link = A(1); ret_void(); return true; }
        if (f == "GetPartsWidth") { ret_int(part_exists(A(0)) ? text_width(s.parts[A(0)]) : 0); return true; }
        if (f == "GetPartsHeight") { ret_int(part_exists(A(0)) ? text_height(s.parts[A(0)]) : 0); return true; }
        if (f == "GetPartsUpperLeftPosX") { ret_int(part_exists(A(0)) ? s.parts[A(0)].x : 0); return true; }
        if (f == "GetPartsUpperLeftPosY") { ret_int(part_exists(A(0)) ? s.parts[A(0)].y : 0); return true; }
        if (f == "GetPartsMagX") { ret_float(part_exists(A(0)) ? s.parts[A(0)].mag_x : 1.0f); return true; }
        if (f == "GetPartsMagY") { ret_float(part_exists(A(0)) ? s.parts[A(0)].mag_y : 1.0f); return true; }
        if (f == "SetPartsMagX") { HllPart& p = getp(A(0)); p.mag_x = F(1); ret_void(); return true; }
        if (f == "SetPartsMagY") { HllPart& p = getp(A(0)); p.mag_y = F(1); ret_void(); return true; }
        if (f == "SetPartsRotateX" || f == "SetPartsRotateY" || f == "SetPartsRotateZ" || f == "SetPartsAlphaClipperPartsNumber") { ret_void(); return true; }
        if (f == "SetPartsPixelDecide" || f == "SetPartsGroupNumber" || f == "SetPartsGroupDecideOnCursor" ||
            f == "SetPartsGroupDecideClick" || f == "SetOnCursorShowLinkPartsNumber" || f == "SetPartsOnCursorSoundNumber" ||
            f == "SetPartsClickSoundNumber" || f == "SetPartsRectangleDetectionSize" || f == "SetPartsFlash" ||
            f == "SetPartsFlashAndStop" || f == "StopPartsFlash" || f == "StartPartsFlash" || f == "GoFramePartsFlash" ||
            f == "SetPartsCGDetectionSize" || f == "SetPartsCGDetectionSurfaceArea" || f == "SetPartsFlat" ||
            f == "SetPartsFlatAndStop" || f == "StopPartsFlat" || f == "StartPartsFlat" || f == "GoFramePartsFlat" ||
            f == "SetPartsFlatSurfaceArea" || f == "SetPartsTextSurfaceArea" || f == "SetPartsTextHighlight" ||
            f == "AddPartsTextHighlight" || f == "ClearPartsTextHighlight" || f == "SetPartsTextCountReturn" ||
            f == "SetPartsRectangleDetectionSurfaceArea" || f == "SetHGaugeCG" || f == "SetVGaugeCG" ||
            f == "SetNumeralCG" || f == "SetPartsInputState" ||
            f == "SetPartsResetTimerByChangeInputStatus") {
            HllPart& p = getp(A(0));
            if (f == "SetPartsFlat" || f == "SetPartsFlatAndStop") p.dirty = true;
            ret_bool(true);
            return true;
        }
        if (f == "IsPartsFlashEnd" || f == "IsPartsFlatEnd") { ret_bool(true); return true; }
        if (f == "GetPartsFlashCurrentFrameNumber" || f == "GetPartsFlashEndFrame" || f == "GetPartsFlatCurrentFrameNumber" || f == "GetPartsFlatEndFrame") { ret_int(0); return true; }
        if (f == "BackPartsFlashBeginFrame" || f == "StepPartsFlashFinalFrame" || f == "BackPartsFlatBeginFrame" || f == "StepPartsFlatFinalFrame") { ret_bool(true); return true; }
        if (f == "ExistsFlatFile") { ret_bool(false); return true; }
        if (f == "GetPartsTextCountReturn") { ret_bool(false); return true; }
        if (f == "GetPartsCGNumber") { ret_int(0); return true; }
        if (f == "GetPartsCGName") {
            int no = A(0);
            std::string nm = part_exists(no) ? s.parts[no].cg_name : std::string();
            if (hargs.size() >= 2) set_str(hargs[1].raw, nm);
            ret_void();
            return true;
        }
        if (f == "GetPartsCGSurfaceArea") {
            HllPart& p = getp(A(0));
            if (hargs.size() >= 5) { href_i(1) = p.area_x; href_i(2) = p.area_y; href_i(3) = p.area_w; href_i(4) = p.area_h; }
            ret_void();
            return true;
        }
        if (f == "SetPartsCGSurfaceArea") {
            HllPart& p = getp(A(0));
            p.area_x = A(1); p.area_y = A(2); p.area_w = A(3); p.area_h = A(4);
            sync(A(0));
            ret_bool(true);
            return true;
        }
        if (f == "SetPartsCG") {
            int no = A(0);
            std::string raw = S(1);
            HllPart& p = getp(no);
            p.cg_name = raw;
            p.dirty = true;
            if (raw.empty()) { p.img.reset(); sync(no); ret_bool(true); return true; }
            Image im;
            bool ok = load_cg(raw, im);
            if (ok) {
                p.img = std::make_shared<Image>(std::move(im));
                p.build_img = p.img;
            } else {
                if (trace_hll) log_hll("Parts_SetPartsCG: CG not found: " + hutf8(1));
                sync(no);
                ret_bool(false);
                return true;
            }
            sync(no);
            ret_bool(true);
            return true;
        }
        if (f == "SetLoopCG") {
            int no = A(0);
            HllPart& p = getp(no);
            p.loop_base = A(2); p.loop_n = A(3); p.loop_time = A(4);
            std::string raw = S(1);
            Image im;
            bool ok = false;
            if (!raw.empty()) {
                ok = load_cg(raw + std::to_string(A(2)), im);
                if (!ok) ok = load_cg(raw, im);
            }
            if (ok) { p.img = std::make_shared<Image>(std::move(im)); p.cg_name = raw; p.dirty = true; }
            sync(no);
            ret_bool(ok);
            return true;
        }
        if (f == "SetText") {
            HllPart& p = getp(A(0));
            p.text = hutf8(1);
            p.dirty = true;
            sync(A(0));
            ret_bool(true);
            return true;
        }
        if (f == "AddPartsText") {
            HllPart& p = getp(A(0));
            p.text += hutf8(1);
            p.dirty = true;
            sync(A(0));
            ret_bool(true);
            return true;
        }
        if (f == "DeletePartsTopTextLine") {
            HllPart& p = getp(A(0));
            size_t nl = p.text.find('\n');
            p.text = nl == std::string::npos ? std::string() : p.text.substr(nl + 1);
            p.dirty = true;
            sync(A(0));
            ret_bool(true);
            return true;
        }
        if (f == "SetFont") {
            HllPart& p = getp(A(0));
            p.font_type = A(1); p.font_size = A(2);
            p.font_r = A(3); p.font_g = A(4); p.font_b = A(5);
            p.bold = (int)(F(6) * 10.0f);
            p.edge_r = A(7); p.edge_g = A(8); p.edge_b = A(9);
            p.edge_w = std::clamp((int)std::lround(F(10)), 0, 8);
            p.dirty = true;
            sync(A(0));
            ret_bool(true);
            return true;
        }
        if (f == "SetPartsFontType") { HllPart& p = getp(A(0)); p.font_type = A(1); p.dirty = true; sync(A(0)); ret_bool(true); return true; }
        if (f == "SetPartsFontSize") { HllPart& p = getp(A(0)); int sz = A(1); if (sz > 0 && sz < 300) p.font_size = sz; p.dirty = true; sync(A(0)); ret_bool(true); return true; }
        if (f == "SetPartsFontColor") { HllPart& p = getp(A(0)); p.font_r = A(1); p.font_g = A(2); p.font_b = A(3); p.dirty = true; sync(A(0)); ret_bool(true); return true; }
        if (f == "SetPartsFontBoldWeight") { HllPart& p = getp(A(0)); p.bold = (int)(F(1) * 10.0f); p.dirty = true; sync(A(0)); ret_bool(true); return true; }
        if (f == "SetPartsFontEdgeColor") { HllPart& p = getp(A(0)); p.edge_r = A(1); p.edge_g = A(2); p.edge_b = A(3); p.dirty = true; sync(A(0)); ret_bool(true); return true; }
        if (f == "SetPartsFontEdgeWeight") { HllPart& p = getp(A(0)); p.edge_w = std::clamp((int)std::lround(F(1)), 0, 8); p.dirty = true; sync(A(0)); ret_bool(true); return true; }
        if (f == "SetTextCharSpace") { HllPart& p = getp(A(0)); p.char_space = A(1); p.dirty = true; sync(A(0)); ret_bool(true); return true; }
        if (f == "SetTextLineSpace") { HllPart& p = getp(A(0)); p.line_space = A(1); ret_bool(true); return true; }
        if (f == "SetNumeralNumber") { HllPart& p = getp(A(0)); p.number = A(1); ret_bool(true); return true; }
        if (f == "SetNumeralShowComma" || f == "SetNumeralSpace" || f == "SetNumeralLength" ||
            f == "SetHGaugeRate" || f == "SetVGaugeRate" || f == "SetNumeralLinkedCGNumberWidthWidthList") {
            ret_bool(true);
            return true;
        }
        // --- parts construction process (op-list model, built incrementally) ---
        // Reference behaviour (xsystem4 parts/construction.c): each Add* appends a
        // draw command; Build applies the commands queued since the previous Build
        // to the part's build texture. Text/CG use the same argument layout as the
        // real PartsEngine exports (text is arg #3, not #2).
        if (f == "ClearPartsConstructionProcess") {
            HllPart& p = getp(A(0));
            p.cp_ops.clear(); p.cp_built = 0; p.build_img.reset();
            ret_bool(true);
            return true;
        }
        auto cp_push = [&](int no, const HllCpOp& op) { HllPart& p = getp(no); p.cp_ops.push_back(op); };
        if (f == "AddCreateToPartsConstructionProcess" || f == "AddCreatePixelOnlyToPartsConstructionProcess") {
            HllCpOp op; op.kind = HllCpOp::CREATE; op.w = A(1); op.h = A(2);
            if (f == "AddCreatePixelOnlyToPartsConstructionProcess") op.char_space = 1;  // pixel-only flag
            cp_push(A(0), op);
            ret_bool(true);
            return true;
        }
        if (f == "AddCreateCGToProcess") {
            Image im;
            bool ok = load_cg(S(1), im);
            if (ok) { HllCpOp op; op.kind = HllCpOp::CREATE_CG; op.str = S(1); cp_push(A(0), op); }
            ret_bool(ok);
            return true;
        }
        if (f == "AddFillToPartsConstructionProcess" || f == "AddFillAlphaColorToPartsConstructionProcess" ||
            f == "AddFillWithAlphaToPartsConstructionProcess" || f == "AddDrawRectToPartsConstructionProcess" ||
            f == "AddFillAMapToPartsConstructionProcess") {
            HllCpOp op;
            op.x = A(1); op.y = A(2); op.w = A(3); op.h = A(4);
            op.r = A(5); op.g = A(6); op.b = A(7); op.a = 255;
            if (f == "AddFillToPartsConstructionProcess") op.kind = HllCpOp::FILL;
            else if (f == "AddFillAlphaColorToPartsConstructionProcess") { op.kind = HllCpOp::FILL_ALPHA; op.a = A(8); }
            else if (f == "AddFillWithAlphaToPartsConstructionProcess") { op.kind = HllCpOp::FILL_WITH_ALPHA; op.a = A(8); }
            else if (f == "AddFillAMapToPartsConstructionProcess") { op.kind = HllCpOp::FILL_AMAP; op.r = op.g = op.b = 0; op.a = A(5); op.w = A(3); op.h = A(4); }
            else op.kind = HllCpOp::DRAW_RECT;
            cp_push(A(0), op);
            ret_bool(true);
            return true;
        }
        if (f == "AddFillGradationHorizonToPartsConstructionProcess") {
            // Not in the op model; keep the eager behaviour (fills canvas on the fly).
            HllPart& p = getp(A(0));
            if (!p.build_img) {
                p.build_img = std::make_shared<Image>();
                p.build_img->width = std::max(1, A(1) + A(3));
                p.build_img->height = std::max(1, A(2) + A(4));
                p.build_img->has_alpha = false;
                p.build_img->bgra.assign((size_t)p.build_img->width * p.build_img->height * 4, 0);
            }
            Image& im = *p.build_img;
            int x = A(1), y = A(2), w = A(3), hh = A(4);
            for (int yy = 0; yy < hh; yy++) {
                float t = hh > 1 ? (float)yy / (float)(hh - 1) : 0.0f;
                int r = (int)(A(5) + (A(8) - A(5)) * t), gg = (int)(A(6) + (A(9) - A(6)) * t), b = (int)(A(7) + (A(10) - A(7)) * t);
                for (int xx = 0; xx < w; xx++) blend_px(im, x + xx, y + yy, (uint8_t)std::clamp(b, 0, 255), (uint8_t)std::clamp(gg, 0, 255), (uint8_t)std::clamp(r, 0, 255), 255);
            }
            p.img = p.build_img; p.dirty = true; sync(A(0));
            ret_bool(true);
            return true;
        }
        if (f == "AddDrawCutCGToPartsConstructionProcess" || f == "AddCopyCutCGToPartsConstructionProcess") {
            Image srcim;
            bool ok = load_cg(S(1), srcim);
            if (ok) {
                HllCpOp op;
                op.kind = f == "AddDrawCutCGToPartsConstructionProcess" ? HllCpOp::DRAW_CUT_CG : HllCpOp::COPY_CUT_CG;
                op.str = S(1);
                op.dx = A(2); op.dy = A(3); op.dw = A(4); op.dh = A(5); op.sx = A(6); op.sy = A(7); op.sw = A(8); op.sh = A(9);
                cp_push(A(0), op);
            }
            ret_bool(ok);
            return true;
        }
        if (f == "AddGrayFilterToPartsConstructionProcess" || f == "AddAddFilterToPartsConstructionProcess" ||
            f == "AddMulFilterToPartsConstructionProcess") {
            ret_bool(true);
            return true;
        }
        if (f == "AddDrawLineToPartsConstructionProcess") {
            HllCpOp op; op.kind = HllCpOp::DRAW_LINE;
            op.x = A(1); op.y = A(2); op.x2 = A(3); op.y2 = A(4);
            op.r = A(5); op.g = A(6); op.b = A(7); op.a = std::clamp(A(8), 0, 255);
            cp_push(A(0), op);
            ret_bool(true);
            return true;
        }
        if (f == "AddDrawTextToPartsConstructionProcess" || f == "AddCopyTextToPartsConstructionProcess") {
            // (parts_no, x, y, text, type, size, r, g, b, bold_weight, edge_r, edge_g, edge_b, edge_weight, char_space, line_space, state)
            HllCpOp op;
            op.kind = f == "AddDrawTextToPartsConstructionProcess" ? HllCpOp::DRAW_TEXT : HllCpOp::COPY_TEXT;
            op.x = A(1); op.y = A(2);
            op.str = hutf8(3);
            op.font_type = A(4); op.font_size = std::clamp(A(5), 1, 300);
            op.r = A(6); op.g = A(7); op.b = A(8);
            op.bold = (int)std::lround(F(9) * 10.0f);
            op.er = A(10); op.eg = A(11); op.eb = A(12);
            op.edge_w = std::clamp((int)std::lround(F(13)), 0, 8);
            op.char_space = A(14); op.line_space = A(15);
            cp_push(A(0), op);
            ret_bool(true);
            return true;
        }
        if (f == "AddPartsConstructionProcess") {
            // Batch form used by Rance10 (System4.3): the whole construction script is
            // queued at once as three typed arrays (int/float/string). The record is the
            // CASConstructionProcess command buffer filled by its Set* methods (decoded
            // from CASConstructionProcess@SetCreate/SetFill/SetDrawText/SetCutCG* in
            // Rance10.ain):
            //  ints[0]=cmd type: 0 create, 1 create-pixel-only, 2 create-CG, 3 fill,
            //    4 fill-alpha-color, 5 fill-amap, 6 fill-with-alpha, 7 draw-text(, 8 copy-text,
            //    9 gradation, 10 draw-rect, 11/12 cut-CG blend/copy, 13/14 cut-CG scale
            //    blend/copy, 15 gray, 16/17 add/mul filter, 18 draw-line, 19-22 cut-CG
            //    alpha variants, 23/24 alpha text, 25/26 gradation maps, 27/28 blur,
            //    29 CG blend
            //  ints[1]=interp  [2..5]=src x,y,w,h  [6]=x/dx [7]=y/dy [8]=x2 [9]=y2
            //  ints[10]=w/dw [11]=h/dh [12]=r [13]=g [14]=b [15]=a
            //  ints[16..18]=grad bottom rgb [19]=bottom/right alpha
            //  ints[20]=char_space [21]=line_space [22]=font type [23]=font size
            //  ints[24..26]=text r,g,b [27..29]=edge r,g,b [31]=blur
            //  floats[0]=bold weight [1]=edge weight ; strings[0]=text [1]=cg name
            int no = A(0);
            Page* ai = hpage(1);
            Page* af = hpage(2);
            Page* as = hpage(3);
            if (!ai) { ret_void(); return true; }
            auto I = [&](int k) -> int32_t { return (ai && k < (int)ai->v.size()) ? ai->v[k] : 0; };
            auto Fl = [&](int k) -> float { return (af && k < (int)af->v.size()) ? bits_to_float(af->v[k]) : 0.0f; };
            auto St = [&](int k) -> std::string { return (as && k < (int)as->v.size()) ? decode_native(str(as->v[k])) : std::string(); };
            int type = I(0);
            HllCpOp op;
            op.x = I(6); op.y = I(7); op.w = I(10); op.h = I(11);
            op.dx = I(6); op.dy = I(7); op.dw = I(10); op.dh = I(11);
            op.x2 = I(8); op.y2 = I(9);
            op.sx = I(2); op.sy = I(3); op.sw = I(4); op.sh = I(5);
            op.r = I(12); op.g = I(13); op.b = I(14); op.a = I(15);
            op.char_space = I(20); op.line_space = I(21);
            op.font_type = I(22); op.font_size = I(23) > 0 ? I(23) : 24;
            op.er = I(27); op.eg = I(28); op.eb = I(29);
            op.bold = (int)std::lround(Fl(0) * 10.0f);
            op.edge_w = std::clamp((int)std::lround(Fl(1)), 0, 8);
            bool pushed = true;
            switch (type) {
            case 0: case 1: op.kind = HllCpOp::CREATE; op.char_space = (type == 1) ? 1 : 0; op.w = I(10); op.h = I(11); break;
            case 2: op.kind = HllCpOp::CREATE_CG; op.str = St(1); { Image im; pushed = load_cg(op.str, im); } break;
            case 3: op.kind = HllCpOp::FILL; break;
            case 4: op.kind = HllCpOp::FILL_ALPHA; break;
            case 5: op.kind = HllCpOp::FILL_AMAP; op.a = I(15); break;
            case 6: op.kind = HllCpOp::FILL_WITH_ALPHA; break;
            case 7: case 8: case 23: case 24:
                op.kind = (type == 8 || type == 24) ? HllCpOp::COPY_TEXT : HllCpOp::DRAW_TEXT;
                op.str = St(0);
                op.r = I(24); op.g = I(25); op.b = I(26);
                break;
            case 10: op.kind = HllCpOp::DRAW_RECT; break;
            case 11: case 12: case 19: case 21:
                // non-scaled CutCG variants: SrcWidth/Height are stored as DestWidth/Height
                op.kind = (type == 12 || type == 21) ? HllCpOp::COPY_CUT_CG : HllCpOp::DRAW_CUT_CG;
                op.str = St(1);
                op.sx = I(2); op.sy = I(3);
                op.sw = I(4) > 0 ? I(4) : I(10);
                op.sh = I(5) > 0 ? I(5) : I(11);
                op.dx = I(6); op.dy = I(7); op.dw = I(10); op.dh = I(11);
                { Image im; pushed = load_cg(op.str, im); }
                break;
            case 13: case 14: case 20: case 22:
                op.kind = (type == 14 || type == 22) ? HllCpOp::COPY_CUT_CG : HllCpOp::DRAW_CUT_CG;
                op.str = St(1);
                op.sx = I(2); op.sy = I(3); op.sw = I(4); op.sh = I(5);
                op.dx = I(6); op.dy = I(7); op.dw = I(10); op.dh = I(11);
                { Image im; pushed = load_cg(op.str, im); }
                break;
            case 29: {  // CG blend: draw the whole CG at (DestX, DestY)
                op.kind = HllCpOp::DRAW_CUT_CG; op.str = St(1); op.dx = I(6); op.dy = I(7);
                Image im;
                if (load_cg(op.str, im)) { op.sx = 0; op.sy = 0; op.sw = im.width; op.sh = im.height; op.dw = im.width; op.dh = im.height; }
                else pushed = false;
                break;
            }
            case 18: op.kind = HllCpOp::DRAW_LINE; op.a = std::clamp(I(15), 0, 255); break;
            case 15: case 16: case 17: case 27: case 28:
                pushed = true; break;  // gray / add / mul filter, blur: not modelled (no-op)
            case 9: case 25: case 26:
            default: pushed = false; break;  // gradations / unknown: keep queue aligned (ignored)
            }
            if (pushed) cp_push(no, op);
            if (std::getenv("VG_SYS4_CPDBG"))
                std::fprintf(stderr, "[AddPartsConstructionProcess] no=%d type=%d pushed=%d n=%zu\n", no, type, (int)pushed, getp(no).cp_ops.size());
            ret_void();
            return true;
        }
        if (f == "BuildPartsConstructionProcess") {
            int no = A(0);
            HllPart& p = getp(no);
            bool ok = true;
            auto ensure_img = [&]() -> Image* { return p.build_img ? p.build_img.get() : nullptr; };
            while (p.cp_built < p.cp_ops.size()) {
                const HllCpOp& op = p.cp_ops[p.cp_built];
                bool step_ok = true;
                switch (op.kind) {
                case HllCpOp::CREATE: {
                    int w = std::max(1, op.w), h = std::max(1, op.h);
                    p.build_img = std::make_shared<Image>();
                    p.build_img->width = w; p.build_img->height = h;
                    p.build_img->has_alpha = op.char_space == 0;  // pixel-only variant is opaque RGB
                    p.build_img->bgra.assign((size_t)w * h * 4, 0);
                    for (int i = 0; i < w * h; i++) p.build_img->bgra[(size_t)i * 4 + 3] = 255;  // opaque black canvas
                    break;
                }
                case HllCpOp::CREATE_CG: {
                    Image im;
                    if (!load_cg(op.str, im)) { step_ok = false; break; }
                    p.build_img = std::make_shared<Image>(std::move(im));
                    break;
                }
                case HllCpOp::FILL:
                case HllCpOp::FILL_ALPHA:
                case HllCpOp::FILL_AMAP:
                case HllCpOp::FILL_WITH_ALPHA:
                case HllCpOp::DRAW_RECT: {
                    Image* im = ensure_img();
                    if (!im) { step_ok = false; break; }
                    if (op.w == 0 || op.h == 0) break;
                    int x0 = std::max(0, op.x), y0 = std::max(0, op.y);
                    int x1 = std::min(im->width, op.x + op.w), y1 = std::min(im->height, op.y + op.h);
                    if (op.kind == HllCpOp::DRAW_RECT) {
                        int x2 = op.x + op.w - 1, y2 = op.y + op.h - 1;
                        uint8_t rr = (uint8_t)std::clamp(op.r, 0, 255), gg = (uint8_t)std::clamp(op.g, 0, 255), bb = (uint8_t)std::clamp(op.b, 0, 255);
                        auto hline = [&](int xa, int xb, int yy) { for (int xx = std::min(xa, xb); xx <= std::max(xa, xb); xx++) if (xx >= 0 && yy >= 0 && xx < im->width && yy < im->height) blend_px(*im, xx, yy, bb, gg, rr, 255); };
                        auto vline = [&](int xx, int ya, int yb) { for (int yy = std::min(ya, yb); yy <= std::max(ya, yb); yy++) if (xx >= 0 && yy >= 0 && xx < im->width && yy < im->height) blend_px(*im, xx, yy, bb, gg, rr, 255); };
                        hline(op.x, x2, op.y); hline(op.x, x2, y2); vline(op.x, op.y, y2); vline(x2, op.y, y2);
                        break;
                    }
                    for (int yy = y0; yy < y1; yy++)
                        for (int xx = x0; xx < x1; xx++) {
                            uint8_t* d = &im->bgra[((size_t)yy * im->width + xx) * 4];
                            uint8_t rr = (uint8_t)std::clamp(op.r, 0, 255), gg = (uint8_t)std::clamp(op.g, 0, 255), bb = (uint8_t)std::clamp(op.b, 0, 255), aa = (uint8_t)std::clamp(op.a, 0, 255);
                            if (op.kind == HllCpOp::FILL) { d[0] = bb; d[1] = gg; d[2] = rr; d[3] = 255; }
                            else if (op.kind == HllCpOp::FILL_ALPHA) { d[0] = bb; d[1] = gg; d[2] = rr; d[3] = aa; }
                            else if (op.kind == HllCpOp::FILL_AMAP) { d[3] = aa; }
                            else blend_px(*im, xx, yy, bb, gg, rr, aa);
                        }
                    break;
                }
                case HllCpOp::DRAW_LINE: {
                    Image* im = ensure_img();
                    if (!im) { step_ok = false; break; }
                    int steps = std::max(std::abs(op.x2 - op.x), std::abs(op.y2 - op.y));
                    for (int k = 0; k <= steps; k++) {
                        int x = steps ? op.x + (op.x2 - op.x) * k / steps : op.x, y = steps ? op.y + (op.y2 - op.y) * k / steps : op.y;
                        if (x < 0 || y < 0 || x >= im->width || y >= im->height) continue;
                        blend_px(*im, x, y, (uint8_t)std::clamp(op.b, 0, 255), (uint8_t)std::clamp(op.g, 0, 255), (uint8_t)std::clamp(op.r, 0, 255), op.a);
                    }
                    break;
                }
                case HllCpOp::DRAW_CUT_CG:
                case HllCpOp::COPY_CUT_CG: {
                    Image* im = ensure_img();
                    if (!im) { step_ok = false; break; }
                    if (op.sw <= 0 || op.sh <= 0) break;
                    Image srcim;
                    if (!load_cg(op.str, srcim)) { step_ok = false; break; }
                    blit_img(*im, srcim, op.dx, op.dy, op.sx, op.sy, op.dw, op.dh, op.sw, op.sh);
                    break;
                }
                case HllCpOp::DRAW_TEXT:
                case HllCpOp::COPY_TEXT: {
                    Image* im = ensure_img();
                    if (!im) { step_ok = false; break; }
                    int size = std::clamp(op.font_size, 1, 300);
                    int px = op.x, py = op.y;
                    int line_h = size + op.line_space;
                    auto cps = utf8_codepoints(op.str);
                    // COPY_TEXT first clears each line's box to alpha 0 (reference: gfx_fill_with_alpha(..., edge_rgb, 0))
                    if (op.kind == HllCpOp::COPY_TEXT) {
                        int maxw = 0;
                        for (uint32_t cp : cps) { if (cp == '\n') continue; maxw += (cp < 0x80 ? size / 2 : size) + op.char_space; }
                        int lines = 1; for (uint32_t cp : cps) if (cp == '\n') lines++;
                        int bx0 = std::max(0, op.x), by0 = std::max(0, op.y);
                        int bx1 = std::min(im->width, op.x + maxw + 4), by1 = std::min(im->height, op.y + (lines - 1) * line_h + size + 4);
                        for (int yy = by0; yy < by1; yy++)
                            for (int xx = bx0; xx < bx1; xx++) im->bgra[((size_t)yy * im->width + xx) * 4 + 3] = 0;
                    }
                    for (uint32_t cp : cps) {
                        if (cp == '\n') { px = op.x; py += line_h; continue; }
                        if (cp == '\r') continue;
                        int adv = (cp < 0x80) ? size / 2 : size;
                        if (cp == ' ' || cp == 0x3000) { px += adv + op.char_space; continue; }
                        SoftGlyph gl;
                        bool gok = glyph && glyph(cp, size, gl) && gl.width > 0 && gl.height > 0;
                        if (gok) {
                            int gx = px - 2, gy = py - 2;  // glyph bitmaps carry 2px padding
                            if (op.edge_w > 0) {
                                for (int oy = -op.edge_w; oy <= op.edge_w; oy++)
                                    for (int ox = -op.edge_w; ox <= op.edge_w; ox++) {
                                        if (!ox && !oy) continue;
                                        if (ox * ox + oy * oy > op.edge_w * op.edge_w + 1) continue;
                                        for (int yy = 0; yy < gl.height; yy++)
                                            for (int xx = 0; xx < gl.width; xx++) {
                                                uint8_t cov = gl.alpha[(size_t)yy * gl.width + xx];
                                                if (cov) blend_px(*im, gx + xx + ox, gy + yy + oy, (uint8_t)std::clamp(op.eb, 0, 255), (uint8_t)std::clamp(op.eg, 0, 255), (uint8_t)std::clamp(op.er, 0, 255), cov);
                                            }
                                    }
                            }
                            for (int yy = 0; yy < gl.height; yy++)
                                for (int xx = 0; xx < gl.width; xx++) {
                                    uint8_t cov = gl.alpha[(size_t)yy * gl.width + xx];
                                    if (cov) blend_px(*im, gx + xx, gy + yy, (uint8_t)std::clamp(op.b, 0, 255), (uint8_t)std::clamp(op.g, 0, 255), (uint8_t)std::clamp(op.r, 0, 255), cov);
                                }
                        }
                        px += adv + op.char_space;
                    }
                    break;
                }
                }
                if (!step_ok) { p.cp_built = 0; ok = false; break; }
                p.cp_built++;
            }
            if (ok && p.build_img) { p.img = p.build_img; p.dirty = true; }
            sync(no);
            ret_bool(ok && p.img != nullptr);
            return true;
        }
        if (f == "SetPartsConstructionSurfaceArea") {
            HllPart& p = getp(A(0));
            p.cp_area_x = A(1); p.cp_area_y = A(2); p.cp_area_w = A(3); p.cp_area_h = A(4);
            sync(A(0));
            ret_bool(true);
            return true;
        }
        if (f == "CreateParts3DLayerPluginID" || f == "GetParts3DLayerPluginID" || f == "ReleaseParts3DLayerPluginID") {
            ret_bool(false);
            return true;
        }
        if (f.rfind("AddMotion", 0) == 0 || f.rfind("AddWholeMotion", 0) == 0) {
            ret_void();
            return true;
        }
        return false;
    }

    if (lib == "AFAFactory") {
        if (fn == "IsExistArchive") { ret_bool(ars.find_archive(hutf8(0)) != nullptr); return true; }
        if (fn == "LoadArchive") {
            // type 2 = CG, type 3 = Flat; archives are already scanned
            const Archive* a = ars.find_archive(hutf8(1));
            ret_bool(a != nullptr);
            return true;
        }
        if (fn == "GetCountOfData") {
            ret_int((int32_t)ars.archives.size());
            return true;
        }
        if (fn == "SearchTitle" || fn == "PrefixSearchTitle" || fn == "SuffixSearchTitle") { ret_int(-1); return true; }
        if (fn == "GetTitleByIndex") {
            if (hargs.size() > 1) set_str(hargs[1].raw, "");
            ret_void();
            return true;
        }
        return false;
    }
    if (lib == "CGManager") {
        if (fn == "Init") { ret_bool(true); return true; }
        if (fn == "LoadArchive") { ret_bool(ars.find_archive(hutf8(0)) != nullptr); return true; }
        if (fn == "IsExist") { ret_bool(ars.file_exists(hutf8(0))); return true; }
        if (fn == "GetInfo") {
            std::vector<uint8_t> d;
            Image im;
            bool ok = ars.read_file(hutf8(0), d) && decode_sys4_image(d, im);
            if (hargs.size() >= 6) {
                href_i(1) = ok ? im.width : 0;
                href_i(2) = ok ? im.height : 0;
                href_i(3) = 24;
                href_i(4) = ok ? 1 : 0;
                href_i(5) = ok && im.has_alpha ? 1 : 0;
            }
            ret_void();
            return true;
        }
        return false;
    }

    // ---------------- OutputLog / MsgSkip / PassRegister / CommonSystemData / misc ----------------
    if (lib == "OutputLog") {
        if (fn == "Create") { ret_int(1); return true; }
        if (fn == "Output" || fn == "EnableAutoSave" || fn == "DisableAutoSave" || fn == "Clear" || fn == "Save") { ret_int(1); return true; }
        return false;
    }
    if (lib == "MsgLogManager") {
        // Message-log bookkeeping (Rance6/Rance7): no persistent log needed.
        if (fn == "AddInt" || fn == "AddString" || fn == "SetLineMax") { ret_void(); return true; }
        if (fn == "GetString") { if (hargs.size() > 1) set_str(hargs[1].raw, ""); ret_void(); return true; }
        if (fn == "Numof" || fn == "GetType" || fn == "GetInt" || fn == "Save" || fn == "Load" || fn == "GetInterface") { ret_int(0); return true; }
        return false;
    }
    if (lib == "DrawPluginManager") {
        if (fn == "Load") { ret_bool(true); return true; }
        if (fn == "IsLoad") { ret_bool(true); return true; }
        return false;
    }
    if (lib == "MsgSkip") { ret_int(0); return true; }
    if (lib == "PassRegister") {
        if (fn == "ExistNumber" || fn == "ExistText") { ret_bool(false); return true; }
        if (fn == "RegistNumber" || fn == "RegistText") { ret_bool(true); return true; }
        ret_bool(true);
        return true;
    }
    if (lib == "CommonSystemData") {
        if (fn.rfind("Get", 0) == 0 && hargs.size() >= 1) {
            if (fn == "GetDataInt") { href_i(1) = 0; ret_bool(true); return true; }
            if (fn == "GetDataFloat") { href_setf(1, 0.0f); ret_bool(true); return true; }
            if (fn == "GetDataString") { if (hargs.size() > 2) set_str(hargs[2].raw, ""); ret_bool(true); return true; }
            if (fn == "GetDataBool") { href_i(1) = 0; ret_bool(true); return true; }
        }
        if (fn.rfind("Set", 0) == 0 || fn == "LoadAtStartup") { ret_bool(true); return true; }
        return false;
    }
    if (lib == "MarmotModelEngine" || lib == "DrawPluginManager" || lib == "InstallInfo") {
        if (fn == "IsInstalledGame") { ret_bool(true); return true; }
        if (lib == "MarmotModelEngine" && fn == "Update") { ret_bool(true); return true; }
        return false;
    }
    if (lib == "SealEngine") {
        if (fn == "SetMagSpeed") { ret_void(); return true; }
        return false;
    }
    if (lib == "MonsterInfo") {
        if (fn == "Load" || fn == "Exist") { ret_bool(false); return true; }
        return false;
    }
    if (lib == "AliceLogo" || lib == "AliceLogo2" || lib == "AliceLogo3" || lib == "AliceLogo4" || lib == "AliceLogo5") {
        if (fn == "Run") { glk.unlock(); wait_frames(30); ret_int(1); return true; }
        if (fn == "Init" || fn == "SetWaveNum") { ret_int(1); return true; }
        return false;
    }
    if (lib == "Confirm" || lib == "Confirm2" || lib == "Confirm3") {
        // Copy-protection / key-file checks: report "present and valid".
        if (fn == "CheckProtectFile" || fn == "ExistKeyFile" || fn == "CreateKeyFile" || fn == "Init") { ret_int(1); return true; }
        if (fn == "GetDrive") { ret_int(0); return true; }
        ret_int(1);
        return true;
    }
    if (lib == "KiwiSoundEngine" || lib == "MusicSystem" || lib == "Sound2ex") {
        if (fn == "Music_IsPlay" || fn == "Music_IsFade" || fn == "Music_IsPause" || fn == "Sound_IsPlay" || fn == "Sound_IsFade")
            { ret_int(0); return true; }
        if (fn == "Music_IsExist" || fn == "Sound_IsExist") { ret_int(1); return true; }
        if (fn == "GetFreeID" || fn == "GetFreeSeID" || fn == "Sound_GetUnuseChannel" || fn == "GetFreeNum") { ret_int(0); return true; }
        if (fn == "GetMixerNumof") { ret_int(8); return true; }
        ret_int(1);
        return true;
    }
    if (lib == "InputString") { return false; }
    // ---------------- MainEXFile (.ex data table reader) ----------------
    if (lib == "MainEXFile") {
        ExFile* ex = exfile.get();
        // ---- AIN v11+ (System4.2+ / Rance10) MainEXFile API ----
        // Value getters take (Name, Default..., ID) and return the value directly;
        // ID 0 is the main .ex, IDs >= 1 are added with AddEXReader.
        if (ain.version >= 11) {
            auto A12 = [&](int i) -> int { return i < (int)hargs.size() ? hint(i) : 0; };
            auto F12 = [&](int i) -> float { return i < (int)hargs.size() ? hfloat(i) : 0.0f; };
            auto S12 = [&](int i) -> std::string { return i < (int)hargs.size() ? hraw(i) : std::string(); };
            auto last_id = [&]() -> int { return hargs.empty() ? 0 : hint((int)hargs.size() - 1); };
            auto pick_ex = [&](int id) -> ExFile* {
                if (id <= 0) return exfile.get();
                if (id - 1 < (int)ex_extra.size()) return ex_extra[(size_t)id - 1].get();
                return nullptr;
            };
            auto find_val = [&](int nameidx) -> ExVal* {
                ExFile* e = pick_ex(last_id());
                return e ? e->get(S12(nameidx)) : nullptr;
            };
            auto table_of = [&](ExVal* v) -> ExTable* { return v && v->type == 4 ? v->table.get() : nullptr; };
            auto list_of = [&](ExVal* v) -> ExList* { return v && v->type == 5 ? v->list.get() : nullptr; };
            auto tree_of = [&](ExVal* v) -> ExTree* { return v && v->type == 6 ? v->tree.get() : nullptr; };
            auto ret_str_utf8 = [&](const std::string& raw) { hret_type = T_STRING; hret_str = ex_str_utf8(raw); hret_set = true; };
            if (fn == "AddEXReader") {
                std::string name = S12(0);
                std::vector<uint8_t> raw;
                bool ok = read_file_utf8(root_dir + "/" + name, raw) || read_file_utf8(name, raw);
                if (!ok) ok = ars.read_file(name, raw);
                std::shared_ptr<ExFile> ne = ok ? sys4_ex_parse_bytes(raw) : nullptr;
                if (!ne) { ret_int(0); return true; }
                ex_extra.push_back(ne);
                ret_int((int)ex_extra.size());
                return true;
            }
            if (fn == "EraseEXReader") {
                int id = A12(0);
                if (id >= 1 && id <= (int)ex_extra.size()) ex_extra[(size_t)id - 1].reset();
                ret_void();
                return true;
            }
            if (fn == "AddEX" || fn == "AddEXText") {
                std::string name = S12(0);
                std::vector<uint8_t> raw;
                bool ok = read_file_utf8(root_dir + "/" + name, raw) || read_file_utf8(name, raw);
                if (!ok) ok = ars.read_file(name, raw);
                std::shared_ptr<ExFile> ne = ok ? sys4_ex_parse_bytes(raw) : nullptr;
                if (!ne) { ret_bool(false); return true; }
                if (!exfile) { exfile = ne; ret_bool(true); return true; }
                int next_id = (int)exfile->handles.size();
                for (auto& b : ne->blocks) {
                    ExBlock nb = b;
                    next_id = ex_assign_ids(nb.val, next_id);
                    exfile->blocks.push_back(std::move(nb));
                }
                exfile->handles.resize((size_t)std::max(next_id, (int)exfile->handles.size()), nullptr);
                for (auto& b : exfile->blocks) ex_map_handles(b.val, exfile->handles);
                ret_bool(true);
                return true;
            }
            if (fn == "Save" || fn == "Load" || fn == "ReloadDebugEXFile") { ret_bool(false); return true; }
            if (fn == "Row") { ExVal* v = find_val(0); ret_int(v && v->type == 4 && v->table ? (int)v->table->rows : 0); return true; }
            if (fn == "Col") {
                ExVal* v = find_val(0);
                int n = 0;
                if (v && v->type == 4 && v->table) n = (int)v->table->cols;
                else if (v && v->type == 5 && v->list) n = (int)v->list->items.size();
                ret_int(n);
                return true;
            }
            if (fn == "Type") { ExVal* v = find_val(0); ret_int(v ? v->type : 0); return true; }
            if (fn == "Exists") { ret_bool(find_val(0) != nullptr); return true; }
            if (fn == "Int") { ExVal* v = find_val(0); ret_int(v && v->type == 1 ? v->i : A12(1)); return true; }
            if (fn == "Float") { ExVal* v = find_val(0); ret_float(v && v->type == 2 ? v->f : F12(1)); return true; }
            if (fn == "String") {
                ExVal* v = find_val(0);
                if (v && v->type == 3) { ret_str_utf8(v->s); return true; }
                hret_type = T_STRING; hret_str = hargs.size() > 1 ? hraw(1) : std::string(); hret_set = true;
                return true;
            }
            if (fn == "GetRowAtIntKey") {
                ExTable* t = table_of(find_val(0));
                ret_int(t ? ex_row_at_int_key(t, A12(1)) : -1);
                return true;
            }
            if (fn == "GetRowAtStringKey") {
                ExTable* t = table_of(find_val(0));
                ret_int(t ? ex_row_at_string_key(t, S12(1)) : -1);
                return true;
            }
            if (fn == "GetColAtFormatName") {
                ExTable* t = table_of(find_val(0));
                ret_int(t ? ex_col_from_name(t, S12(1)) : -1);
                return true;
            }
            if (fn == "AType" || fn == "A2Type" || fn == "AExists" || fn == "A2Exists" ||
                fn == "AInt" || fn == "AFloat" || fn == "AString" ||
                fn == "A2Int" || fn == "A2Float" || fn == "A2String") {
                ExVal* root = find_val(0);
                bool is_list = fn.size() >= 2 && fn[0] == 'A' && fn[1] != '2';
                ExVal* item = nullptr;
                if (is_list) item = ex_list_item(list_of(root), A12(1));
                else item = ex_table_cell(table_of(root), A12(1), A12(2));
                if (fn == "AType") { ret_int(item ? item->type : 0); return true; }
                if (fn == "A2Type") { ret_int(item ? item->type : 0); return true; }
                if (fn == "AExists") { ret_bool(item != nullptr); return true; }
                if (fn == "A2Exists") { ret_bool(item != nullptr); return true; }
                if (fn == "AInt") { ret_int(item && item->type == 1 ? item->i : A12(2)); return true; }
                if (fn == "AFloat") { ret_float(item && item->type == 2 ? item->f : F12(2)); return true; }
                if (fn == "AString") {
                    if (item && item->type == 3) { ret_str_utf8(item->s); return true; }
                    hret_type = T_STRING; hret_str = hargs.size() > 2 ? hraw(2) : std::string(); hret_set = true;
                    return true;
                }
                if (fn == "A2Int") { ret_int(item && item->type == 1 ? item->i : A12(3)); return true; }
                if (fn == "A2Float") { ret_float(item && item->type == 2 ? item->f : F12(3)); return true; }
                if (fn == "A2String") {
                    if (item && item->type == 3) { ret_str_utf8(item->s); return true; }
                    hret_type = T_STRING; hret_str = hargs.size() > 3 ? hraw(3) : std::string(); hret_set = true;
                    return true;
                }
            }
            if (fn == "GetNodeNameCount" || fn == "GetEXNameCount" || fn == "GetNodeName" || fn == "GetEXName" ||
                fn == "GetNodeNameList" || fn == "GetEXNameList") {
                ExFile* e = pick_ex(last_id());
                ExVal* tv = e ? e->get(S12(0)) : nullptr;
                ExTree* tree = tv && tv->type == 6 ? tree_of(tv) : nullptr;
                bool want_leaf = fn == "GetEXNameCount" || fn == "GetEXName" || fn == "GetEXNameList";
                if (!tree || tree->is_leaf) {
                    if (fn == "GetNodeNameList" || fn == "GetEXNameList") { ret_bool(false); return true; }
                    if (fn == "GetNodeNameCount" || fn == "GetEXNameCount") { ret_int(0); return true; }
                    ret_bool(false);
                    return true;
                }
                if (fn == "GetNodeNameCount" || fn == "GetEXNameCount") {
                    int count = 0;
                    for (auto& ch : tree->children) if ((bool)ch->is_leaf == want_leaf) count++;
                    ret_int(count);
                    return true;
                }
                if (fn == "GetNodeName" || fn == "GetEXName") {
                    int index = A12(1);
                    int seen = 0;
                    for (auto& ch : tree->children) {
                        if ((bool)ch->is_leaf != want_leaf) continue;
                        if (seen == index) {
                            if (hargs.size() > 2 && hargs[2].raw > 0) set_str(hargs[2].raw, ex_str_utf8(want_leaf ? ch->leaf_name : ch->name));
                            ret_bool(true);
                            return true;
                        }
                        seen++;
                    }
                    ret_bool(false);
                    return true;
                }
                // GetNodeNameList / GetEXNameList: fill a ref array<string>.
                if (hargs.size() > 1) {
                    int32_t slot = hargs[1].raw;
                    Page* pg = page(slot);
                    if (!pg && vs(slot)) {
                        auto np = std::make_shared<Page>();
                        np->kind = 3;
                        np->a_type = T_STRING;
                        np->struct_type = -1;
                        np->rank = 1;
                        heap[slot].page = np;
                        heap[slot].type = 1;
                        pg = np.get();
                    }
                    if (pg) {
                        pg->kind = 3;
                        pg->a_type = T_STRING;
                        pg->struct_type = -1;
                        pg->rank = 1;
                        pg->v.clear();
                        for (auto& ch : tree->children)
                            if ((bool)ch->is_leaf == want_leaf) pg->v.push_back(new_string_slot(ex_str_utf8(want_leaf ? ch->leaf_name : ch->name)));
                        ret_bool(true);
                        return true;
                    }
                }
                ret_bool(false);
                return true;
            }
            return false;
        }
        auto A = [&](int i) -> int { return i < (int)hargs.size() ? hint(i) : 0; };
        auto H = [&]() -> int {
            if (hargs.empty()) return 0;
            if (hargs[0].type == T_STRING) {
                if (!ex) return 0;
                ExVal* v = ex->get(hraw(0));
                return v ? v->id : 0;
            }
            return hint(0);
        };
        auto V = [&](int h) -> ExVal* { return ex ? ex->by_id(h) : nullptr; };
        auto TAB = [&](int h) -> ExTable* { ExVal* v = V(h); return v && v->type == 4 ? v->table.get() : nullptr; };
        auto LST = [&](int h) -> ExList* { ExVal* v = V(h); return v && v->type == 5 ? v->list.get() : nullptr; };
        if (fn == "ReloadDebugEXFile") { ret_bool(false); return true; }
        if (fn == "Handle") {
            ExVal* v = ex ? ex->get(hraw(0)) : nullptr;
            if (std::getenv("VG_SYS4_EXDBG")) {
                std::string raw = hraw(0);
                std::fprintf(stderr, "[ex Handle found=%d len=%zu hex=", v ? 1 : 0, raw.size());
                for (size_t k = 0; k < raw.size() && k < 48; k++) std::fprintf(stderr, "%02x", (unsigned char)raw[k]);
                std::fprintf(stderr, "]\n");
            }
            ret_int(v ? v->id : 0);
            return true;
        }
        if (fn == "AHandle") { ExVal* v = ex_list_item(LST(H()), A(1)); ret_int(v ? v->id : 0); return true; }
        if (fn == "A2Handle") { ExVal* v = ex_table_cell(TAB(H()), A(1), A(2)); ret_int(v ? v->id : 0); return true; }
        if (fn == "IA2Handle") {
            ExTable* t = TAB(H());
            int row = ex_row_at_int_key(t, A(1)), col = ex_col_from_name(t, hraw(2));
            ExVal* v = ex_table_cell(t, row, col);
            ret_int(v ? v->id : 0);
            return true;
        }
        if (fn == "SA2Handle") {
            ExTable* t = TAB(H());
            int row = ex_row_at_string_key(t, hraw(1)), col = ex_col_from_name(t, hraw(2));
            ExVal* v = ex_table_cell(t, row, col);
            ret_int(v ? v->id : 0);
            return true;
        }
        if (fn == "RA2Handle") {
            ExTable* t = TAB(H());
            int col = ex_col_from_name(t, hraw(2));
            ExVal* v = ex_table_cell(t, A(1), col);
            ret_int(v ? v->id : 0);
            return true;
        }
        if (fn == "Row") {
            ExVal* v = V(H());
            ret_int(v && v->type == 4 && v->table ? (int)v->table->rows : 0);
            return true;
        }
        if (fn == "Col") {
            ExVal* v = V(H());
            int n = 0;
            if (v && v->type == 4 && v->table) n = (int)v->table->cols;
            else if (v && v->type == 5 && v->list) n = (int)v->list->items.size();
            ret_int(n);
            return true;
        }
        if (fn == "Type") { ExVal* v = V(H()); ret_int(v ? v->type : 0); return true; }
        if (fn == "AType") { ExVal* v = ex_list_item(LST(H()), A(1)); ret_int(v ? v->type : 0); return true; }
        if (fn == "A2Type") { ExVal* v = ex_table_cell(TAB(H()), A(1), A(2)); ret_int(v ? v->type : 0); return true; }
        if (fn == "IA2Type") {
            ExTable* t = TAB(H());
            ExVal* v = ex_table_cell(t, ex_row_at_int_key(t, A(1)), ex_col_from_name(t, hraw(2)));
            ret_int(v ? v->type : 0);
            return true;
        }
        if (fn == "SA2Type") {
            ExTable* t = TAB(H());
            ExVal* v = ex_table_cell(t, ex_row_at_string_key(t, hraw(1)), ex_col_from_name(t, hraw(2)));
            ret_int(v ? v->type : 0);
            return true;
        }
        if (fn == "RA2Type") {
            ExTable* t = TAB(H());
            ExVal* v = ex_table_cell(t, A(1), ex_col_from_name(t, hraw(2)));
            ret_int(v ? v->type : 0);
            return true;
        }
        if (fn == "Exists") { ret_bool(V(H()) != nullptr); return true; }
        if (fn == "AExists") { ret_bool(ex_list_item(LST(H()), A(1)) != nullptr); return true; }
        if (fn == "A2Exists") { ret_bool(ex_table_cell(TAB(H()), A(1), A(2)) != nullptr); return true; }
        if (fn == "IA2Exists") {
            ExTable* t = TAB(H());
            int row = ex_row_at_int_key(t, A(1)), col = ex_col_from_name(t, hraw(2));
            ret_bool(row >= 0 && col >= 0);
            return true;
        }
        if (fn == "SA2Exists") {
            ExTable* t = TAB(H());
            int row = ex_row_at_string_key(t, hraw(1)), col = ex_col_from_name(t, hraw(2));
            ret_bool(row >= 0 && col >= 0);
            return true;
        }
        if (fn == "RA2Exists") {
            ExTable* t = TAB(H());
            ret_bool(t && A(1) >= 0 && (uint32_t)A(1) < t->rows && ex_col_from_name(t, hraw(2)) >= 0);
            return true;
        }
        // scalar value getters: arg0 handle/name, arg1 ref (or arg1 index/row, ... last ref)
        auto ref_ok = [&](int refi) -> bool {
            if (refi < 0 || refi >= (int)hargs.size()) return false;
            int rp = hargs[refi].ref_page;
            if (rp < 0 || rp >= (int32_t)heap.size()) return false;
            Page* rpg = page(rp);
            return rpg && hargs[refi].ref_var >= 0 && hargs[refi].ref_var < (int32_t)rpg->v.size();
        };
        auto get_int = [&](ExVal* v, int refi) -> bool {
            if (!v || v->type != 1 || !ref_ok(refi)) return false;
            href_i(refi) = v->i;
            return true;
        };
        auto get_float = [&](ExVal* v, int refi) -> bool {
            if (!v || v->type != 2 || !ref_ok(refi)) return false;
            href_setf(refi, v->f);
            return true;
        };
        auto get_string = [&](ExVal* v, int refi) -> bool {
            if (!v || v->type != 3 || refi < 0 || refi >= (int)hargs.size()) return false;
            set_str(hargs[refi].raw, v->s);
            return true;
        };
        if (fn == "Int") { ret_bool(get_int(V(H()), 1)); return true; }
        if (fn == "Float") { ret_bool(get_float(V(H()), 1)); return true; }
        if (fn == "String") { ret_bool(get_string(V(H()), 1)); return true; }
        if (fn == "AInt") { ret_bool(get_int(ex_list_item(LST(H()), A(1)), 2)); return true; }
        if (fn == "AFloat") { ret_bool(get_float(ex_list_item(LST(H()), A(1)), 2)); return true; }
        if (fn == "AString") { ret_bool(get_string(ex_list_item(LST(H()), A(1)), 2)); return true; }
        if (fn == "A2Int") { ret_bool(get_int(ex_table_cell(TAB(H()), A(1), A(2)), 3)); return true; }
        if (fn == "A2Float") { ret_bool(get_float(ex_table_cell(TAB(H()), A(1), A(2)), 3)); return true; }
        if (fn == "A2String") { ret_bool(get_string(ex_table_cell(TAB(H()), A(1), A(2)), 3)); return true; }
        if (fn == "GetRowAtIntKey") {
            ExTable* t = TAB(H());
            ret_int(t ? ex_row_at_int_key(t, A(1)) : -1);
            return true;
        }
        if (fn == "GetRowAtStringKey") {
            ExTable* t = TAB(H());
            ret_int(t ? ex_row_at_string_key(t, hraw(1)) : -1);
            return true;
        }
        if (fn == "IA2Int" || fn == "IA2Float" || fn == "IA2String") {
            ExTable* t = TAB(H());
            ExVal* v = ex_table_cell(t, ex_row_at_int_key(t, A(1)), ex_col_from_name(t, hraw(2)));
            bool ok = fn == "IA2Int" ? get_int(v, 3) : (fn == "IA2Float" ? get_float(v, 3) : get_string(v, 3));
            ret_bool(ok);
            return true;
        }
        if (fn == "SA2Int" || fn == "SA2Float" || fn == "SA2String") {
            ExTable* t = TAB(H());
            ExVal* v = ex_table_cell(t, ex_row_at_string_key(t, hraw(1)), ex_col_from_name(t, hraw(2)));
            bool ok = fn == "SA2Int" ? get_int(v, 3) : (fn == "SA2Float" ? get_float(v, 3) : get_string(v, 3));
            ret_bool(ok);
            return true;
        }
        if (fn == "RA2Int" || fn == "RA2Float" || fn == "RA2String") {
            ExTable* t = TAB(H());
            ExVal* v = ex_table_cell(t, A(1), ex_col_from_name(t, hraw(2)));
            bool ok = fn == "RA2Int" ? get_int(v, 3) : (fn == "RA2Float" ? get_float(v, 3) : get_string(v, 3));
            ret_bool(ok);
            return true;
        }
        if (fn == "GetNodeNameCount" || fn == "GetEXNameCount" || fn == "GetNodeName" || fn == "GetEXName") {
            ExVal* tv = ex ? ex->get(hraw(0)) : nullptr;
            ExTree* tree = tv && tv->type == 6 && tv->tree && !tv->tree->is_leaf ? tv->tree.get() : nullptr;
            bool want_leaf = fn == "GetEXNameCount" || fn == "GetEXName";
            if (fn == "GetNodeNameCount" || fn == "GetEXNameCount") {
                int count = 0;
                if (tree) for (auto& ch : tree->children) if ((bool)ch->is_leaf == want_leaf) count++;
                ret_int(count);
                return true;
            }
            int index = A(1);
            if (!tree || index < 0 || hargs.size() < 3) { ret_bool(false); return true; }
            int seen = 0;
            for (auto& ch : tree->children) {
                if ((bool)ch->is_leaf != want_leaf) continue;
                if (seen == index) {
                    set_str(hargs[2].raw, want_leaf ? ch->leaf_name : ch->name);
                    ret_bool(true);
                    return true;
                }
                seen++;
            }
            ret_bool(false);
            return true;
        }
        return false;
    }
    if (lib == "CrayfishLogViewer" || lib == "Sys43VM" || lib == "Clipboard" || lib == "HTTPDownloader") {
        if (lib == "CrayfishLogViewer") {
            if (fn == "SetSaveFolderName" || fn == "SetWindowTitleName" || fn == "OpenViewer" || fn == "AddText" ||
                fn == "ClearText" || fn == "CloseViewer" || fn == "IsOpenedViewer" || fn == "SetMode" || fn == "SetFont" ||
                fn == "SetText") { ret_bool(true); return true; }
            if (fn == "IsExist") { ret_bool(false); return true; }
        }
        if (fn == "IsExist" || fn == "IsOpenedViewer") { ret_bool(false); return true; }
        return false;
    }

    // ---------------- DrawGraph (and simple DrawGraph4 / DrawGraph2 variants) ----------------
    if (lib == "DrawGraph" || lib.rfind("DrawGraph", 0) == 0) {
        auto A = [&](int i) -> int { return i < (int)hargs.size() ? hint(i) : 0; };
        if (fn == "Fill" || fn == "FillScreen") {
            int dst = A(0), x = A(1), y = A(2), w = A(3), h = A(4), r = A(5), g_ = A(6), b = A(7);
            Image* im = dst_image(*this, dst);
            if (im) {
                for (int yy = std::max(0, y); yy < std::min(im->height, y + h); yy++)
                    for (int xx = std::max(0, x); xx < std::min(im->width, x + w); xx++) {
                        uint8_t* p = &im->bgra[((size_t)yy * im->width + xx) * 4];
                        p[0] = (uint8_t)b; p[1] = (uint8_t)g_; p[2] = (uint8_t)r; p[3] = 255;
                    }
            }
            ret_void();
            return true;
        }
        if (fn == "FillAlphaColor" || fn == "FillWithAlpha") {
            int dst = A(0), x = A(1), y = A(2), w = A(3), h = A(4), r = A(5), g_ = A(6), b = A(7);
            int rate = hargs.size() > 8 ? A(8) : (fn == "FillAlphaColor" ? 255 : A(8));
            Image* im = dst_image(*this, dst);
            if (im) {
                for (int yy = std::max(0, y); yy < std::min(im->height, y + h); yy++)
                    for (int xx = std::max(0, x); xx < std::min(im->width, x + w); xx++)
                        blend_px(*im, xx, yy, (uint8_t)b, (uint8_t)g_, (uint8_t)r, rate);
            }
            ret_void();
            return true;
        }
        if (fn == "FillAMap" || fn == "FillAMapOverBorder" || fn == "FillAMapUnderBorder") {
            int dst = A(0), x = A(1), y = A(2), w = A(3), h = A(4), a = A(5);
            Image* im = dst_image(*this, dst);
            if (im) {
                for (int yy = std::max(0, y); yy < std::min(im->height, y + h); yy++)
                    for (int xx = std::max(0, x); xx < std::min(im->width, x + w); xx++)
                        blend_px(*im, xx, yy, 0, 0, 0, a);
            }
            ret_void();
            return true;
        }
        if (fn == "Copy" || fn == "CopyBright" || fn == "CopyAMap" || fn == "CopySprite" || fn == "CopyColorReverse") {
            int dst = A(0), dx = A(1), dy = A(2), src = A(3), sx = A(4), sy = A(5), w = A(6), h = A(7);
            const Image* si = src_image(*this, src);
            if (si) draw_rect(*this, dst, dx, dy, si, sx, sy, w, h, fn == "Copy" ? 0 : 1, fn == "CopyAMap" ? 255 : 255);
            ret_void();
            return true;
        }
        if (fn == "Blend" || fn == "BlendAMap" || fn == "BlendAMapAlpha" || fn == "BlendSrcBright" || fn == "BlendScreen" ||
            fn == "BlendScreenAlpha" || fn == "BlendMultiply" || fn == "BlendAddSatur" || fn == "BlendAMapBright" ||
            fn == "BlendAMapSrcOnly" || fn == "CopyWithAlphaMap" || fn == "CopyWithAlphaMap") {
            int dst = A(0), dx = A(1), dy = A(2), src = A(3), sx = A(4), sy = A(5), w = A(6), h = A(7);
            int alpha = 255;
            if (fn == "Blend") alpha = A(8);
            if (fn == "BlendAMapAlpha" || fn == "BlendScreenAlpha") alpha = A(8);
            if (fn == "BlendAMapBright") alpha = 255;
            const Image* si = src_image(*this, src);
            if (si) draw_rect(*this, dst, dx, dy, si, sx, sy, w, h, 1, alpha);
            ret_void();
            return true;
        }
        if (fn == "CopyStretch" || fn == "CopyStretchBlend" || fn == "CopyStretchInterp" || fn == "CopyStretchBlendAMap" ||
            fn == "CopyStretchAMap" || fn == "CopyReduceAMap") {
            int dst = A(0), dx = A(1), dy = A(2), dw = A(3), dh = A(4), src = A(5), sx = A(6), sy = A(7), sw = A(8), sh = A(9);
            const Image* si = src_image(*this, src);
            Image* di = dst_image(*this, dst);
            int alpha = fn == "CopyStretchBlend" ? A(10) : 255;
            if (si && di && sw > 0 && sh > 0 && dw > 0 && dh > 0) {
                for (int y = 0; y < dh; y++) {
                    for (int x = 0; x < dw; x++) {
                        int fx = sx + x * sw / dw, fy = sy + y * sh / dh;
                        if (fx < 0 || fy < 0 || fx >= si->width || fy >= si->height) continue;
                        const uint8_t* spx = &si->bgra[((size_t)fy * si->width + fx) * 4];
                        int sa = si->has_alpha ? spx[3] : 255;
                        if (fn == "CopyStretchBlend") sa = sa * alpha / 255;
                        blend_px(*di, dx + x, dy + y, spx[0], spx[1], spx[2], sa);
                    }
                }
            }
            ret_void();
            return true;
        }
        if (fn == "CopyReduce") {
            int dst = A(0), dx = A(1), dy = A(2), dw = A(3), dh = A(4), src = A(5), sx = A(6), sy = A(7), sw = A(8), sh = A(9);
            const Image* si = src_image(*this, src);
            Image* di = dst_image(*this, dst);
            if (si && di && sw > 0 && sh > 0 && dw > 0 && dh > 0) {
                for (int y = 0; y < dh; y++)
                    for (int x = 0; x < dw; x++) {
                        int fx = sx + x * sw / dw, fy = sy + y * sh / dh;
                        if (fx < 0 || fy < 0 || fx >= si->width || fy >= si->height) continue;
                        const uint8_t* spx = &si->bgra[((size_t)fy * si->width + fx) * 4];
                        blend_px(*di, dx + x, dy + y, spx[0], spx[1], spx[2], si->has_alpha ? spx[3] : 255);
                    }
            }
            ret_void();
            return true;
        }
        if (fn == "DrawLine") {
            int dst = A(0), x0 = A(1), y0 = A(2), x1 = A(3), y1 = A(4), r = A(5), g_ = A(6), b = A(7);
            Image* di = dst_image(*this, dst);
            if (di) {
                int dx = std::abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
                int dy = -std::abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
                int err = dx + dy;
                for (;;) {
                    if (x0 >= 0 && y0 >= 0 && x0 < di->width && y0 < di->height) {
                        uint8_t* p = &di->bgra[((size_t)y0 * di->width + x0) * 4];
                        p[0] = (uint8_t)b; p[1] = (uint8_t)g_; p[2] = (uint8_t)r; p[3] = 255;
                    }
                    if (x0 == x1 && y0 == y1) break;
                    int e2 = 2 * err;
                    if (e2 >= dy) { err += dy; x0 += sx; }
                    if (e2 <= dx) { err += dx; y0 += sy; }
                }
            }
            ret_void();
            return true;
        }
        if (fn == "GetPixelColor") {
            int surf = A(0), x = A(1), y = A(2);
            const Image* si = src_image(*this, surf);
            if (si && x >= 0 && y >= 0 && x < si->width && y < si->height) {
                const uint8_t* p = &si->bgra[((size_t)y * si->width + x) * 4];
                href_i(3) = p[2]; href_i(4) = p[1]; href_i(5) = p[0];
                ret_bool(true);
            } else ret_bool(false);
            return true;
        }
        if (fn == "GetAlphaColor") {
            int surf = A(0), x = A(1), y = A(2);
            const Image* si = src_image(*this, surf);
            if (si && x >= 0 && y >= 0 && x < si->width && y < si->height) {
                href_i(3) = si->bgra[((size_t)y * si->width + x) * 4 + 3];
                ret_bool(true);
            } else ret_bool(false);
            return true;
        }
        if (fn == "SetFontSize") { s.msg_font_size = hint(0); ret_void(); return true; }
        if (fn == "GetFontSize") { ret_int(s.msg_font_size); return true; }
        if (fn == "SetFontName" || fn == "SetFontWeight" || fn == "SetFontUnderline" || fn == "SetFontStrikeOut" || fn == "SetFontSpace") {
            ret_void();
            return true;
        }
        if (fn == "GetFontName") { ret_string(""); return true; }
        if (fn == "SetFontColor") { ret_void(); return true; }
        if (fn == "GetFontColor") { if (hargs.size() >= 3) { href_i(0) = 255; href_i(1) = 255; href_i(2) = 255; } ret_void(); return true; }
        // CopyUseAMapBorder(dst, dx,dy, src, sx,sy,w,h, threshold): where src alpha
        // >= threshold copy source RGB into dst (destination alpha is preserved).
        // AddDA_DAxSA(dst, ...): dst alpha += src alpha (RGB unchanged, clamped).
        // Text/shadow compositing in Rance8's title uses Border -> RGB fill and
        // AddDA -> alpha union.
        if (fn == "CopyUseAMapBorder") {
            int dst = A(0), dx = A(1), dy = A(2), src = A(3), sx = A(4), sy = A(5), w = A(6), h = A(7);
            int threshold = hargs.size() > 8 ? A(8) : 1;
            Image* di = dst_image(*this, dst);
            const Image* si = src_image(*this, src);
            if (di && si) {
                for (int y = 0; y < h; y++) {
                    int ty = dy + y, fy = sy + y;
                    if (ty < 0 || ty >= di->height || fy < 0 || fy >= si->height) continue;
                    for (int x = 0; x < w; x++) {
                        int tx = dx + x, fx = sx + x;
                        if (tx < 0 || tx >= di->width || fx < 0 || fx >= si->width) continue;
                        const uint8_t* s = &si->bgra[((size_t)fy * si->width + fx) * 4];
                        int sa = si->has_alpha ? s[3] : 255;
                        if (sa < threshold) continue;
                        uint8_t* d = &di->bgra[((size_t)ty * di->width + tx) * 4];
                        d[0] = s[0]; d[1] = s[1]; d[2] = s[2];
                    }
                }
            }
            ret_void();
            return true;
        }
        if (fn == "AddDA_DAxSA") {
            int dst = A(0), dx = A(1), dy = A(2), src = A(3), sx = A(4), sy = A(5), w = A(6), h = A(7);
            Image* di = dst_image(*this, dst);
            const Image* si = src_image(*this, src);
            if (di && si) {
                for (int y = 0; y < h; y++) {
                    int ty = dy + y, fy = sy + y;
                    if (ty < 0 || ty >= di->height || fy < 0 || fy >= si->height) continue;
                    for (int x = 0; x < w; x++) {
                        int tx = dx + x, fx = sx + x;
                        if (tx < 0 || tx >= di->width || fx < 0 || fx >= si->width) continue;
                        const uint8_t* s = &si->bgra[((size_t)fy * si->width + fx) * 4];
                        int sa = si->has_alpha ? s[3] : 255;
                        uint8_t* d = &di->bgra[((size_t)ty * di->width + tx) * 4];
                        d[3] = (uint8_t)std::min(255, (int)d[3] + sa);
                    }
                }
            }
            ret_void();
            return true;
        }
        if (fn == "BrightDestOnly" || fn == "FillMultiply" || fn == "FillOverlay" || fn == "FillOverlayAlpha" || fn == "BlendUseAMapColor" ||
            fn == "CopyBright" || fn == "CopyReverseLR" || fn == "CopyReverseUD") { ret_void(); return true; }
        return false;
    }

    // ---------------- sprite engines: SACT2 / StoatSpriteEngine / ChipmunkSpriteEngine / LoadCG ----------------
    if (lib == "SACT2" || lib == "StoatSpriteEngine" || lib == "ChipmunkSpriteEngine" || lib == "LoadCG" || lib == "AliceLogo" ||
        lib == "AnteaterADVEngine") {
        auto A = [&](int i) -> int { return i < (int)hargs.size() ? hint(i) : 0; };
        if (fn == "Init") { ret_int(1); return true; }
        // Screen effects / joypad flags / number formatting used by Rance7's title.
        // Effect: report "not running" (same value the generic missing-HLL default produced).
        if (fn == "Effect") { ret_int(0); return true; }
        if (fn == "Joypad_ClearKeyDownFlag") { ret_void(); return true; }
        if (fn == "IntToHankaku") {
            // IntToHankaku(ref string s, int value, int figures, bool zeroPadding)
            int32_t val = hargs.size() > 1 ? hint(1) : 0;
            int figs = hargs.size() > 2 ? hint(2) : 0;
            int zp = hargs.size() > 3 ? hint(3) : 0;
            char buf[64];
            if (zp && figs > 0) std::snprintf(buf, sizeof(buf), "%0*lld", std::min(figs, 18), (long long)val);
            else std::snprintf(buf, sizeof(buf), "%d", val);
            if (hargs.size() > 0) set_str(hargs[0].raw, std::string(buf));
            ret_void();
            return true;
        }
        if (fn == "Update") {
            glk.unlock();
            wait_frames(1);
            ret_int(1);
            return true;
        }
        if (fn == "Sleep") {
            // ChipmunkSpriteEngine.Sleep paces the main loop (real-time delay in
            // the original engine). Align it to the engine's frame tick.
            if (lib == "ChipmunkSpriteEngine") {
                glk.unlock();
                wait_frames(1);
                ret_int(0);
                return true;
            }
        }
        if (fn == "GetScreenWidth") { ret_int(g ? g->width : 800); return true; }
        if (fn == "GetScreenHeight") { ret_int(g ? g->height : 600); return true; }
        if (fn == "GetMainSurfaceNumber") { ret_int(-1); return true; }
        if (fn == "Error") { if (trace_hll) log_hll("SP Error: " + hutf8(0)); ret_int(0); return true; }
        if (fn == "SetWP_Color" || fn == "ClearWP" || fn == "SetWP" || fn == "TRANS_Begin" || fn == "TRANS_Update" || fn == "TRANS_End" ||
            fn == "VIEW_SetMode" || fn == "VIEW_SetOffsetPos") { ret_int(1); return true; }
        if (fn == "VIEW_GetMode") { ret_int(0); return true; }
        if (fn == "FPS_Get") { ret_float(60.0f); return true; }
        if (fn == "SP_GetUnuseNum") {
            int mn = std::max(0, A(0));
            while (g && g->sprites.count(mn) && g->sprites[mn].exists) mn++;
            ret_int(mn);
            return true;
        }
        if (fn == "SP_Count") { int c = 0; if (g) for (auto& kv : g->sprites) if (kv.second.exists) c++; ret_int(c); return true; }
        if (fn == "SP_Enum") {
            int cnt = 0;
            Page* arr = hpage(0);
            if (g && arr) {
                std::vector<int> ids;
                for (auto& kv : g->sprites) if (kv.second.exists) ids.push_back(kv.first);
                for (int id : ids) if (cnt < (int)arr->v.size()) arr->v[cnt++] = id;
            }
            ret_int(cnt);
            return true;
        }
        if (fn == "SP_GetMaxZ") {
            int mz = 0;
            if (g) for (auto& kv : g->sprites) if (kv.second.exists && kv.second.z > mz) mz = kv.second.z;
            ret_int(mz);
            return true;
        }
        if (fn == "SP_SetCG") {
            int sp = A(0);
            // CGName is a string in most games ("10501"/"CG10501"); a few older
            // scripts pass the number directly — accept both.
            int cg = (hargs.size() > 1 && hargs[1].type == T_STRING) ? std::atoi(std::string(hraw(1)).c_str()) : A(1);
            auto& spr = g->sprites[sp];
            spr.id = sp; spr.exists = true; spr.cg_no = cg;
            Image im;
            std::string err;
            if (load_cg_by_number(*this, cg, im)) {
                spr.img = std::make_shared<Image>(std::move(im));
                spr.w = spr.img->width;
                spr.h = spr.img->height;
                ret_int(1);
            } else {
                log_hll("SP_SetCG failed: sp=" + std::to_string(sp) + " cg=" + std::to_string(cg));
                ret_int(0);
            }
            return true;
        }
        if (fn == "SP_SetCGFromFile") {
            int sp = A(0);
            std::string nm = hutf8(1);
            std::vector<uint8_t> d;
            Image im;
            auto& spr = g->sprites[sp];
            spr.id = sp; spr.exists = true;
            if (ars.read_file(nm, d) && decode_sys4_image(d, im)) {
                spr.img = std::make_shared<Image>(std::move(im));
                spr.w = spr.img->width; spr.h = spr.img->height;
                ret_int(1);
            } else ret_int(0);
            return true;
        }
        if (fn == "SP_Create" || fn == "SP_CreatePixelOnly" || fn == "SP_CreateCustom") {
            int sp = A(0), w = fn == "SP_CreateCustom" ? 0 : A(1), h = fn == "SP_CreateCustom" ? 0 : A(2);
            auto& spr = g->sprites[sp];
            spr = SpriteState();  // fresh state (drops stale text layer / cursor when a slot is reused)
            spr.id = sp; spr.exists = true; spr.show = true; spr.blend_rate = 255; spr.alpha = 255;
            if (w > 0 && h > 0) {
                spr.img = std::make_shared<Image>();
                ensure_image(*spr.img, w, h);
                if (fn == "SP_Create") {
                    int r = A(3), gg = A(4), b = A(5), a = A(6);
                    for (size_t i = 0; i < (size_t)w * h; i++) {
                        spr.img->bgra[i * 4 + 0] = (uint8_t)b;
                        spr.img->bgra[i * 4 + 1] = (uint8_t)gg;
                        spr.img->bgra[i * 4 + 2] = (uint8_t)r;
                        spr.img->bgra[i * 4 + 3] = (uint8_t)(a < 0 ? 255 : a);
                    }
                    spr.img->has_alpha = a >= 0;
                } else {
                    // SP_CreatePixelOnly / SP_CreateCustom: transparent pixel surface
                    spr.img->has_alpha = true;
                    spr.img->bgra.assign((size_t)w * h * 4, 0);
                }
                spr.w = w; spr.h = h;
            }
            ret_int(1);
            return true;
        }
        if (fn == "SP_Delete") { int sp = A(0); if (g) g->sprites.erase(sp); ret_int(1); return true; }
        if (fn == "SP_DeleteAll") { if (g) g->sprites.clear(); ret_int(1); return true; }
        if (fn == "SP_IsUsing") { ret_int(g && g->sprites.count(A(0)) && g->sprites[A(0)].exists ? 1 : 0); return true; }
        if (fn == "SP_SetPos") { auto& sp = g->sprites[A(0)]; sp.exists = true; sp.x = A(1); sp.y = A(2); ret_int(1); return true; }
        if (fn == "SP_SetX") { auto& sp = g->sprites[A(0)]; sp.exists = true; sp.x = A(1); ret_int(1); return true; }
        if (fn == "SP_SetY") { auto& sp = g->sprites[A(0)]; sp.exists = true; sp.y = A(1); ret_int(1); return true; }
        if (fn == "SP_SetZ") { auto& sp = g->sprites[A(0)]; sp.exists = true; sp.z = A(1); ret_int(1); return true; }
        if (fn == "SP_SetShow") { auto& sp = g->sprites[A(0)]; sp.exists = true; sp.show = A(1) != 0; ret_int(1); return true; }
        if (fn == "SP_SetBlendRate") { auto& sp = g->sprites[A(0)]; sp.exists = true; sp.blend_rate = std::clamp(A(1), 0, 255); sp.alpha = sp.blend_rate; ret_int(1); return true; }
        if (fn == "SP_SetAlpha") { auto& sp = g->sprites[A(0)]; sp.exists = true; sp.alpha = std::clamp(A(1), 0, 255); ret_int(1); return true; }
        if (fn == "SP_SetBrightness") { auto& sp = g->sprites[A(0)]; sp.exists = true; sp.bright = A(1); ret_int(1); return true; }
        if (fn == "SP_GetPosX") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].x : 0); return true; }
        if (fn == "SP_GetPosY") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].y : 0); return true; }
        if (fn == "SP_GetWidth") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].w : 0); return true; }
        if (fn == "SP_GetHeight") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].h : 0); return true; }
        if (fn == "SP_GetZ") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].z : 0); return true; }
        if (fn == "SP_GetShow") { ret_int(g && g->sprites.count(A(0)) && g->sprites[A(0)].show ? 1 : 0); return true; }
        if (fn == "SP_GetBlendRate") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].blend_rate : 0); return true; }
        if (fn == "SP_GetBrightness") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].bright : 0); return true; }
        if (fn == "SP_ExistAlpha") { auto it = g ? g->sprites.find(A(0)) : std::map<int, SpriteState>::iterator(); ret_int((g && it != g->sprites.end() && it->second.img && it->second.img->has_alpha) ? 1 : 0); return true; }
        if (fn == "SP_GetPos") { if (hargs.size() >= 3) { href_i(1) = g && g->sprites.count(A(0)) ? g->sprites[A(0)].x : 0; href_i(2) = g && g->sprites.count(A(0)) ? g->sprites[A(0)].y : 0; } ret_int(1); return true; }
        if (fn == "SP_IsPtIn" || fn == "SP_IsPtInRect") {
            int sp = A(0), x = A(1), y = A(2);
            bool in = false;
            int ox = 0, oy = 0, sw = 0, sh = 0;
            if (g && g->sprites.count(sp)) {
                auto& spr = g->sprites[sp];
                ox = spr.origin_x ? spr.x - spr.origin_x : spr.x; oy = spr.origin_y ? spr.y - spr.origin_y : spr.y;
                sw = spr.w; sh = spr.h;
                in = x >= ox && y >= oy && x < ox + sw && y < oy + sh;
                if (fn == "SP_IsPtIn" && spr.img) {
                    // pixel-accurate: transparent pixels do not count
                    int lx = x - ox, ly = y - oy;
                    if (in && lx >= 0 && ly >= 0 && lx < spr.img->width && ly < spr.img->height) {
                        const uint8_t* p = &spr.img->bgra[((size_t)ly * spr.img->width + lx) * 4];
                        if (spr.img->has_alpha && p[3] < 16) in = false;
                    }
                }
            }
            if (std::getenv("VG_SYS4_DBG")) {
                static int logged = 0;
                if (logged++ < 40) std::fprintf(stderr, "[SP_IsPtIn] %s sp=%d pt=%d,%d rect=%d,%d %dx%d -> %d\n", fn.c_str(), sp, x, y, ox, oy, sw, sh, (int)in);
            }
            ret_int(in ? 1 : 0);
            return true;
        }
        if (fn == "Mouse_GetPos") {
            if (hargs.size() >= 2) { href_i(0) = mouse_x; href_i(1) = mouse_y; }
            if (std::getenv("VG_SYS4_DBG")) {
                static int lx = -99999, ly = -99999;
                if (mouse_x != lx || mouse_y != ly) { std::fprintf(stderr, "[Mouse_GetPos] -> %d,%d\n", mouse_x, mouse_y); lx = mouse_x; ly = mouse_y; }
            }
            ret_int(1);
            return true;
        }
        if (fn == "Mouse_ClearWheel") { ret_void(); return true; }
        if (fn == "Mouse_GetWheel") { if (hargs.size() >= 2) { href_i(0) = 0; href_i(1) = 0; } ret_void(); return true; }
        if (fn == "Key_ClearFlag") { ret_int(1); return true; }
        if (fn == "Key_ClearFlagNoCtrl" || fn == "Key_ClearFlagOne") { ret_void(); return true; }
        if (fn == "Key_IsDown") {
            int kc = A(0);
            bool down = (kc >= 0 && kc < 256) ? key_state[kc] != 0 : false;
            ret_int((down || (auto_mode && (kc == 0x1c || kc == 0x0d || kc == 0x20))) ? 1 : 0);
            return true;
        }
        if (fn == "KEY_GetState") {
            int kc = A(0);
            bool down = (kc >= 0 && kc < 256) ? key_state[kc] != 0 : false;
            if (std::getenv("VG_SYS4_DBG")) {
                static std::set<int> seen;
                if (seen.insert(kc).second) std::fprintf(stderr, "[KEY_GetState] kc=%d first_ret=%d\n", kc, (int)down);
                if (kc == 1) {
                    static int last = -1;
                    if ((int)down != last) { std::fprintf(stderr, "[KEY_GetState] kc=1 -> %d\n", (int)down); last = (int)down; }
                }
            }
            ret_bool(down);
            return true;
        }
        if (fn == "Timer_Get") { ret_int((int32_t)(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() & 0x7fffffff)); return true; }
        if (fn == "CG_IsExist") {
            int cg = (hargs.size() > 0 && hargs[0].type == T_STRING) ? std::atoi(std::string(hraw(0)).c_str()) : A(0);
            Image im;
            ret_int(load_cg_by_number(*this, cg, im) ? 1 : 0);
            return true;
        }
        if (fn == "CG_GetMetrics") {
            int cg = (hargs.size() > 0 && hargs[0].type == T_STRING) ? std::atoi(std::string(hraw(0)).c_str()) : A(0);
            Image im;
            bool ok = load_cg_by_number(*this, cg, im);
            Page* pg = hpage(1);
            if (pg && pg->v.size() >= 2) { pg->v[0] = ok ? im.width : 0; pg->v[1] = ok ? im.height : 0; }
            ret_int(ok ? 1 : 0);
            return true;
        }
        if (fn == "CG_GetFormat") { ret_int(0); return true; }
        if (fn == "System_GetDate" || fn == "System_GetTime") {
            if (hargs.size() >= 3) { for (size_t i = 0; i < hargs.size(); i++) href_i((int)i) = 0; }
            ret_void();
            return true;
        }
        if (fn == "SP_SetTextSpriteType") { hs->ts_type = A(0); ret_void(); return true; }
        if (fn == "SP_SetTextSpriteSize") { hs->ts_size = std::clamp(A(0), 1, 200); ret_void(); return true; }
        if (fn == "SP_SetTextSpriteColor") { hs->ts_r = A(0); hs->ts_g = A(1); hs->ts_b = A(2); ret_void(); return true; }
        if (fn == "SP_SetTextSpriteBoldWeight") { hs->ts_bold = hargs.size() > 0 ? hfloat(0) : 0.0f; ret_void(); return true; }
        if (fn == "SP_SetTextSpriteEdgeWeight") { hs->ts_edge = hargs.size() > 0 ? hfloat(0) : 0.0f; ret_void(); return true; }
        if (fn == "SP_SetTextSpriteEdgeColor") { hs->ts_er = A(0); hs->ts_eg = A(1); hs->ts_eb = A(2); ret_void(); return true; }
        // SP_SetTextSprite(sp_no, text): replaces/creates sprite `sp_no` with an image
        // sized to the first native character (width x size) rendered from the shared
        // text style (type/size/color/bold/edge).
        if (fn == "SP_SetTextSprite") {
            int no = A(0);
            std::string u8 = hargs.size() > 1 ? hutf8(1) : std::string();
            auto cps = utf8_codepoints(u8);
            if (cps.empty() || !glyph) { ret_bool(false); return true; }
            uint32_t cp = cps[0];
            int size = std::clamp(hs->ts_size, 1, 200);
            SoftGlyph gl;
            bool ok = glyph(cp, size, gl) && gl.width > 0 && gl.height > 0;
            int maxx = -1;
            if (ok) {
                for (int yy = 0; yy < gl.height; yy++)
                    for (int xx = 0; xx < gl.width; xx++)
                        if (gl.alpha[(size_t)yy * gl.width + xx] > 16 && xx > maxx) maxx = xx;
            }
            int w = cp >= 0x80 ? size : std::max(size / 2, maxx - 2 + 1);
            if (maxx >= 0) w = std::max(w, std::min(size, maxx - 2 + 1));
            int h = size;
            if (w < 1) w = 1;
            auto& spr = g->sprites[no];
            spr = SpriteState();
            spr.id = no; spr.exists = true; spr.show = true; spr.blend_rate = 255; spr.alpha = 255;
            spr.img = std::make_shared<Image>();
            spr.img->width = w; spr.img->height = h; spr.img->has_alpha = true;
            spr.img->bgra.assign((size_t)w * h * 4, 0);
            spr.w = w; spr.h = h;
            if (ok) {
                Image& im = *spr.img;
                auto put = [&](int x, int y, int r, int gg, int b, int cov) {
                    if (x < 0 || y < 0 || x >= im.width || y >= im.height || cov <= 0) return;
                    blend_px(im, x, y, (uint8_t)std::clamp(b, 0, 255), (uint8_t)std::clamp(gg, 0, 255), (uint8_t)std::clamp(r, 0, 255), cov);
                };
                int ew = std::clamp((int)std::lround(hs->ts_edge), 0, 8);
                if (ew > 0) {
                    for (int oy = -ew; oy <= ew; oy++)
                        for (int ox = -ew; ox <= ew; ox++) {
                            if (!ox && !oy) continue;
                            if (ox * ox + oy * oy > ew * ew + 1) continue;
                            for (int yy = 0; yy < gl.height; yy++)
                                for (int xx = 0; xx < gl.width; xx++) {
                                    uint8_t cov = gl.alpha[(size_t)yy * gl.width + xx];
                                    if (cov) put(xx - 2 + ox, yy - 2 + oy, hs->ts_er, hs->ts_eg, hs->ts_eb, cov);
                                }
                        }
                }
                for (int yy = 0; yy < gl.height; yy++)
                    for (int xx = 0; xx < gl.width; xx++) {
                        uint8_t cov = gl.alpha[(size_t)yy * gl.width + xx];
                        if (cov) put(xx - 2, yy - 2, hs->ts_r, hs->ts_g, hs->ts_b, cov);
                    }
            }
            if (std::getenv("VG_SYS4_TSDBG")) {
                int an = 0;
                for (size_t k = 3; k < spr.img->bgra.size(); k += 4) if (spr.img->bgra[k]) an++;
                std::fprintf(stderr, "[SP_SetTextSprite] no=%d cp=U+%04X size=%d ok=%d glyph=%d w=%d h=%d alpha_px=%d color=%d,%d,%d\n", no, cp, size, (int)ok, (int)(bool)glyph, w, h, an, hs->ts_r, hs->ts_g, hs->ts_b);
            }
            ret_bool(true);
            return true;
        }
        // ---------------- SACT2 / Stoat text drawing: SP_Text* ----------------
        // Rance6/Rance7 draw dialogue and menu text character-by-character into
        // pixel sprites with SP_TextDraw + sact_text_metrics_t. Text goes into a
        // per-sprite RGBA text layer (SpriteState::text_img) composited by step().
        if (fn == "SP_SetDrawMethod") { auto& sp = g->sprites[A(0)]; sp.exists = true; sp.draw_method = A(1); ret_int(1); return true; }
        if (fn == "SP_GetDrawMethod") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].draw_method : 0); return true; }
        if (fn == "SP_SetTextHome") { auto& sp = g->sprites[A(0)]; sp.exists = true; sp.text_home_x = A(1); sp.text_home_y = A(2); ret_int(1); return true; }
        if (fn == "SP_SetTextLineSpace") { auto& sp = g->sprites[A(0)]; sp.exists = true; sp.text_line_space = A(1); ret_int(1); return true; }
        if (fn == "SP_SetTextCharSpace") { auto& sp = g->sprites[A(0)]; sp.exists = true; sp.text_char_space = A(1); ret_int(1); return true; }
        if (fn == "SP_SetTextPos") {
            auto& sp = g->sprites[A(0)]; sp.exists = true;
            if (sp.text_pos_y != A(2)) sp.text_line_height = 0;
            sp.text_pos_x = A(1); sp.text_pos_y = A(2);
            ret_int(1); return true;
        }
        if (fn == "SP_GetTextHomeX") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].text_home_x : 0); return true; }
        if (fn == "SP_GetTextHomeY") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].text_home_y : 0); return true; }
        if (fn == "SP_GetTextPosX") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].text_pos_x : 0); return true; }
        if (fn == "SP_GetTextPosY") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].text_pos_y : 0); return true; }
        if (fn == "SP_GetTextCharSpace") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].text_char_space : 0); return true; }
        if (fn == "SP_GetTextLineSpace") { ret_int(g && g->sprites.count(A(0)) ? g->sprites[A(0)].text_line_space : 0); return true; }
        if (fn == "SP_TextClear") {
            auto it = g ? g->sprites.find(A(0)) : std::map<int, SpriteState>::iterator();
            if (g && it != g->sprites.end()) it->second.text_img.reset();
            ret_int(1); return true;
        }
        if (fn == "SP_TextHome") {
            auto it = g ? g->sprites.find(A(0)) : std::map<int, SpriteState>::iterator();
            if (g && it != g->sprites.end()) {
                SpriteState& sp = it->second;
                sp.text_pos_x = sp.text_home_x; sp.text_pos_y = sp.text_home_y; sp.text_line_height = A(1);
            }
            ret_int(1); return true;
        }
        if (fn == "SP_TextNewLine") {
            auto it = g ? g->sprites.find(A(0)) : std::map<int, SpriteState>::iterator();
            if (g && it != g->sprites.end()) {
                SpriteState& sp = it->second;
                int sz = A(1); if (!sz) sz = sp.text_line_height;
                sp.text_pos_x = sp.text_home_x; sp.text_pos_y += sz + sp.text_line_space; sp.text_line_height = 0;
            }
            ret_int(1); return true;
        }
        if (fn == "SP_TextDraw") {
            int spn = A(0);
            auto it = g ? g->sprites.find(spn) : std::map<int, SpriteState>::iterator();
            if (g && it != g->sprites.end()) {
                SpriteState& spr = it->second;
                std::string u8 = hargs.size() > 1 ? hutf8(1) : std::string();
                Page* tm = hargs.size() > 2 ? hpage(2) : nullptr;
                if (std::getenv("VG_SYS4_TEXTDBG")) {
                    static int n = 0;
                    if (n++ < 80) {
                        std::fprintf(stderr, "[SP_TextDraw] sp=%d exists=%d show=%d z=%d br=%d a=%d pos=%d,%d wh=%dx%d raw(%zu)=%s tm=%zu", spn, (int)spr.exists, (int)spr.show, spr.z, spr.blend_rate, spr.alpha, spr.text_pos_x, spr.text_pos_y, spr.w, spr.h, hraw(1).size(), u8.c_str(), tm ? tm->v.size() : (size_t)0);
                        if (tm && tm->v.size() >= 13) std::fprintf(stderr, " col=%d,%d,%d size=%d w=%d face=%d edge=%d,%d,%d,%d shcol=%d,%d,%d", tm->v[0], tm->v[1], tm->v[2], tm->v[3], tm->v[4], tm->v[5], tm->v[6], tm->v[7], tm->v[8], tm->v[9], tm->v[10], tm->v[11], tm->v[12]);
                        std::fprintf(stderr, "\n");
                    }
                }
                if (spr.w > 0 && spr.h > 0 && !u8.empty()) {
                    if (!spr.text_img || spr.text_img->width != spr.w || spr.text_img->height != spr.h) {
                        spr.text_img = std::make_shared<Image>();
                        spr.text_img->width = spr.w; spr.text_img->height = spr.h; spr.text_img->has_alpha = true;
                        spr.text_img->bgra.assign((size_t)spr.w * spr.h * 4, 0);
                    }
                    Image& layer = *spr.text_img;
                    int cr = 255, cg = 255, cb = 255, size = 16;
                    int el = 0, eu = 0, er = 0, ed = 0, shr_ = 0, shg_ = 0, shb_ = 0;
                    if (tm && tm->v.size() >= 13) {
                        cr = std::clamp(tm->v[0], 0, 255); cg = std::clamp(tm->v[1], 0, 255); cb = std::clamp(tm->v[2], 0, 255);
                        size = tm->v[3];
                        el = std::clamp(tm->v[6], 0, 16); eu = std::clamp(tm->v[7], 0, 16);
                        er = std::clamp(tm->v[8], 0, 16); ed = std::clamp(tm->v[9], 0, 16);
                        shr_ = std::clamp(tm->v[10], 0, 255); shg_ = std::clamp(tm->v[11], 0, 255); shb_ = std::clamp(tm->v[12], 0, 255);
                    } else if (tm && tm->v.size() >= 4) {
                        cr = std::clamp(tm->v[0], 0, 255); cg = std::clamp(tm->v[1], 0, 255); cb = std::clamp(tm->v[2], 0, 255);
                        size = tm->v[3];
                    }
                    if (size <= 0) size = 16;
                    if (size > 200) size = 200;
                    int px = spr.text_pos_x, py = spr.text_pos_y;
                    auto cps = utf8_codepoints(u8);
                    for (uint32_t cp : cps) {
                        if (cp == '\n') {
                            int lh = spr.text_line_height > 0 ? spr.text_line_height : size;
                            px = spr.text_home_x; py += lh + spr.text_line_space; spr.text_line_height = 0;
                            continue;
                        }
                        if (cp == '\r') continue;
                        if (cp == '\t') { px += size; continue; }
                        int adv = (cp < 0x80) ? size / 2 : size;
                        if (cp == ' ' || cp == 0x3000) { px += adv + spr.text_char_space; continue; }
                        SoftGlyph gl;
                        bool ok = glyph && glyph(cp, size, gl) && gl.width > 0 && gl.height > 0;
                        if (ok) {
                            int gx = px - 2, gy = py - 2;  // glyph bitmaps carry 2px padding
                            if (el || eu || er || ed) {
                                for (int oy = -eu; oy <= ed; oy++)
                                    for (int ox = -el; ox <= er; ox++) {
                                        if (!ox && !oy) continue;
                                        for (int yy = 0; yy < gl.height; yy++)
                                            for (int xx = 0; xx < gl.width; xx++) {
                                                uint8_t cov = gl.alpha[(size_t)yy * gl.width + xx];
                                                if (cov) blend_px(layer, gx + xx + ox, gy + yy + oy, (uint8_t)shb_, (uint8_t)shg_, (uint8_t)shr_, cov);
                                            }
                                    }
                            }
                            for (int yy = 0; yy < gl.height; yy++)
                                for (int xx = 0; xx < gl.width; xx++) {
                                    uint8_t cov = gl.alpha[(size_t)yy * gl.width + xx];
                                    if (cov) blend_px(layer, gx + xx, gy + yy, (uint8_t)cb, (uint8_t)cg, (uint8_t)cr, cov);
                                }
                            // Proportional advance from the glyph ink extent (the GDI bitmap
                            // has a 2px padding; pen origin is at bitmap x=2). Fixed half-width
                            // advance caused ASCII glyphs like m/O/w to be overlapped by the
                            // following character.
                            int maxx = -1;
                            for (int yy = 0; yy < gl.height; yy++)
                                for (int xx = 0; xx < gl.width; xx++)
                                    if (gl.alpha[(size_t)yy * gl.width + xx] > 16 && xx > maxx) maxx = xx;
                            int right_pen = maxx - 2 + 1;
                            if (cp < 0x80) adv = std::max(size / 2, right_pen + 1);
                            else adv = std::max(size, right_pen + 2);
                        }
                        px += adv + spr.text_char_space;
                    }
                    spr.text_pos_x = px;
                    if (spr.text_line_height < size) spr.text_line_height = size;
                }
            }
            ret_int(1);
            return true;
        }
        if (fn == "SP_TextCopy") {
            int dno = A(0), sno = A(1);
            auto sit = g->sprites.find(sno);
            auto& dsp = g->sprites[dno];
            dsp.exists = true; dsp.id = dno; dsp.show = true; dsp.blend_rate = 255; dsp.alpha = 255;
            if (sit != g->sprites.end()) {
                const SpriteState& ssp = sit->second;
                if (dsp.w <= 0) { dsp.w = std::max(1, ssp.w); dsp.h = std::max(1, ssp.h); }
                if (ssp.text_img) dsp.text_img = std::make_shared<Image>(*ssp.text_img);
                else dsp.text_img.reset();
                dsp.text_home_x = ssp.text_home_x; dsp.text_home_y = ssp.text_home_y;
                dsp.text_pos_x = ssp.text_pos_x; dsp.text_pos_y = ssp.text_pos_y;
                dsp.text_char_space = ssp.text_char_space; dsp.text_line_space = ssp.text_line_space;
                dsp.text_line_height = ssp.text_line_height;
                ret_int(1);
            } else {
                ret_int(0);
            }
            return true;
        }

        // CharSprite manager (Stoat engine): per-character text sprites. Each
        // handle maps to a GfxState sprite id 500000+handle; engine step()
        // rasterizes the glyph lazily with the injected glyph raster.
        {
            auto char_sprite = [&](int handle, bool create) -> SpriteState* {
                if (!g) return nullptr;
                int id = 500000 + handle;
                auto it = g->sprites.find(id);
                if (it == g->sprites.end()) {
                    if (!create) return nullptr;
                    SpriteState& sp = g->sprites[id];
                    sp.id = id;
                    sp.exists = true;
                    sp.show = true;
                    sp.alpha = 255;
                    sp.blend_rate = 255;
                    sp.z = 100;
                    sp.font_size = 16;
                    sp.font_color = 0xffffff;
                    sp.font_edge = 0;
                    sp.font_edge_w = 0;
                    return &sp;
                }
                return &it->second;
            };
            auto apply_prop = [&](SpriteState& sp, int argi) {
                if (argi >= (int)hargs.size()) return;
                Page* prop = hpage(argi);
                if (!prop || prop->v.size() < 6) return;
                sp.font_type = prop->v[0];
                int sz = prop->v[1];
                if (sz > 0 && sz < 300) sp.font_size = sz;
                Page* col = page(prop->v[2]);
                if (col && col->v.size() >= 3) {
                    int r = std::clamp(col->v[0], 0, 255), gg = std::clamp(col->v[1], 0, 255), b = std::clamp(col->v[2], 0, 255);
                    sp.font_color = (r << 16) | (gg << 8) | b;
                }
                sp.font_weight = (int)(bits_to_float(prop->v[3]) * 10.0f);
                float ew = bits_to_float(prop->v[4]);
                sp.font_edge_w = std::clamp((int)std::lround(ew), 0, 8);
                Page* ec = page(prop->v[5]);
                if (ec && ec->v.size() >= 3) {
                    int r = std::clamp(ec->v[0], 0, 255), gg = std::clamp(ec->v[1], 0, 255), b = std::clamp(ec->v[2], 0, 255);
                    sp.font_edge = (r << 16) | (gg << 8) | b;
                } else if (ec && ec->v.size() >= 3) {
                    sp.font_edge = 0;
                }
                if (sp.font_edge_w > 0 && sp.font_edge == 0 && ec && ec->v.size() >= 3) {
                    // keep black edge
                }
            };
            if (fn == "CharSpriteManager_CreateHandle") { ret_int(s.next_char_handle++); return true; }
            if (fn == "CharSpriteManager_ReleaseHandle") { int id = 500000 + A(0); if (g && g->sprites.count(id)) g->sprites.erase(id); ret_bool(true); return true; }
            if (fn == "CharSpriteManager_Clear") {
                if (g) for (auto it = g->sprites.begin(); it != g->sprites.end();) { if (it->first >= 500000) it = g->sprites.erase(it); else ++it; }
                ret_void();
                return true;
            }
            if (fn == "CharSpriteManager_Rebuild") { ret_void(); return true; }
            if (fn == "CharSprite_Release") { int id = 500000 + A(0); if (g && g->sprites.count(id)) g->sprites.erase(id); ret_void(); return true; }
            if (fn == "CharSprite_SetChar") {
                int h = A(0);
                SpriteState* sp = char_sprite(h, true);
                if (sp) {
                    sp->text = hargs.size() > 1 ? hutf8(1) : std::string();
                    if (std::getenv("VG_SYS4_DBG")) {
                        std::string raw = hraw(1);
                        std::fprintf(stderr, "[CharSprite_SetChar] h=%d raw(%zu)=", h, raw.size());
                        for (unsigned char ch : raw) std::fprintf(stderr, "%02x ", ch);
                        std::fprintf(stderr, " utf8=%s nargs=%zu pslot=%d", sp->text.c_str(), hargs.size(), hargs.size() > 2 ? hargs[2].raw : -999);
                        Page* pr = hargs.size() > 2 ? hpage(2) : nullptr;
                        std::fprintf(stderr, " pvsz=%zu", pr ? pr->v.size() : (size_t)0);
                        if (pr && pr->v.size() >= 6) {
                            Page* c0 = page(pr->v[2]);
                            std::fprintf(stderr, " type=%d size=%d col=%d,%d,%d,%d bold=%.2f ew=%.2f", pr->v[0], pr->v[1],
                                         c0 ? c0->v[0] : -1, c0 ? c0->v[1] : -1, c0 ? c0->v[2] : -1, c0 ? c0->v[3] : -1,
                                         bits_to_float(pr->v[3]), bits_to_float(pr->v[4]));
                        }
                        std::fprintf(stderr, "\n");
                    }
                    apply_prop(*sp, 2);
                    sp->img.reset();
                    sp->origin_x = 0;
                    sp->origin_y = 0;
                    if (sp->text.size() > 64) sp->text = sp->text.substr(0, 64);
                }
                ret_void();
                return true;
            }
            if (fn == "CharSprite_SetPos") {
                SpriteState* sp = char_sprite(A(0), true);
                if (sp) { sp->x = A(1); sp->y = A(2); }
                ret_void();
                return true;
            }
            if (fn == "CharSprite_SetZ") { if (auto* sp = char_sprite(A(0), true)) sp->z = A(1); ret_void(); return true; }
            if (fn == "CharSprite_SetAlphaRate") {
                if (auto* sp = char_sprite(A(0), true)) { sp->alpha = std::clamp(A(1), 0, 255); sp->blend_rate = sp->alpha; sp->img.reset(); }
                ret_void();
                return true;
            }
            if (fn == "CharSprite_SetShow") { if (auto* sp = char_sprite(A(0), true)) sp->show = A(1) != 0; ret_void(); return true; }
            if (fn == "CharSprite_GetChar") { if (hargs.size() > 1 && char_sprite(A(0), false)) set_str(hargs[1].raw, hraw(1)); ret_void(); return true; }
            if (fn == "CharSprite_GetAlphaRate") { auto* sp = char_sprite(A(0), false); ret_int(sp ? sp->alpha : 0); return true; }
        }
        // MultiSprite (Stoat engine): (type, n) pairs rendered as sprites
        {
            auto msp = [&](int type, int n) -> SpriteState& {
                int id = 100000 + type * 1000 + n;
                auto& sp = g->sprites[id];
                if (!sp.exists) {
                    sp.id = id;
                    sp.exists = true;
                    sp.show = true;
                    sp.z = 1;
                    sp.alpha = 255;
                    sp.blend_rate = 255;
                    sp.x = 0;
                    sp.y = (type == 0) ? 300 : 0;
                }
                return sp;
            };
            if (fn == "MultiSprite_SetCG") {
                int type = A(0), n = A(1), cg = A(2);
                if (type == 5) { ret_bool(true); return true; }
                SpriteState& sp = msp(type, n);
                if (cg != 0) {
                    Image im;
                    if (!load_cg_by_number(*this, cg, im)) {
                        log_hll("MultiSprite_SetCG: CG not found " + std::to_string(cg));
                        ret_bool(false);
                        return true;
                    }
                    sp.img = std::make_shared<Image>(std::move(im));
                    sp.w = sp.img->width;
                    sp.h = sp.img->height;
                    sp.cg_no = cg;
                } else {
                    auto im = std::make_shared<Image>();
                    im->width = 1; im->height = 1; im->has_alpha = true; im->bgra.assign(4, 0);
                    sp.img = im;
                    sp.w = 1; sp.h = 1;
                    sp.cg_no = 0;
                }
                ret_bool(true);
                return true;
            }
            if (fn == "MultiSprite_SetPos") {
                SpriteState& sp = msp(A(0), A(1));
                sp.x = A(2); sp.y = A(3);
                ret_bool(true);
                return true;
            }
            if (fn == "MultiSprite_SetDefaultPos") { ret_bool(true); return true; }
            if (fn == "MultiSprite_SetZ") { msp(A(0), A(1)).z = A(2); ret_bool(true); return true; }
            if (fn == "MultiSprite_SetAlpha") {
                SpriteState& sp = msp(A(0), A(1));
                sp.alpha = std::clamp(A(2), 0, 255);
                sp.blend_rate = sp.alpha;
                ret_bool(true);
                return true;
            }
            if (fn == "MultiSprite_GetCG") { ret_int(msp(A(0), A(1)).cg_no); return true; }
            if (fn == "MultiSprite_GetPos") {
                SpriteState& sp = msp(A(0), A(1));
                if (hargs.size() >= 4) { href_i(2) = sp.x; href_i(3) = sp.y; }
                ret_bool(true);
                return true;
            }
            if (fn == "MultiSprite_GetAlpha") { if (hargs.size() >= 3) href_i(2) = msp(A(0), A(1)).alpha; ret_bool(true); return true; }
            if (fn == "MultiSprite_GetTransitionInfo") { if (hargs.size() >= 4) { href_i(2) = 0; href_i(3) = 0; } ret_bool(true); return true; }
            if (fn == "MultiSprite_ResetAllCG") {
                int type = A(0);
                for (auto& kv : g->sprites) {
                    if (kv.first >= 100000 && (kv.first - 100000) / 1000 == type) {
                        kv.second.cg_no = 0;
                        auto im = std::make_shared<Image>();
                        im->width = 1; im->height = 1; im->has_alpha = true; im->bgra.assign(4, 0);
                        kv.second.img = im;
                        kv.second.w = 1; kv.second.h = 1;
                    }
                }
                ret_void();
                return true;
            }
            if (fn == "MultiSprite_SetText") {
                SpriteState& sp = msp(A(0), A(1));
                sp.text = hutf8(2);
                if (std::getenv("VG_SYS4_DBG")) {
                    std::string raw = hraw(2);
                    std::fprintf(stderr, "[MultiSprite_SetText] t=%d n=%d raw(%zu)=", A(0), A(1), raw.size());
                    for (unsigned char ch : raw) std::fprintf(stderr, "%02x ", ch);
                    std::fprintf(stderr, " utf8=%s\n", sp.text.c_str());
                }
                sp.img.reset();
                sp.origin_x = 0;
                sp.origin_y = 0;
                ret_bool(true);
                return true;
            }
            if (fn == "MultiSprite_SetCharSpace") { msp(A(0), A(1)).font_space = A(2); ret_bool(true); return true; }
            if (fn == "MultiSprite_CharSpriteProperty_SetType") { auto& sp = msp(A(0), A(1)); sp.font_type = A(2); sp.img.reset(); ret_bool(true); return true; }
            if (fn == "MultiSprite_CharSpriteProperty_SetSize") { auto& sp = msp(A(0), A(1)); int sz = A(2); if (sz > 0 && sz < 300) sp.font_size = sz; sp.img.reset(); ret_bool(true); return true; }
            if (fn == "MultiSprite_CharSpriteProperty_SetColor") {
                auto& sp = msp(A(0), A(1));
                int r = std::clamp(A(2), 0, 255), gg = std::clamp(A(3), 0, 255), b = std::clamp(A(4), 0, 255);
                sp.font_color = (r << 16) | (gg << 8) | b;
                sp.img.reset();
                ret_bool(true);
                return true;
            }
            if (fn == "MultiSprite_CharSpriteProperty_SetBoldWeight") { auto& sp = msp(A(0), A(1)); sp.font_weight = (int)(hfloat(2) * 10.0f); sp.img.reset(); ret_bool(true); return true; }
            if (fn == "MultiSprite_CharSpriteProperty_SetEdgeWeight") { auto& sp = msp(A(0), A(1)); sp.font_edge_w = std::clamp((int)std::lround(hfloat(2)), 0, 8); sp.img.reset(); ret_bool(true); return true; }
            if (fn == "MultiSprite_CharSpriteProperty_SetEdgeColor") {
                auto& sp = msp(A(0), A(1));
                int r = std::clamp(A(2), 0, 255), gg = std::clamp(A(3), 0, 255), b = std::clamp(A(4), 0, 255);
                sp.font_edge = (r << 16) | (gg << 8) | b;
                sp.img.reset();
                ret_bool(true);
                return true;
            }
            if (fn.rfind("MultiSprite_", 0) == 0) { ret_bool(true); return true; }
        }
        if (fn.rfind("Music_", 0) == 0 || fn.rfind("Sound_", 0) == 0) {
            int ch = A(0);
            if (fn == "Sound_GetUnuseChannel") {
                for (int c = 1; c < 256; c++) {
                    auto it = s.sound_until.find(c);
                    if (it == s.sound_until.end() || it->second <= tick_counter) { ret_int(c); return true; }
                }
                ret_int(0);
                return true;
            }
            if (fn == "Sound_Prepare" || fn == "Sound_PrepareFromFile") { ret_int(1); return true; }
            if (fn == "Sound_Play") { s.sound_until[ch] = tick_counter + 12; ret_int(1); return true; }
            if (fn == "Sound_Stop" || fn == "Sound_Unprepare") { s.sound_until.erase(ch); ret_int(1); return true; }
            if (fn == "Sound_IsPlay") {
                auto it = s.sound_until.find(ch);
                ret_int(it != s.sound_until.end() && it->second > tick_counter ? 1 : 0);
                return true;
            }
            if (fn == "Music_Play") { s.music_playing[ch] = true; ret_int(1); return true; }
            if (fn == "Music_Stop") { s.music_playing[ch] = false; ret_int(1); return true; }
            if (fn == "Music_Fade") { if (hargs.size() >= 4 && A(3)) s.music_playing[ch] = false; ret_int(1); return true; }
            if (fn == "Music_IsPlay") { ret_int(s.music_playing[ch] ? 1 : 0); return true; }
            if (fn.find("IsFade") != std::string::npos || fn.find("IsPause") != std::string::npos) { ret_int(0); return true; }
            if (fn.find("IsExist") != std::string::npos) { ret_int(1); return true; }
            if (fn == "Music_GetLoopCount") { ret_int(1); return true; }
            if (fn == "Sound_GetGroupNum" || fn == "Sound_GetGroupNumFromDataNum" || fn == "Sound_GetTimeLength") { ret_int(0); return true; }
            ret_int(1);
            return true;
        }
        if (fn.rfind("SYSTEM_", 0) == 0 || fn.rfind("FPS_", 0) == 0 || fn.rfind("DX_", 0) == 0 || fn.rfind("KeepPreviousView_", 0) == 0) {
            ret_int(0);
            return true;
        }
        if (fn == "SYSTEM_GetConfigOverFrameRateSleep" || fn == "SYSTEM_GetConfigSleepByInactiveWindow" || fn == "SYSTEM_GetReadMessageSkipping" ||
            fn == "SYSTEM_GetConfigFrameSkipWhileMessageSkip" || fn == "SYSTEM_GetInvalidateFrameSkipWhileMessageSkip" || fn == "SYSTEM_IsResetOnce")
            { ret_bool(false); return true; }
        if (fn == "Debug_GetCurrentAllocatedMemorySize" || fn == "Debug_GetMaxAllocatedMemorySize" || fn == "Debug_GetFillRate") { ret_int(0); return true; }
        if (fn == "Debug_Pause" || fn == "Debug_GetFuncStack") { ret_void(); return true; }
        return false;
    }

    if (lib == "DrawMovie2" || lib == "DrawMovie3" || lib == "PlayMovie") {
        // Movies are not decoded here; report "finished" immediately so the
        // script continues and clears its black overlay surface.
        if (fn == "IsEnd") { ret_bool(true); return true; }
        if (fn == "Run" || fn == "Draw" || fn == "Load" || fn == "Play" || fn == "Release" || fn == "Stop") { ret_int(1); return true; }
        ret_int(0);
        return true;
    }
    (void)libno;
    return false;
}

// ================================================================ AIN v11+ HLL (System4.2)
namespace {
size_t v11_char_width(const std::string& enc, unsigned char c) {
    if (c < 0x80) return 1;
    if (enc == "utf-8") {
        if ((c & 0xE0) == 0xC0) return 2;
        if ((c & 0xF0) == 0xE0) return 3;
        if ((c & 0xF8) == 0xF0) return 4;
        return 1;
    }
    return 2;  // GBK / CP932 lead byte
}
int v11_char_len(const std::string& s, const std::string& enc) {
    int n = 0;
    for (size_t i = 0; i < s.size();) {
        size_t w = v11_char_width(enc, (unsigned char)s[i]);
        if (i + w > s.size()) w = 1;
        i += w;
        n++;
    }
    return n;
}
size_t v11_byte_off(const std::string& s, const std::string& enc, int ci) {
    if (ci <= 0) return 0;
    size_t i = 0;
    int n = 0;
    while (i < s.size() && n < ci) {
        size_t w = v11_char_width(enc, (unsigned char)s[i]);
        if (i + w > s.size()) w = 1;
        i += w;
        n++;
    }
    return i;
}
int v11_char_index(const std::string& s, const std::string& enc, size_t bpos) {
    int n = 0;
    for (size_t i = 0; i < bpos && i < s.size();) {
        size_t w = v11_char_width(enc, (unsigned char)s[i]);
        if (i + w > s.size()) w = 1;
        i += w;
        n++;
    }
    return n;
}
}  // namespace

bool Vm::hll_impl_v11(int libno, int fno) {
    const std::string& lib = ain.libs[libno].name;
    const std::string& fn = ain.libs[libno].funcs[fno].name;
    const int32_t gen = hll_gen_type;
    auto A = [&](int i) -> int32_t { return i < (int)hargs.size() ? hargs[i].raw : 0; };
    auto Aaux = [&](int i) -> int32_t { return i < (int)hargs.size() ? hargs[i].aux : 0; };

    // ------------------------------------------------------------ Array (generic array<T>)
    if (lib == "Array") {
        auto ensure = [&](int i) -> std::shared_ptr<Page> { return gen_array_ensure(A(i), gen); };
        auto ensure_slot = [&](int32_t slot, int32_t g) -> std::shared_ptr<Page> { return gen_array_ensure(slot, g); };
        auto elem_default = [&](Page* pg) -> int32_t {
            int32_t et = pg ? pg->a_type : gen;
            if (et == T_STRUCT || et == T_REF_STRUCT || et == T_IFACE) {
                if (pg && pg->struct_type >= 0) return create_struct(pg->struct_type);
                return 0;
            }
            return gen_elem_init(et);
        };
        auto ret_ref = [&](int32_t container_slot, int32_t idx, int32_t elem_val) {
            hret_type = T_REF_HLL_PARAM;
            if (gen == T_STRUCT || gen == T_REF_STRUCT || gen == T_DELEGATE || gen == T_REF_DELEGATE || gen == T_ARRAY || gen == T_REF_ARRAY || gen == T_IFACE) {
                hret_raw = elem_val;
                hret_pair = false;
            } else {
                hret_raw = container_slot;
                hret_raw2 = idx;
                hret_pair = true;
            }
            hret_set = true;
        };
        auto invoke = [&](int32_t cb_fno, int32_t cb_obj, const std::vector<int32_t>& args, std::vector<int32_t>& out) -> bool {
            return hll_invoke(cb_fno, cb_obj, args, out);
        };
        auto eq_elem = [&](Page* pg, int32_t a, int32_t b) -> bool {
            int32_t et = pg ? pg->a_type : gen;
            if (et == T_STRING) return str(a) == str(b);
            if (et == T_FLOAT) return bits_to_float(a) == bits_to_float(b);
            return a == b;
        };
        auto lt_elem = [&](Page* pg, int32_t a, int32_t b) -> bool {
            int32_t et = pg ? pg->a_type : gen;
            if (et == T_STRING) return str(a) < str(b);
            if (et == T_FLOAT) return bits_to_float(a) < bits_to_float(b);
            return a < b;
        };
        // Two-slot element kinds in generic arrays (`array<T>`): interface and
        // option values are (object page, offset) handle pairs. AIN v12 indexes
        // them as flat `index*2` slots of the page (debug::detail::CDebugFPSGraph@GetText:
        // `PUSH 2; MUL; REFREF`, and ReleaseText resets element i to (-1, 0) at
        // flat index i*2), so the page vector holds 2 words per element and the
        // null element is (-1, 0). Allocating only one zero word per element
        // left m_asText[i] = (0, 0) for every element the constructor did not
        // fill (Rance10 CDebugFPSGraph@CreateText invalid this=6).
        auto pair_elem = [](int32_t t) { return t == T_IFACE || t == T_OPTION; };
        // The page of an `array<ITextParts>` member pre-created by var_init_typed
        // carries a_type = T_STRUCT + struct_type = 365 (the interface's struct
        // entry); the CALLHLL generic bind (`gen`, third operand = 89) is the
        // authoritative element kind. Accept either.
        auto want_pair = [&](Page* pg) -> bool { return pair_elem(gen) || (pg && pair_elem(pg->a_type)); };
        auto elem_span = [&](Page* pg) -> int32_t { return want_pair(pg) ? 2 : 1; };
        if (std::getenv("VG_SYS4_ARDBG") && gen == T_IFACE) {
            static std::set<int> seen;
            if (fno != 0 && fno != 17 && fno != 19 && fno != 6 && seen.insert(fno).second)
                std::fprintf(stderr, "[arr-iface] Array.%s fno=%d not pair-aware\n", fn.c_str(), fno);
        }
        // Argument layout of the 74 overloads: generic value passed as one raw value.
        switch (fno) {
            case 0: {  // Alloc(self, Numof, Numof2, Numof3, Numof4)
                auto pg = ensure(0);
                if (!pg) break;
                int32_t n = A(1);
                int32_t n2 = hargs.size() > 2 ? A(2) : -1;
                if (n < 0) n = 0;
                (void)n2;
                pg->v.clear();
                if (want_pair(pg.get())) {
                    pg->a_type = T_IFACE;  // normalize: 2-slot handle pairs
                    pg->v.assign((size_t)n * 2, 0);
                    for (int32_t k = 0; k < n; k++) pg->v[(size_t)k * 2] = -1;  // null handle pair (-1, 0)
                    if (std::getenv("VG_SYS4_ARDBG"))
                        std::fprintf(stderr, "[arr-iface alloc] slot=%d n=%d atype=%d vsz=%zu\n", A(0), n, pg->a_type, pg->v.size());
                } else {
                    pg->v.resize((size_t)n);
                    for (int32_t k = 0; k < n; k++) pg->v[(size_t)k] = elem_default(pg.get());
                }
                break;
            }
            case 1: {  // Realloc(self, Numof)
                auto pg = ensure(0);
                if (!pg) break;
                int32_t n = A(1);
                if (n < 0) n = 0;
                size_t old = pg->v.size();
                if (want_pair(pg.get())) {
                    pg->a_type = T_IFACE;
                    size_t newn = (size_t)n * 2;
                    pg->v.resize(newn, 0);
                    for (size_t k = old + (old & 1); k + 1 < newn; k += 2) pg->v[k] = -1;
                } else {
                    pg->v.resize((size_t)n);
                    for (size_t k = old; k < (size_t)n; k++) pg->v[k] = elem_default(pg.get());
                }
                break;
            }
            case 2: {  // Realloc(self, Numof, Value)
                auto pg = ensure(0);
                if (!pg) break;
                int32_t n = A(1), val = A(2);
                if (n < 0) n = 0;
                size_t old = pg->v.size();
                if (want_pair(pg.get())) {
                    pg->a_type = T_IFACE;
                    size_t newn = (size_t)n * 2;
                    pg->v.resize(newn, 0);
                    for (size_t k = old + (old & 1); k + 1 < newn; k += 2) pg->v[k] = -1;
                } else {
                    pg->v.resize((size_t)n);
                    for (size_t k = old; k < (size_t)n; k++) pg->v[k] = gen_elem_copy(val, pg->a_type);
                }
                break;
            }
            case 3: {  // Duplicate(self, Src)
                auto dst = ensure(0);
                auto src = ensure_slot(A(1), gen);
                if (!dst || !src) break;
                dst->a_type = src->a_type;
                dst->struct_type = src->struct_type;
                dst->v.clear();
                dst->v.reserve(src->v.size());
                for (int32_t e : src->v) dst->v.push_back(gen_elem_copy(e, src->a_type));
                break;
            }
            case 4:
            case 5: {  // ShallowCopy(self) -> array
                auto src = ensure(0);
                int32_t ns = alloc_slot(1);
                auto dst = std::make_shared<Page>();
                dst->kind = 3;
                dst->rank = 1;
                dst->a_type = src ? src->a_type : gen;
                dst->struct_type = src ? src->struct_type : -1;
                if (src) dst->v = src->v;
                heap[ns].page = dst;
                hret_slot = ns;
                hret_set = true;
                break;
            }
            case 6: {  // Free(self)
                auto pg = ensure(0);
                if (pg) pg->v.clear();
                break;
            }
            case 7: {  // PushBack(self, Value)
                auto pg = ensure(0);
                if (!pg) break;
                pg->v.push_back(gen_elem_copy(A(1), pg->a_type));
                break;
            }
            case 8: {  // PopBack(self)
                auto pg = ensure(0);
                if (pg && !pg->v.empty()) pg->v.pop_back();
                break;
            }
            case 9: {  // EmplaceBack(self) -> ref T
                auto pg = ensure(0);
                if (!pg) { ret_ref(A(0), -1, 0); break; }
                int32_t val = elem_default(pg.get());
                pg->v.push_back(val);
                ret_ref(A(0), (int32_t)pg->v.size() - 1, val);
                break;
            }
            case 10: {  // Concat(self, Src)
                auto dst = ensure(0);
                auto src = ensure_slot(A(1), gen);
                if (!dst || !src) break;
                for (int32_t e : src->v) dst->v.push_back(gen_elem_copy(e, src->a_type));
                break;
            }
            case 11: {  // Insert(self, Index, Value)
                auto pg = ensure(0);
                if (!pg) break;
                int32_t idx = A(1), val = A(2);
                if (idx < 0) idx = 0;
                if (idx > (int32_t)pg->v.size()) idx = (int32_t)pg->v.size();
                pg->v.insert(pg->v.begin() + idx, gen_elem_copy(val, pg->a_type));
                break;
            }
            case 12: {  // Erase(self, Index) -> bool
                auto pg = ensure(0);
                int32_t idx = A(1);
                if (pg && idx >= 0 && idx < (int32_t)pg->v.size()) { pg->v.erase(pg->v.begin() + idx); ret_bool(true); }
                else ret_bool(false);
                break;
            }
            case 13: {  // Erase(self, Func) -> bool
                auto pg = ensure(0);
                int32_t f = A(0 + 1), obj = Aaux(1);
                if (pg) {
                    for (size_t k = 0; k < pg->v.size(); k++) {
                        std::vector<int32_t> out;
                        if (invoke(f, obj, {pg->v[k]}, out) && !out.empty() && out[0]) {
                            pg->v.erase(pg->v.begin() + (long)k);
                            ret_bool(true);
                            return true;
                        }
                    }
                }
                ret_bool(false);
                break;
            }
            case 14: {  // Erase(self, Src) -> bool
                auto pg = ensure(0);
                int32_t s2 = A(1);
                auto src = ensure_slot(s2, gen);
                bool removed = false;
                if (pg && src) {
                    for (size_t k = 0; k < src->v.size(); k++) {
                        for (size_t j = 0; j < pg->v.size(); j++) {
                            if (&pg->v[j] != nullptr && pg->v[j] == src->v[k]) { pg->v.erase(pg->v.begin() + (long)j); removed = true; break; }
                        }
                    }
                }
                ret_bool(removed);
                break;
            }
            case 15: {  // EraseAll(self, Func) -> bool
                auto pg = ensure(0);
                int32_t f = A(1), obj = Aaux(1);
                bool any = false;
                if (pg) {
                    for (size_t k = 0; k < pg->v.size();) {
                        std::vector<int32_t> out;
                        if (invoke(f, obj, {pg->v[k]}, out) && !out.empty() && out[0]) { pg->v.erase(pg->v.begin() + (long)k); any = true; }
                        else k++;
                    }
                }
                ret_bool(any);
                break;
            }
            case 16: {  // Remain(self, Func) -> array
                auto pg = ensure(0);
                int32_t f = A(1), obj = Aaux(1);
                int32_t ns = alloc_slot(1);
                auto dst = std::make_shared<Page>();
                dst->kind = 3;
                dst->rank = 1;
                dst->a_type = pg ? pg->a_type : gen;
                dst->struct_type = pg ? pg->struct_type : -1;
                if (pg) {
                    for (size_t k = 0; k < pg->v.size();) {
                        std::vector<int32_t> out;
                        if (invoke(f, obj, {pg->v[k]}, out) && !out.empty() && out[0]) dst->v.push_back(pg->v[k]);
                        else k++;
                    }
                }
                heap[ns].page = dst;
                hret_slot = ns;
                hret_set = true;
                break;
            }
            case 17: {  // Numof(self)
                Page* pg = page(A(0));
                if (std::getenv("VG_SYS4_ARDBG") && gen == T_IFACE) {
                    static int cnt = 0;
                    if (cnt++ < 12) std::fprintf(stderr, "[arr-iface numof] slot=%d atype=%d vsz=%zu span=%d\n", A(0), pg ? pg->a_type : -1, pg ? pg->v.size() : (size_t)0, elem_span(pg));
                }
                ret_int(pg && pg->kind == 3 ? (int32_t)pg->v.size() / elem_span(pg) : 0);
                break;
            }
            case 18: {  // Numof(self, Func)
                auto pg = ensure(0);
                int32_t f = A(1), obj = Aaux(1);
                int cnt = 0;
                if (pg) {
                    for (size_t k = 0; k < pg->v.size(); k++) {
                        std::vector<int32_t> out;
                        if (invoke(f, obj, {pg->v[k]}, out) && !out.empty() && out[0]) cnt++;
                    }
                }
                ret_int(cnt);
                break;
            }
            case 19: {  // Empty(self)
                Page* pg = page(A(0));
                ret_bool(!pg || pg->kind != 3 || pg->v.empty());
                break;
            }
            case 20: {  // All(self, Func)
                auto pg = ensure(0);
                int32_t f = A(1), obj = Aaux(1);
                bool all = true;
                if (pg) {
                    for (size_t k = 0; k < pg->v.size(); k++) {
                        std::vector<int32_t> out;
                        if (!(invoke(f, obj, {pg->v[k]}, out) && !out.empty() && out[0])) { all = false; break; }
                    }
                }
                ret_bool(all);
                break;
            }
            case 21: {  // Any(self)
                Page* pg = page(A(0));
                ret_bool(pg && pg->kind == 3 && !pg->v.empty());
                break;
            }
            case 22: {  // Any(self, Func)
                auto pg = ensure(0);
                int32_t f = A(1), obj = Aaux(1);
                bool any = false;
                if (pg) {
                    for (size_t k = 0; k < pg->v.size(); k++) {
                        std::vector<int32_t> out;
                        if (invoke(f, obj, {pg->v[k]}, out) && !out.empty() && out[0]) { any = true; break; }
                    }
                }
                ret_bool(any);
                break;
            }
            case 23: {  // Fill(self, Value) -> int
                auto pg = ensure(0);
                if (!pg) { ret_int(0); break; }
                int32_t val = A(1);
                for (size_t k = 0; k < pg->v.size(); k++) pg->v[k] = gen_elem_copy(val, pg->a_type);
                ret_int((int32_t)pg->v.size());
                break;
            }
            case 24: {  // Fill(self, Index, Length, Value) -> int
                auto pg = ensure(0);
                if (!pg) { ret_int(0); break; }
                int32_t i0 = A(1), len = A(2), val = A(3);
                int n = 0;
                if (i0 < 0) { len += i0; i0 = 0; }
                for (int32_t k = i0; k < i0 + len && k < (int32_t)pg->v.size(); k++) { if (k >= 0) { pg->v[(size_t)k] = gen_elem_copy(val, pg->a_type); n++; } }
                ret_int(n);
                break;
            }
            case 25: {  // Copy(self, Src) -> int
                auto dst = ensure(0);
                auto src = ensure_slot(A(1), gen);
                if (!dst || !src) { ret_int(0); break; }
                int n = (int)std::min(dst->v.size(), src->v.size());
                for (int k = 0; k < n; k++) dst->v[(size_t)k] = gen_elem_copy(src->v[(size_t)k], src->a_type);
                ret_int(n);
                break;
            }
            case 26: {  // Copy(self, DestIndex, Src) -> int
                auto dst = ensure(0);
                auto src = ensure_slot(A(2), gen);
                int32_t di = A(1);
                if (!dst || !src) { ret_int(0); break; }
                int n = 0;
                for (size_t k = 0; k < src->v.size() && di + (int32_t)k < (int32_t)dst->v.size(); k++) {
                    if (di + (int32_t)k >= 0) { dst->v[(size_t)(di + (int32_t)k)] = gen_elem_copy(src->v[k], src->a_type); n++; }
                }
                ret_int(n);
                break;
            }
            case 27: {  // Copy(self, Src, SrcIndex, Length) -> int
                auto dst = ensure(0);
                auto src = ensure_slot(A(1), gen);
                int32_t si = A(2), len = A(3);
                if (!dst || !src) { ret_int(0); break; }
                int n = 0;
                for (int32_t k = 0; k < len && si + k < (int32_t)src->v.size() && k < (int32_t)dst->v.size(); k++) {
                    if (si + k >= 0) { dst->v[k] = gen_elem_copy(src->v[(size_t)(si + k)], src->a_type); n++; }
                }
                ret_int(n);
                break;
            }
            case 28: {  // Copy(self, DestIndex, Src, SrcIndex, Length) -> int
                auto dst = ensure(0);
                auto src = ensure_slot(A(2), gen);
                int32_t di = A(1), si = A(3), len = A(4);
                if (!dst || !src) { ret_int(0); break; }
                int n = 0;
                for (int32_t k = 0; k < len && si + k < (int32_t)src->v.size(); k++) {
                    int32_t dj = di + k;
                    if (dj >= 0 && dj < (int32_t)dst->v.size() && si + k >= 0) { dst->v[(size_t)dj] = gen_elem_copy(src->v[(size_t)(si + k)], src->a_type); n++; }
                }
                ret_int(n);
                break;
            }
            case 29: {  // Sort(self, Func)
                auto pg = ensure(0);
                int32_t f = A(1), obj = Aaux(1);
                if (pg && pg->v.size() > 1) {
                    std::stable_sort(pg->v.begin(), pg->v.end(), [&](int32_t a, int32_t b) {
                        std::vector<int32_t> out;
                        if (!invoke(f, obj, {a, b}, out) || out.empty()) return false;
                        return out[0] < 0;
                    });
                }
                hret_slot = A(0);
                hret_set = true;
                break;
            }
            case 30:  // Sort(self)
            case 31:  // AscSort(self)
            case 32:  // DescSort(self)
            case 33:  // QuickSort(self)
            case 34: {  // QuickSort(self, Func)
                auto pg = ensure(0);
                if (pg && pg->v.size() > 1) {
                    if (fno == 34) {
                        int32_t f = A(1), obj = Aaux(1);
                        std::stable_sort(pg->v.begin(), pg->v.end(), [&](int32_t a, int32_t b) {
                            std::vector<int32_t> out;
                            if (!invoke(f, obj, {a, b}, out) || out.empty()) return false;
                            return out[0] < 0;
                        });
                    } else {
                        bool desc = fno == 32;
                        std::stable_sort(pg->v.begin(), pg->v.end(), [&](int32_t a, int32_t b) { return desc ? lt_elem(pg.get(), b, a) : lt_elem(pg.get(), a, b); });
                    }
                }
                if (fno != 33) { hret_slot = A(0); hret_set = true; }
                break;
            }
            case 35: case 37: case 39: case 41: {  // Find variants -> int index (-1)
                auto pg = ensure(0);
                if (!pg) { ret_int(-1); break; }
                int32_t begin = 0, end = (int32_t)pg->v.size();
                if (fno == 37 || fno == 41) { begin = A(1); end = A(2); }
                if (begin < 0) begin = 0;
                if (end > (int32_t)pg->v.size()) end = (int32_t)pg->v.size();
                int found = -1;
                if (fno == 35 || fno == 37) {
                    int32_t sv = (fno == 35) ? A(1) : A(3);
                    for (int32_t k = begin; k < end; k++) if (eq_elem(pg.get(), pg->v[(size_t)k], sv)) { found = k; break; }
                } else if (fno == 39) {
                    int32_t f = A(1), obj = Aaux(1);
                    for (int32_t k = begin; k < end; k++) { std::vector<int32_t> out; if (invoke(f, obj, {pg->v[(size_t)k]}, out) && !out.empty() && out[0]) { found = k; break; } }
                } else {
                    int32_t f = A(3), obj = Aaux(3);
                    for (int32_t k = begin; k < end; k++) { std::vector<int32_t> out; if (invoke(f, obj, {pg->v[(size_t)k]}, out) && !out.empty() && out[0]) { found = k; break; } }
                }
                ret_int(found);
                break;
            }
            case 36: case 38: case 40: case 42: {  // FindLast variants
                auto pg = ensure(0);
                if (!pg) { ret_int(-1); break; }
                int32_t begin = 0, end = (int32_t)pg->v.size();
                if (fno == 38 || fno == 42) { begin = A(1); end = A(2); }
                if (begin < 0) begin = 0;
                if (end > (int32_t)pg->v.size()) end = (int32_t)pg->v.size();
                int found = -1;
                if (fno == 36 || fno == 38) {
                    int32_t sv = (fno == 36) ? A(1) : A(3);
                    for (int32_t k = end - 1; k >= begin; k--) if (eq_elem(pg.get(), pg->v[(size_t)k], sv)) { found = k; break; }
                } else if (fno == 40) {
                    int32_t f = A(1), obj = Aaux(1);
                    for (int32_t k = end - 1; k >= begin; k--) { std::vector<int32_t> out; if (invoke(f, obj, {pg->v[(size_t)k]}, out) && !out.empty() && out[0]) { found = k; break; } }
                } else {
                    int32_t f = A(3), obj = Aaux(3);
                    for (int32_t k = end - 1; k >= begin; k--) { std::vector<int32_t> out; if (invoke(f, obj, {pg->v[(size_t)k]}, out) && !out.empty() && out[0]) { found = k; break; } }
                }
                ret_int(found);
                break;
            }
            case 43: case 45: case 47: {  // LowerBound / UpperBound / BinarySearch (Search)
                auto pg = ensure(0);
                if (!pg) { ret_int(-1); break; }
                int32_t sv = A(1);
                int lo = 0, hi = (int)pg->v.size();
                while (lo < hi) { int mid = (lo + hi) / 2; bool less = fno == 45 ? lt_elem(pg.get(), sv, pg->v[(size_t)mid]) || eq_elem(pg.get(), sv, pg->v[(size_t)mid]) : lt_elem(pg.get(), pg->v[(size_t)mid], sv); if (less) lo = mid + 1; else hi = mid; }
                if (fno == 47) { ret_int(lo < (int)pg->v.size() && eq_elem(pg.get(), pg->v[(size_t)lo], sv) ? lo : -1); }
                else ret_int(lo);
                break;
            }
            case 44: case 46: case 48: {  // *Bound/BinarySearch (Func)
                auto pg = ensure(0);
                if (!pg) { ret_int(-1); break; }
                int32_t f = A(1), obj = Aaux(1);
                int lo = 0, hi = (int)pg->v.size();
                while (lo < hi) {
                    int mid = (lo + hi) / 2;
                    std::vector<int32_t> out;
                    int r = invoke(f, obj, {pg->v[(size_t)mid]}, out) && !out.empty() ? out[0] : 0;
                    bool go_right = fno == 46 ? r <= 0 : r < 0;
                    if (go_right) lo = mid + 1; else hi = mid;
                }
                if (fno == 48) {
                    bool ok = false;
                    if (lo < (int)pg->v.size()) { std::vector<int32_t> out; ok = invoke(f, obj, {pg->v[(size_t)lo]}, out) && !out.empty() && out[0] == 0; }
                    ret_int(ok ? lo : -1);
                } else ret_int(lo);
                break;
            }
            case 49: {  // IsExist(self, Search)
                auto pg = ensure(0);
                bool found = false;
                if (pg) { int32_t sv = A(1); for (auto& e : pg->v) if (eq_elem(pg.get(), e, sv)) { found = true; break; } }
                ret_bool(found);
                break;
            }
            case 50: {  // IsExist(self, Func)
                auto pg = ensure(0);
                int32_t f = A(1), obj = Aaux(1);
                bool found = false;
                if (pg) for (auto& e : pg->v) { std::vector<int32_t> out; if (invoke(f, obj, {e}, out) && !out.empty() && out[0]) { found = true; break; } }
                ret_bool(found);
                break;
            }
            case 51: {  // Where(self, Func) -> array
                auto pg = ensure(0);
                int32_t f = A(1), obj = Aaux(1);
                int32_t ns = alloc_slot(1);
                auto dst = std::make_shared<Page>();
                dst->kind = 3;
                dst->rank = 1;
                dst->a_type = pg ? pg->a_type : gen;
                dst->struct_type = pg ? pg->struct_type : -1;
                if (pg) for (auto& e : pg->v) { std::vector<int32_t> out; if (invoke(f, obj, {e}, out) && !out.empty() && out[0]) dst->v.push_back(e); }
                heap[ns].page = dst;
                hret_slot = ns;
                hret_set = true;
                break;
            }
            case 52: {  // Reverse(self)
                auto pg = ensure(0);
                if (pg) std::reverse(pg->v.begin(), pg->v.end());
                break;
            }
            case 53: {  // Shuffle(self, Seed)
                auto pg = ensure(0);
                if (pg && pg->v.size() > 1) {
                    uint64_t sd = (uint64_t)(uint32_t)A(1);
                    if (sd == 0) sd = 0x9E3779B97F4A7C15ull;
                    for (size_t k = pg->v.size() - 1; k > 0; k--) {
                        sd ^= sd >> 12; sd ^= sd << 25; sd ^= sd >> 27;
                        size_t j = (size_t)((sd * 2685821657736338717ull) % (k + 1));
                        std::swap(pg->v[k], pg->v[j]);
                    }
                }
                break;
            }
            case 54: case 55: {  // Unique(self[, Func])
                auto pg = ensure(0);
                if (!pg) break;
                int32_t f = fno == 55 ? A(1) : -1, obj = Aaux(1);
                std::vector<int32_t> outv;
                for (auto& e : pg->v) {
                    bool dup = false;
                    for (auto& p : outv) {
                        if (f < 0) { if (eq_elem(pg.get(), e, p)) { dup = true; break; } }
                        else { std::vector<int32_t> o2; if (invoke(f, obj, {e, p}, o2) && !o2.empty() && o2[0]) { dup = true; break; } }
                    }
                    if (!dup) outv.push_back(e);
                }
                pg->v.swap(outv);
                break;
            }
            case 56: case 57: {  // At(self, Index) -> ref T
                auto pg = ensure(0);
                int32_t idx = A(1);
                if (pg && idx >= 0 && idx < (int32_t)pg->v.size()) ret_ref(A(0), idx, pg->v[(size_t)idx]);
                else ret_ref(A(0), -1, 0);
                break;
            }
            case 58: case 59: case 60: case 61: {  // First(self[, Func]) -> ref T
                auto pg = ensure(0);
                int32_t f = (fno == 60 || fno == 61) ? A(1) : -1, obj = Aaux(1);
                int found = -1;
                if (pg) {
                    for (size_t k = 0; k < pg->v.size(); k++) {
                        if (f < 0) { found = (int)k; break; }
                        std::vector<int32_t> out; if (invoke(f, obj, {pg->v[k]}, out) && !out.empty() && out[0]) { found = (int)k; break; }
                    }
                }
                ret_ref(A(0), found, found >= 0 ? pg->v[(size_t)found] : 0);
                break;
            }
            case 62: case 63: case 64: case 65: {  // Last(self[, Func]) -> ref T
                auto pg = ensure(0);
                int32_t f = (fno == 64 || fno == 65) ? A(1) : -1, obj = Aaux(1);
                int found = -1;
                if (pg) {
                    for (int k = (int)pg->v.size() - 1; k >= 0; k--) {
                        if (f < 0) { found = k; break; }
                        std::vector<int32_t> out; if (invoke(f, obj, {pg->v[(size_t)k]}, out) && !out.empty() && out[0]) { found = k; break; }
                    }
                }
                ret_ref(A(0), found, found >= 0 ? pg->v[(size_t)found] : 0);
                break;
            }
            case 66: case 68: case 70: case 72: {  // Min/Max (Compare) → ref T
                auto pg = ensure(0);
                int32_t f = (fno == 68 || fno == 72) ? A(1) : -1, obj = Aaux(1);
                bool is_max = fno == 70 || fno == 72;
                int best = -1;
                if (pg) {
                    for (size_t k = 0; k < pg->v.size(); k++) {
                        if (best < 0) { best = (int)k; continue; }
                        bool take = false;
                        if (f < 0) take = is_max ? lt_elem(pg.get(), pg->v[(size_t)best], pg->v[k]) : lt_elem(pg.get(), pg->v[k], pg->v[(size_t)best]);
                        else { std::vector<int32_t> out; int r = invoke(f, obj, {pg->v[k], pg->v[(size_t)best]}, out) && !out.empty() ? out[0] : 0; take = is_max ? r > 0 : r < 0; }
                        if (take) best = (int)k;
                    }
                }
                ret_ref(A(0), best, best >= 0 ? pg->v[(size_t)best] : 0);
                break;
            }
            case 67: case 69: case 71: case 73: {  // Min/Max with only min/max no ref callback variants
                auto pg = ensure(0);
                bool is_max = fno == 71 || fno == 73;
                int best = -1;
                if (pg) for (size_t k = 0; k < pg->v.size(); k++) {
                    if (best < 0) { best = (int)k; continue; }
                    bool take = is_max ? lt_elem(pg.get(), pg->v[(size_t)best], pg->v[k]) : lt_elem(pg.get(), pg->v[k], pg->v[(size_t)best]);
                    if (take) best = (int)k;
                }
                ret_ref(A(0), best, best >= 0 ? pg->v[(size_t)best] : 0);
                break;
            }
            default:
                return false;
        }
        return true;
    }

    // ------------------------------------------------------------ String
    if (lib == "String") {
        const std::string& enc = encoding;
        auto self_s = [&]() -> std::string { return str(A(0)); };
        auto arg_s = [&](int i) -> std::string { return A(i) >= 0 && A(i) < (int32_t)heap.size() && heap[(size_t)A(i)].str ? heap[(size_t)A(i)].str->s : std::string(); };
        auto ret_native = [&](const std::string& native) { hret_type = T_STRING; hret_str = native; hret_set = true; };
        auto self_mut = [&](const std::string& v) { if (A(0) > 0 && A(0) < (int32_t)heap.size() && heap[(size_t)A(0)].str) heap[(size_t)A(0)].str->s = v; };
        switch (fno) {
            case 0: {  // Int
                std::string u = decode_native(self_s());
                ret_int(std::atoi(u.c_str()));
                break;
            }
            case 1: {  // Float
                std::string u = decode_native(self_s());
                ret_float((float)std::atof(u.c_str()));
                break;
            }
            case 2: {  // Length (characters)
                ret_int(v11_char_len(self_s(), enc));
                break;
            }
            case 3: {  // LengthByte
                ret_int((int32_t)self_s().size());
                break;
            }
            case 4: {  // Empty
                ret_bool(self_s().empty());
                break;
            }
            case 5: {  // PushBack(self, Chara)
                std::string sv = self_s();
                int32_t cp = A(1);
                std::string u = decode_native(sv);
                // append UTF-8 encoding of code point cp
                std::string nu = u;
                uint32_t c = (uint32_t)cp;
                if (c < 0x80) nu.push_back((char)c);
                else if (c < 0x800) { nu.push_back((char)(0xC0 | (c >> 6))); nu.push_back((char)(0x80 | (c & 0x3F))); }
                else if (c < 0x10000) { nu.push_back((char)(0xE0 | (c >> 12))); nu.push_back((char)(0x80 | ((c >> 6) & 0x3F))); nu.push_back((char)(0x80 | (c & 0x3F))); }
                else { nu.push_back((char)(0xF0 | (c >> 18))); nu.push_back((char)(0x80 | ((c >> 12) & 0x3F))); nu.push_back((char)(0x80 | ((c >> 6) & 0x3F))); nu.push_back((char)(0x80 | (c & 0x3F))); }
                self_mut(sys4_from_utf8(nu, enc));
                break;
            }
            case 6: {  // PopBack(self)
                std::string sv = self_s();
                if (!sv.empty()) {
                    int n = v11_char_len(sv, enc);
                    self_mut(sv.substr(0, v11_byte_off(sv, enc, n - 1)));
                }
                break;
            }
            case 7: {  // Erase(self, Index, Length)
                std::string sv = self_s();
                int idx = A(1), len = A(2);
                size_t a = v11_byte_off(sv, enc, idx), b = v11_byte_off(sv, enc, idx + len);
                if (a < sv.size()) self_mut(sv.substr(0, a) + sv.substr(std::min(b, sv.size())));
                break;
            }
            case 8: {  // Insert(self, Index, Text)
                std::string sv = self_s();
                size_t a = v11_byte_off(sv, enc, A(1));
                if (a > sv.size()) a = sv.size();
                self_mut(sv.substr(0, a) + arg_s(2) + sv.substr(a));
                break;
            }
            case 9: {  // Find(self, Key)
                const std::string sv = self_s();
                const std::string key = arg_s(1);
                size_t p = sv.find(key);
                ret_int(p == std::string::npos ? -1 : v11_char_index(sv, enc, p));
                break;
            }
            case 10: {  // FindLast(self, Key)
                const std::string sv = self_s();
                const std::string key = arg_s(1);
                size_t p = sv.rfind(key);
                ret_int(p == std::string::npos ? -1 : v11_char_index(sv, enc, p));
                break;
            }
            case 11: {  // Contains
                ret_bool(self_s().find(arg_s(1)) != std::string::npos);
                break;
            }
            case 12: {  // StartsWith
                const std::string sv = self_s(), t = arg_s(1);
                ret_bool(sv.size() >= t.size() && sv.compare(0, t.size(), t) == 0);
                break;
            }
            case 13: {  // EndsWith
                const std::string sv = self_s(), t = arg_s(1);
                ret_bool(sv.size() >= t.size() && sv.compare(sv.size() - t.size(), t.size(), t) == 0);
                break;
            }
            case 19: {  // Replace(self, Key, Replacer)
                const std::string sv = self_s(), key = arg_s(1), rep = arg_s(2);
                std::string out;
                if (key.empty()) out = sv;
                else {
                    size_t pos = 0;
                    for (;;) {
                        size_t p = sv.find(key, pos);
                        if (p == std::string::npos) { out += sv.substr(pos); break; }
                        out += sv.substr(pos, p - pos) + rep;
                        pos = p + key.size();
                    }
                }
                ret_native(out);
                break;
            }
            case 21: {  // GetPart(self, Index)
                const std::string sv = self_s();
                size_t a = v11_byte_off(sv, enc, A(1));
                ret_native(a < sv.size() ? sv.substr(a) : std::string());
                break;
            }
            case 22: {  // GetPart(self, Index, Length)
                const std::string sv = self_s();
                size_t a = v11_byte_off(sv, enc, A(1)), b = v11_byte_off(sv, enc, A(1) + A(2));
                if (a >= sv.size()) ret_native(std::string());
                else ret_native(sv.substr(a, std::min(b, sv.size()) - a));
                break;
            }
            case 27: {  // ToLower
                std::string sv = self_s();
                for (char& ch : sv) if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
                ret_native(sv);
                break;
            }
            case 28: {  // ToUpper
                std::string sv = self_s();
                for (char& ch : sv) if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
                ret_native(sv);
                break;
            }
            case 29: {  // Trim
                std::string sv = self_s();
                const char* ws = " \t\r\n";
                size_t a = sv.find_first_not_of(ws), b = sv.find_last_not_of(ws);
                ret_native(a == std::string::npos ? std::string() : sv.substr(a, b - a + 1));
                break;
            }
            case 30: {  // Trim(CharList)
                std::string sv = self_s(), cs = arg_s(1);
                if (cs.empty()) { ret_native(sv); break; }
                std::vector<std::string> chars;
                for (size_t i = 0; i < cs.size();) { size_t w = v11_char_width(enc, (unsigned char)cs[i]); if (i + w > cs.size()) w = 1; chars.push_back(cs.substr(i, w)); i += w; }
                size_t a = 0, b = sv.size();
                bool changed = true;
                while (changed && a < b) {
                    changed = false;
                    for (auto& c : chars) {
                        if (a + c.size() <= b && sv.compare(a, c.size(), c) == 0) { a += c.size(); changed = true; break; }
                    }
                }
                changed = true;
                while (changed && a < b) {
                    changed = false;
                    for (auto& c : chars) {
                        if (b >= a + c.size() && sv.compare(b - c.size(), c.size(), c) == 0) { b -= c.size(); changed = true; break; }
                    }
                }
                ret_native(sv.substr(a, b - a));
                break;
            }
            case 31: {  // TrimStart(self)
                std::string sv = self_s();
                size_t a = sv.find_first_not_of(" \t\r\n");
                ret_native(a == std::string::npos ? std::string() : sv.substr(a));
                break;
            }
            case 32:   // TrimStart(self, CharList)
            case 34: {  // TrimEnd(self, CharList)
                std::string sv = self_s(), cs = arg_s(1);
                std::vector<std::string> chars;
                for (size_t i = 0; i < cs.size();) { size_t w = v11_char_width(enc, (unsigned char)cs[i]); if (i + w > cs.size()) w = 1; chars.push_back(cs.substr(i, w)); i += w; }
                size_t a = 0, b = sv.size();
                bool changed = true;
                if (fno == 32) {
                    while (changed && a < b) { changed = false; for (auto& c : chars) if (a + c.size() <= b && sv.compare(a, c.size(), c) == 0) { a += c.size(); changed = true; break; } }
                } else {
                    while (changed && a < b) { changed = false; for (auto& c : chars) if (b >= a + c.size() && sv.compare(b - c.size(), c.size(), c) == 0) { b -= c.size(); changed = true; break; } }
                }
                ret_native(sv.substr(a, b - a));
                break;
            }
            case 33: {  // TrimEnd(self)
                std::string sv = self_s();
                size_t b = sv.find_last_not_of(" \t\r\n");
                ret_native(b == std::string::npos ? std::string() : sv.substr(0, b + 1));
                break;
            }
            default:
                return false;
        }
        return true;
    }
    // ------------------------------------------------------------ AIN v11+ runtime glue
    if (lib == "system") {
        if (fn == "GetTime") {
            static const auto t0 = std::chrono::steady_clock::now();
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            ret_int((int32_t)(ms & 0x7fffffff));
            return true;
        }
        if (fn == "ExistSaveFile" || fn == "DeleteSaveFile" || fn == "CopySaveFile") { ret_bool(false); return true; }
        if (fn == "GetSaveFolderName") { ret_string("SaveData"); return true; }
        if (fn == "GetGameName") { ret_string(game_name); return true; }
        if (fn == "Output") { hret_type = T_STRING; hret_str = hargs.empty() ? std::string() : hraw(0); hret_set = true; return true; }
        if (fn == "GetFuncStackName") {
            int idx = hargs.empty() ? 0 : hint(0);
            int fno = -1;
            if (idx >= 0 && (size_t)idx < call_stack.size()) fno = call_stack[call_stack.size() - 1 - (size_t)idx].fno;
            std::string nm = (fno >= 0 && fno < (int32_t)ain.funcs.size()) ? ain.funcs[(size_t)fno].name : std::string();
            hret_type = T_STRING; hret_str = nm; hret_set = true;
            return true;
        }
        if (fn == "GroupSave" || fn == "GroupLoad") { ret_bool(true); return true; }
        if (fn == "ExistFunc") { ret_bool(ain.func_index.count(hutf8(0)) != 0); return true; }
        if (fn == "IsDebugMode") { ret_bool(false); return true; }
        if (fn == "Sleep" || fn == "Peek" || fn == "Reset") { ret_void(); return true; }
        return false;
    }
    if (lib == "Delegate") {
        // self:67 = delegate variable slot; Func:95 = (aux=object/env page, raw=function index)
        if (fn == "Numof") { Page* p = page(A(0)); ret_int(p && p->kind == 4 ? (int)(p->v.size() / 3) : 0); return true; }
        if (fn == "Empty") { Page* p = page(A(0)); ret_bool(!p || p->kind != 4 || p->v.empty()); return true; }
        if (fn == "Exist") {
            Page* p = page(A(0)); int fno = A(1), obj = Aaux(1); bool found = false;
            if (p && p->kind == 4) for (size_t k = 0; k + 2 < p->v.size(); k += 3) if (p->v[k] == obj && p->v[k + 1] == fno) { found = true; break; }
            ret_bool(found); return true;
        }
        if (fn == "Clear") {
            int32_t s = A(0);
            if (vs(s)) { heap[s].page = std::make_shared<Page>(); heap[s].page->kind = 4; }
            ret_void(); return true;
        }
        if (fn == "Set" || fn == "Add") {
            int32_t self = A(0); int fno = A(1), obj = Aaux(1);
            Page* pg = page(self);
            if (!pg && vs(self)) { heap[self].page = std::make_shared<Page>(); heap[self].page->kind = 4; pg = heap[self].page.get(); }
            if (pg) {
                if (pg->kind != 4) pg->kind = 4;
                if (fn == "Set") pg->v.clear();
                bool dup = false;
                for (size_t k = 0; k + 2 < pg->v.size(); k += 3) if (pg->v[k] == obj && pg->v[k + 1] == fno) dup = true;
                if (!dup) pg->v.insert(pg->v.end(), {obj, fno, 0});
            }
            ret_void(); return true;
        }
        if (fn == "Erase") {
            Page* pg = page(A(0)); int fno = A(1), obj = Aaux(1);
            if (pg && pg->kind == 4) for (size_t k = 0; k + 2 < pg->v.size(); k += 3) if (pg->v[k] == obj && pg->v[k + 1] == fno) { pg->v.erase(pg->v.begin() + (long)k, pg->v.begin() + (long)k + 3); break; }
            ret_void(); return true;
        }
        return false;
    }
    if (lib == "CrayfishLogViewer") {
        if (fn == "OpenViewer" || fn == "IsOpenedViewer" || fn == "AddText" || fn == "ClearText") { ret_bool(false); return true; }
        if (fn == "CloseViewer") { ret_bool(true); return true; }
        ret_void(); return true;
    }
    if (lib == "SystemService") {
        if (fn == "GetGameVersionByText") {
            // Rance10's main() validates the returned version text by slicing fixed
            // character positions (2..4/10..14/22..26 = "sdf"/"f29fo"/"sdhf1", and
            // matching digits at 6/29 and 18/31). Serve a text satisfying that format.
            ret_raw_string("Vesdf 1   f29fo   0   sdhf1  1 0");
            return true;
        }
        if (fn == "GetGameViewScaleRate") { ret_float(1.0f); return true; }
        if (fn == "GetViewWidth") { ret_int(gfx ? gfx->width : 800); return true; }
        if (fn == "GetViewHeight") { ret_int(gfx ? gfx->height : 600); return true; }
        if (fn == "ShowWaitMessage") { ret_void(); return true; }
        if (fn == "SetAndroidViewKeepScreen") { ret_void(); return true; }
        if (fn == "GameVariable_IsExist") { ret_bool(false); return true; }
        return false;
    }
    if (lib == "Sys43VM") {
        if (fn == "GetFunctionNameList" || fn == "WriteGroupSaveComment" || fn == "ReadGroupSaveComment") { ret_bool(false); return true; }
        if (fn == "BeginProfiler" || fn == "EndProfiler") { ret_bool(true); return true; }
        if (fn == "GetActualNumofPage") { ret_int(1); return true; }
        if (fn == "GetActualMemorySize") { ret_int(64 * 1024 * 1024); return true; }
        return false;
    }
    // ------------------------------------------------------------ PartsEngine (partial, Rance10 GUI)
    if (lib == "PartsEngine") {
        // Message queue: empty by default so the AIN message pump exits its loop.
        if (fn == "PopMessage" || fn == "ReleaseMessage") { ret_void(); return true; }
        if (fn == "GetMessageType") { ret_int(-1); return true; }
        if (fn == "GetMessagePartsNumber") { ret_int(0); return true; }
        if (fn == "GetMessageDelegateIndex" || fn == "GetDelegateIndex") { ret_int(-1); return true; }
        if (fn == "GetMessageVariableCount") { ret_int(0); return true; }
        if (fn == "GetMessageVariableType" || fn == "GetMessageVariableInt" || fn == "GetMessageVariableBool") { ret_int(0); return true; }
        if (fn == "GetMessageVariableFloat") { ret_float(0.0f); return true; }
        if (fn == "GetMessageVariableString") { ret_string(""); return true; }
        if (fn == "GetFreeNumber") { static int32_t next_num = 1; ret_int(next_num++); return true; }
        if (fn == "IsExist") { ret_bool(false); return true; }
        if (fn == "GetActiveController" || fn == "GetActiveParts") { ret_int(0); return true; }
        if (fn == "GetControllerLength") { ret_int(1); return true; }
        if (fn == "GetControllerID") { ret_int(hint(0) == 0 ? 0 : -1); return true; }
        if (fn == "GetControllerIndex") { ret_int(hint(0) == 0 ? 0 : -1); return true; }
        if (fn == "AddController") { ret_int(0); return true; }
        if (fn == "SetActiveController") { ret_void(); return true; }
        // Parts construction process (Rance10): fall through to the shared
        // PartsEngine implementation in hll_impl (which strips "Parts_"):
        //   AddPartsConstructionProcess / BuildPartsConstructionProcess /
        //   ClearPartsConstructionProcess
        // The old stubs here queued nothing and never built a texture, so every
        // System4.3 part stayed an empty 0x0 sprite (0% nonblack at 600f..3000f).
        if (fn == "GetComponentType") { ret_int(0); return true; }
        if (fn == "GetComponentPosX" || fn == "GetComponentPosY") { ret_float(0.0f); return true; }
        if (fn == "GetComponentPosZ") { ret_int(0); return true; }
        if (fn == "Parts_GetPartsWidth" || fn == "Parts_GetPartsHeight") { ret_int(0); return true; }
        if (fn == "Parts_GetPartsSize") { return true; }
        if (fn == "GetComponentAlpha") { ret_int(255); return true; }
        if (fn == "IsComponentShow") { ret_bool(true); return true; }
        if (fn == "GetComponentMulColorR" || fn == "GetComponentMulColorG" || fn == "GetComponentMulColorB") { ret_int(255); return true; }
        if (fn == "GetComponentAddColorR" || fn == "GetComponentAddColorG" || fn == "GetComponentAddColorB") { ret_int(0); return true; }
        if (fn == "GetButtonText" || fn == "GetCheckBoxText" || fn == "GetTextBoxText" || fn == "GetComboBoxText" || fn == "GetMultiTextBoxText" || fn == "GetMessageWindowText") { ret_string(""); return true; }
        if (fn == "GetComment") { ret_string(""); return true; }
        if (fn == "GetPartsComment") { ret_string(""); return true; }
        if (fn == "GetNodeNameCount" || fn == "GetEXNameCount" || fn == "NumofActivityParts") { ret_int(0); return true; }
        if (fn == "IsExistActivity") { ret_bool(false); return true; }
        if (fn == "GetActivityPartsNumber" || fn == "GetActivityEXID") { ret_int(-1); return true; }
        if (fn == "ReadActivityFile" || fn == "WriteActivityFile" || fn == "IsExistActivityFile") { ret_bool(false); return true; }
        if (fn == "UpdateComponent" || fn == "UpdateMatrix" || fn == "BeginInput" || fn == "EndInput") { ret_void(); return true; }
        if (fn == "GetClickNumber") { ret_int(0); return true; }
        if (fn == "GetClickMissSoundName") { ret_string(""); return true; }
        // Unknown PartsEngine entry: return a zero/false default rather than relying
        // on the generic fallback (keeps HLL-miss list meaningful for the report).
        return false;
    }
    (void)Aaux;
    (void)fn;
    return false;
}

}  // namespace sys4
}  // namespace vgemu
