// VGEmu — System4 (AI2) engine test harness
// Commands:
//   harness_sys4 probe <dir>
//   harness_sys4 info <dir>
//   harness_sys4 list <dir> [substr]
//   harness_sys4 extract <dir> <name> <outfile>
//   harness_sys4 run <dir> [--frames=N] [--auto] [--trace] [--insn-limit=N]
//                         [--shot=frame:path.png] [--click=frame:x:y] [--key=frame:action]
//                         [--maxhll=N] [--missing=N] [--quiet]
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "../third_party/miniz.h"
#include "vgemu/engine.h"
#include "vgemu/fsutil.h"
#include "vgemu/sys4.h"
#include "vgemu/zip.h"
#include "vgemu/sys4_internal.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

using namespace vgemu;
using namespace vgemu::sys4;

// ---------------------------------------------------------------- PNG writer
static uint32_t crc32_calc(const uint8_t* d, size_t n) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? 0xedb88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        init = true;
    }
    uint32_t c = 0xffffffffu;
    for (size_t i = 0; i < n; i++) c = table[(c ^ d[i]) & 0xff] ^ (c >> 8);
    return c ^ 0xffffffffu;
}
static void put_be32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back((uint8_t)(x >> 24));
    v.push_back((uint8_t)(x >> 16));
    v.push_back((uint8_t)(x >> 8));
    v.push_back((uint8_t)x);
}
static bool write_png(const std::string& path, const Frame& f) {
    int w = f.width, h = f.height;
    if (w <= 0 || h <= 0 || f.rgba.size() < (size_t)w * h * 4) return false;
    std::vector<uint8_t> raw;
    raw.reserve((size_t)h * (w * 4 + 1));
    for (int y = 0; y < h; y++) {
        raw.push_back(0);
        const uint8_t* row = f.rgba.data() + (size_t)y * w * 4;
        raw.insert(raw.end(), row, row + w * 4);
    }
    mz_ulong clen = mz_compressBound((mz_ulong)raw.size());
    std::vector<uint8_t> comp(clen);
    if (mz_compress(comp.data(), &clen, raw.data(), (mz_ulong)raw.size()) != MZ_OK) return false;
    comp.resize(clen);
    std::vector<uint8_t> out = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    auto chunk = [&](const char* type, const std::vector<uint8_t>& data) {
        put_be32(out, (uint32_t)data.size());
        size_t start = out.size();
        out.insert(out.end(), type, type + 4);
        out.insert(out.end(), data.begin(), data.end());
        uint32_t crc = crc32_calc(out.data() + start, out.size() - start);
        put_be32(out, crc);
    };
    std::vector<uint8_t> ihdr;
    put_be32(ihdr, (uint32_t)w);
    put_be32(ihdr, (uint32_t)h);
    ihdr.push_back(8);
    ihdr.push_back(6);
    ihdr.push_back(0);
    ihdr.push_back(0);
    ihdr.push_back(0);
    chunk("IHDR", ihdr);
    chunk("IDAT", comp);
    chunk("IEND", {});
    return write_file_utf8(path, out.data(), out.size());
}

// ---------------------------------------------------------------- GDI glyph raster (desktop only)
static SoftGlyphRaster make_glyph_raster() {
#ifdef _WIN32
    struct GdiState {
        HDC dc = nullptr;
        HFONT font = nullptr;
        HBITMAP bmp = nullptr;
        void* bits = nullptr;
        int size = -1, w = 0, h = 0;
    };
    static GdiState st;
    return [](uint32_t cp, int size, SoftGlyph& out) -> bool {
        if (cp == 0 || cp > 0xFFFF) return false;
        if (!st.dc) st.dc = CreateCompatibleDC(nullptr);
        if (st.size != size || !st.bmp) {
            if (st.bmp) { DeleteObject(st.bmp); st.bmp = nullptr; }
            if (st.font) { DeleteObject(st.font); st.font = nullptr; }
            const wchar_t* faces[] = {L"Microsoft YaHei", L"SimHei", L"MS Gothic", L"SimSun"};
            for (const wchar_t* face : faces) {
                st.font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                      OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, face);
                if (st.font) break;
            }
            int tm_h = size;
            if (st.font) {
                TEXTMETRICW tm{};
                HGDIOBJ of = SelectObject(st.dc, st.font);
                GetTextMetricsW(st.dc, &tm);
                SelectObject(st.dc, of);
                if (tm.tmHeight > tm_h) tm_h = tm.tmHeight;
            }
            st.w = size + 4;
            st.h = tm_h + 4;
            BITMAPINFO bi;
            std::memset(&bi, 0, sizeof(bi));
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = st.w;
            bi.bmiHeader.biHeight = -st.h;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            st.bmp = CreateDIBSection(st.dc, &bi, DIB_RGB_COLORS, &st.bits, nullptr, 0);
            st.size = size;
        }
        if (!st.bmp) return false;
        wchar_t wc[2] = {(wchar_t)cp, 0};
        HGDIOBJ oldbmp = SelectObject(st.dc, st.bmp);
        HGDIOBJ oldfont = SelectObject(st.dc, st.font);
        RECT rc = {0, 0, st.w, st.h};
        HBRUSH black = (HBRUSH)GetStockObject(BLACK_BRUSH);
        FillRect(st.dc, &rc, black);
        SetBkMode(st.dc, TRANSPARENT);
        SetTextColor(st.dc, RGB(255, 255, 255));
        TextOutW(st.dc, 2, 2, wc, 1);
        GdiFlush();
        out.width = st.w;
        out.height = st.h;
        out.alpha.assign((size_t)st.w * (size_t)st.h, 0);
        const uint8_t* px = (const uint8_t*)st.bits;
        for (int i = 0; i < st.w * st.h; ++i) out.alpha[(size_t)i] = px[i * 4 + 1];
        SelectObject(st.dc, oldfont);
        SelectObject(st.dc, oldbmp);
        return true;
    };
#else
    return SoftGlyphRaster();
#endif
}

// ---------------------------------------------------------------- commands
static int cmd_probe(const std::string& dir) {
    auto ids = EngineRegistry::instance().ids();
    std::vector<std::pair<int, std::string>> ps;
    GameSource src = make_dir_source(dir);
    for (const auto& id : ids) {
        auto eng = EngineRegistry::instance().create(id);
        if (!eng) continue;
        int sc = eng->probe(src);
        if (sc > 0) ps.push_back({sc, id});
        std::printf("probe %-8s = %d (%s)\n", id.c_str(), sc, eng->display_name());
    }
    std::sort(ps.begin(), ps.end(), [](auto& a, auto& b) { return a.first > b.first; });
    std::printf("chosen: %s (%d)\n", ps.empty() ? "none" : ps[0].second.c_str(), ps.empty() ? 0 : ps[0].first);
    return 0;
}

static bool load_ain_from_dir(const std::string& dir, Ain& a, std::string& name, std::string& enc, std::string* err) {
    std::vector<DirEntry> ents;
    if (!list_dir_utf8(dir, ents)) { if (err) *err = "cannot list dir"; return false; }
    // Collect candidates, honouring CodeName from AliceStart.ini / System40.ini first.
    std::vector<std::string> names;
    for (const auto& e : ents) {
        if (e.is_dir) continue;
        std::string low = e.name;
        for (char& c : low) c = (char)std::tolower((unsigned char)c);
        if (low.size() < 5 || low.compare(low.size() - 4, 4, ".ain") != 0) continue;
        if (low.find("back") != std::string::npos || low.find("beifen") != std::string::npos) continue;
        names.push_back(e.name);
    }
    std::string pref;
    for (const char* want : {"system40.ini", "alicestart.ini"}) {
        for (const auto& e : ents) {
            if (e.is_dir) continue;
            std::string low = e.name;
            for (char& c : low) c = (char)std::tolower((unsigned char)c);
            if (low != want) continue;
            std::vector<uint8_t> raw;
            if (!read_file_utf8(dir + "/" + e.name, raw)) continue;
            std::string txt((const char*)raw.data(), raw.size());
            size_t pos = 0;
            while (pos < txt.size()) {
                size_t nl = txt.find_first_of("\r\n", pos);
                std::string line = txt.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
                pos = nl == std::string::npos ? txt.size() : nl + 1;
                size_t eq = line.find('=');
                if (eq == std::string::npos) continue;
                std::string key = line.substr(0, eq);
                while (!key.empty() && (key.front() == ' ' || key.front() == '\t')) key.erase(key.begin());
                while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.pop_back();
                for (char& c : key) c = (char)std::tolower((unsigned char)c);
                if (key != "codename") continue;
                std::string val = line.substr(eq + 1);
                while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.erase(val.begin());
                while (!val.empty() && (val.back() == ' ' || val.back() == '\t' || val.back() == '\r')) val.pop_back();
                if (val.size() >= 2 && val.front() == '"' && val.back() == '"') val = val.substr(1, val.size() - 2);
                if (!val.empty()) pref = is_valid_utf8(val) ? val : sys4_to_utf8(val, "cp932");
            }
        }
        if (!pref.empty()) break;
    }
    if (!pref.empty()) names.insert(names.begin(), pref);
    for (const auto& nm : names) {
        std::vector<uint8_t> raw, plain;
        if (!read_file_utf8(dir + "/" + nm, raw)) continue;
        if (!ain_decode_container(raw, plain, nullptr)) continue;
        Ain tmp;
        if (ain_parse(plain, tmp, nullptr) || !tmp.code.empty()) {
            a = std::move(tmp);
            name = nm;
            enc = ain_detect_encoding(a);
            return true;
        }
    }
    if (err) *err = "no parsable ain";
    return false;
}

static int32_t hin_arg(const std::vector<uint8_t>& code, uint32_t pc, int n) {
    int32_t v = 0;
    size_t off = (size_t)pc + 2 + (size_t)n * 4;
    if (off + 4 <= code.size()) std::memcpy(&v, code.data() + off, 4);
    return v;
}

static int cmd_disasm(const std::string& dir, const std::string& sub, int max_funcs) {
    Ain a;
    std::string name, enc, err;
    if (!load_ain_from_dir(dir, a, name, enc, &err)) {
        std::printf("disasm: %s (%s)\n", err.c_str(), dir.c_str());
        return 1;
    }
    int shown = 0;
    bool by_index = sub.size() > 1 && sub[0] == '#';
    long want = by_index ? std::atol(sub.c_str() + 1) : -1;
    for (size_t fi = 0; fi < a.funcs.size() && shown < max_funcs; fi++) {
        const Function& f = a.funcs[fi];
        if (f.is_label) continue;
        if (by_index ? (long)fi != want : f.name.find(sub) == std::string::npos) continue;
        shown++;
        std::printf("=== func #%zu %s addr=%u args=%d vars=%d ret.type=%d\n", fi, f.name.c_str(), f.address, f.nr_args, f.nr_vars, f.ret.data);
        for (int v = 0; v < (int)f.vars.size(); v++) {
            const Var& vr = f.vars[v];
            std::printf("  var[%d] %s type=%d(dt=%d) init=%d/%d/%s\n", v, vr.name.c_str(), vr.type.data, vr.type.struc, vr.has_init, vr.init_i, vr.init_s.c_str());
        }
        // find end address: next function/label address greater than this
        uint32_t end = (uint32_t)a.code.size();
        for (const auto& g : a.funcs) {
            if (g.address > f.address && g.address < end) end = g.address;
        }
        for (uint32_t pc = f.address; pc + 2 <= end && pc + 2 <= a.code.size();) {
            uint16_t op = 0;
            std::memcpy(&op, a.code.data() + pc, 2);
            int n = op < kOpCount ? kOpNargs[op] : 0;
            if (a.version >= 11) { if (op == OP_CALLHLL) n = 3; else if (op == OP_NEW) n = 2; else if (op == OP_S_MOD || op == OP_OBJSWAP || op == OP_DG_STR_TO_METHOD) n = 1; }
            std::printf("  %6u: op=%04x n=%d", pc, op, n);
            for (int k = 0; k < n && k < 4; k++) {
                int32_t x = hin_arg(a.code, pc, k);
                std::printf(" %d", x);
                if (op == OP_CALLHLL && k == 0 && x >= 0 && x < (int)a.libs.size()) std::printf("[%s]", a.libs[x].name.c_str());
                if (op == OP_CALLHLL && k == 1 && n >= 2) {
                    int32_t lb = hin_arg(a.code, pc, 0);
                    if (lb >= 0 && lb < (int)a.libs.size() && x >= 0 && x < (int)a.libs[lb].funcs.size())
                        std::printf("[%s]", a.libs[lb].funcs[x].name.c_str());
                }
                if ((op == OP_CALLFUNC || op == OP_CALLMETHOD || op == OP_SWITCH || op == OP_STRSWITCH) && k == 0 && x >= 0 && x < (int)a.funcs.size())
                    std::printf("[%s]", a.funcs[x].name.c_str());
                if ((op == OP_JUMP || op == OP_IFZ || op == OP_IFNZ) && k == 0) {
                    // jump target is usually a separate PUSH argument; ignore
                }
                if (op == OP_S_PUSH && k == 0 && x >= 0 && x < (int)a.strings.size()) {
                    std::string u = sys4_to_utf8(a.strings[x], enc);
                    if (u.size() > 60) u = u.substr(0, 60) + "...";
                    std::printf("[\"%s\"]", u.c_str());
                }
                if (op == OP_MSG && k == 0 && x >= 0 && x < (int)a.messages.size()) {
                    std::string u = sys4_to_utf8(a.messages[x], enc);
                    if (u.size() > 60) u = u.substr(0, 60) + "...";
                    std::printf("[\"%s\"]", u.c_str());
                }
            }
            std::printf("\n");
            pc += 2 + (uint32_t)n * 4;
            if (op == OP_ENDFUNC) break;
        }
    }
    return 0;
}

static int cmd_hllfuncs(const std::string& dir, const std::string& libsub) {
    Ain a;
    std::string name, enc, err;
    if (!load_ain_from_dir(dir, a, name, enc, &err)) {
        std::printf("hllfuncs: %s (%s)\n", err.c_str(), dir.c_str());
        return 1;
    }
    for (size_t li = 0; li < a.libs.size(); li++) {
        const auto& lib = a.libs[li];
        if (lib.name.find(libsub) == std::string::npos) continue;
        std::printf("=== lib #%zu %s (%zu funcs)\n", li, lib.name.c_str(), lib.funcs.size());
        for (size_t i = 0; i < lib.funcs.size(); i++) {
            const HllFunc& f = lib.funcs[i];
            std::printf("  [%zu] %s ret=%d(", i, f.name.c_str(), f.ret.data);
            for (size_t k = 0; k < f.args.size(); k++) {
                if (k) std::printf(", ");
                std::printf("%s:%d", f.args[k].name.c_str(), f.args[k].type.data);
            }
            std::printf(")\n");
        }
    }
    return 0;
}

static int cmd_structs(const std::string& dir, const std::string& sub) {
    Ain a;
    std::string name, enc, err;
    if (!load_ain_from_dir(dir, a, name, enc, err.empty() ? &err : nullptr)) {
        std::printf("structs: %s\n", err.c_str());
        return 1;
    }
    for (size_t si = 0; si < a.structs.size(); si++) {
        const StructDef& sd = a.structs[si];
        if (!sub.empty() && sd.name.find(sub) == std::string::npos) continue;
        std::printf("=== struct #%zu %s ctor=%d dtor=%d members=%zu\n", si, sd.name.c_str(), sd.ctor, sd.dtor, sd.members.size());
        for (size_t m = 0; m < sd.members.size(); m++) {
            const Var& vr = sd.members[m];
            std::printf("  [%zu] %s type=%d struc=%d\n", m, vr.name.c_str(), vr.type.data, vr.type.struc);
        }
    }
    return 0;
}

static int cmd_funcs(const std::string& dir, const std::string& sub) {
    Ain a;
    std::string name, enc, err;
    if (!load_ain_from_dir(dir, a, name, enc, &err)) {
        std::printf("funcs: %s\n", err.c_str());
        return 1;
    }
    for (size_t fi = 0; fi < a.funcs.size(); fi++) {
        const Function& f = a.funcs[fi];
        if (f.is_label) continue;
        if (f.name.find(sub) == std::string::npos) continue;
        std::printf("[%zu] %s addr=%u args=%d vars=%d ret=%d\n", fi, f.name.c_str(), f.address, f.nr_args, f.nr_vars, f.ret.data);
    }
    return 0;
}

static int cmd_globals(const std::string& dir, const std::string& sub) {
    Ain a;
    std::string name, enc, err;
    if (!load_ain_from_dir(dir, a, name, enc, &err)) {
        std::printf("globals: %s\n", err.c_str());
        return 1;
    }
    for (size_t i = 0; i < a.globals.size(); i++) {
        const Var& v = a.globals[i];
        if (!sub.empty() && v.name.find(sub) == std::string::npos) continue;
        std::printf("[%zu] %s type=%d struc=%d rank=%d init=%d/%d\n", i, v.name.c_str(), v.type.data, v.type.struc, v.type.rank, v.has_init, v.init_i);
    }
    return 0;
}

static int cmd_info(const std::string& dir) {
    Ain a;
    std::string name, enc, err;
    if (!load_ain_from_dir(dir, a, name, enc, &err)) {
        std::printf("info: %s (%s)\n", err.c_str(), dir.c_str());
        return 1;
    }
    std::printf("ain=%s version=%d key=%d gver=%d code=%zu funcs=%zu globals=%zu gset=%zu structs=%zu messages=%zu strings=%zu libs=%zu switches=%zu msg1=%d\n",
                name.c_str(), a.version, a.keycode, a.gver, a.code.size(), a.funcs.size(), a.globals.size(), a.gset.size(),
                a.structs.size(), a.messages.size(), a.strings.size(), a.libs.size(), a.switches.size(), (int)a.msg1);
    std::printf("main=%d msgf=%d alloc=%d ojmp=%d encoding=%s\n", a.main, a.msgf, a.alloc, a.ojmp, enc.c_str());
    for (const auto& lib : a.libs) std::printf("lib %-24s %zu funcs\n", lib.name.c_str(), lib.funcs.size());
    ArchiveSet ars;
    std::string serr;
    if (ars.scan_dir(dir, &serr)) {
        std::printf("archives=%zu\n", ars.archives.size());
        for (const auto& ar : ars.archives) {
            std::printf("  %s kind=%s ver=%d entries=%zu\n", ar.path.c_str(), ar.kind == 0 ? "AFA" : "ALD", ar.version,
                        ar.kind == 0 ? ar.afa.size() : ar.ald.size());
        }
    } else {
        std::printf("archive scan failed: %s\n", serr.c_str());
    }
    return 0;
}

static int cmd_strs(const std::string& dir, int start, int count) {
    Ain a;
    std::string name, enc, err;
    if (!load_ain_from_dir(dir, a, name, enc, &err)) {
        std::printf("strs: %s\n", err.c_str());
        return 1;
    }
    for (int k = start; k < start + count && k < (int)a.strings.size(); k++) {
        if (k < 0) continue;
        std::string u = sys4_to_utf8(a.strings[(size_t)k], enc);
        std::string low = u;
        for (char& c : low) if (c == '\n' || c == '\r' || c == '\t') c = ' ';
        if (low.size() > 120) low = low.substr(0, 120) + "...";
        std::printf("[%d] %s\n", k, low.c_str());
    }
    return 0;
}

static int cmd_list(const std::string& dir, const std::string& substr) {
    ArchiveSet ars;
    std::string serr;
    if (!ars.scan_dir(dir, &serr)) {
        std::printf("scan failed: %s\n", serr.c_str());
        return 1;
    }
    int n = 0;
    std::string sub = sys4_norm_name(substr);
    for (const auto& ar : ars.archives) {
        if (ar.kind == 0) {
            for (const auto& e : ar.afa) {
                std::string k = sys4_norm_name(e.name);
                if (!sub.empty() && k.find(sub) == std::string::npos) continue;
                std::printf("AFA %s #%d %llu %u %s\n", ar.path.c_str(), e.no, (unsigned long long)e.off, e.size, e.name.c_str());
                n++;
                if (n > 5000) return 0;
            }
        } else {
            for (const auto& e : ar.ald) {
                std::string k = sys4_norm_name(e.name);
                if (!sub.empty() && k.find(sub) == std::string::npos) continue;
                std::printf("ALD %s #%u %llu %u %s\n", ar.path.c_str(), e.no, (unsigned long long)e.off, e.size, e.name.c_str());
                n++;
                if (n > 5000) return 0;
            }
        }
    }
    std::printf("total %d listed\n", n);
    return 0;
}

static int cmd_extract(const std::string& dir, const std::string& name, const std::string& out) {
    ArchiveSet ars;
    std::string serr;
    if (!ars.scan_dir(dir, &serr)) return 1;
    std::vector<uint8_t> data;
    if (!ars.read_file(name, data)) {
        std::printf("not found: %s\n", name.c_str());
        return 1;
    }
    if (!write_file_utf8(out, data.data(), data.size())) return 1;
    std::printf("wrote %zu bytes to %s\n", data.size(), out.c_str());
    return 0;
}

struct Shot { int frame; std::string path; };
struct Click { int frame; int x, y; };
struct KeyEv { int frame; int action; };

static int cmd_run(const std::string& dir, int argc, char** argv) {
    int max_frames = 600;
    bool auto_click = false, trace = false, quiet = false, pace = false;
    bool show_stack = false;
    int64_t insn_limit = 0;
    int maxhll = 25, maxmissing = 40;
    std::vector<Shot> shots;
    std::vector<Click> clicks;
    std::vector<KeyEv> keys;
    for (int i = 0; i < argc; i++) {
        std::string a = argv[i];
        if (a.rfind("--frames=", 0) == 0) max_frames = std::atoi(a.c_str() + 9);
        else if (a == "--auto") auto_click = true;
        else if (a == "--trace") trace = true;
        else if (a == "--quiet") quiet = true;
        else if (a == "--pace") pace = true;
        else if (a == "--stack") show_stack = true;
        else if (a.rfind("--insn-limit=", 0) == 0) insn_limit = std::atoll(a.c_str() + 13);
        else if (a.rfind("--maxhll=", 0) == 0) maxhll = std::atoi(a.c_str() + 9);
        else if (a.rfind("--missing=", 0) == 0) maxmissing = std::atoi(a.c_str() + 10);
        else if (a.rfind("--shot=", 0) == 0) {
            std::string v = a.substr(7);
            size_t c = v.find(':');
            if (c != std::string::npos) shots.push_back({std::atoi(v.substr(0, c).c_str()), v.substr(c + 1)});
        } else if (a.rfind("--click=", 0) == 0) {
            std::string v = a.substr(8);
            int f = 0, x = 0, y = 0;
            if (std::sscanf(v.c_str(), "%d:%d:%d", &f, &x, &y) == 3) clicks.push_back({f, x, y});
        } else if (a.rfind("--key=", 0) == 0) {
            std::string v = a.substr(6);
            int f = 0, act = 0;
            if (std::sscanf(v.c_str(), "%d:%d", &f, &act) == 2) keys.push_back({f, act});
        }
    }
    Sys4Engine eng;
    GameSource src = make_dir_source(dir);
    std::string err;
    auto t0 = std::chrono::steady_clock::now();
    if (!eng.start(src, &err)) {
        std::printf("START FAIL: %s\n", err.c_str());
        return 2;
    }
    std::printf("STARTUP OK %s\n", eng.stats().c_str());
    if (trace) eng.set_trace_hll(true);
    if (insn_limit) eng.set_insn_limit(insn_limit);
    eng.set_glyph_raster(make_glyph_raster());
    if (auto_click) eng.set_auto_click(true);

    Frame frame;
    AudioChunk audio;
    int ran = 0;
    int last_report = -1;
    for (int f = 1; f <= max_frames; f++) {
        // input schedule
        for (const auto& c : clicks) {
            // Move the pointer a few frames before pressing so the game's
            // hover/selection state (computed before its UpdateView wait) is
            // up to date when the button goes down.
            if (c.frame - 12 <= f || f == 1) eng.set_pointer(c.x, c.y);
            if (c.frame == f) eng.input(0, true);
            if (c.frame == f - 3) eng.input(0, false);
        }
        for (const auto& k : keys) {
            if (k.frame == f) eng.input(k.action, true);
            if (k.frame == f - 3) eng.input(k.action, false);
        }
        bool got = eng.step(frame, audio);
        if (pace && !eng.exited()) eng.wait_vm_idle(5000);
        if (show_stack && eng.vm() && (quiet || f <= 5 || f % 120 == 0))
            std::printf("STACK f=%d %s\n", f, eng.vm()->dump_var_info().c_str());
        ran = f;
        if (got) {
            for (const auto& sh : shots)
                if (sh.frame == f) {
                    bool ok = write_png(sh.path, frame);
                    std::printf("shot frame=%d %s %dx%d ok=%d\n", f, sh.path.c_str(), frame.width, frame.height, (int)ok);
                }
        }
        if (!quiet && (f % 120 == 0 || (f <= 5))) {
            last_report = f;
            std::printf("frame=%d %s\n", f, eng.stats().c_str());
            std::fflush(stdout);
        }
        if (eng.exited() && f - last_report >= 1) {
            std::printf("EXITED at frame=%d %s\n", f, eng.stats().c_str());
            break;
        }
    }
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    std::printf("RESULT frames=%d exited=%d elapsed_ms=%lld %s\n", ran, (int)eng.exited(), (long long)ms, eng.stats().c_str());
    if (std::getenv("VG_SYS4_DUMP_SPRITES") && eng.vm() && eng.vm()->gfx) {
        GfxState* g = eng.vm()->gfx;
        std::lock_guard<std::recursive_mutex> lk(g->mu);
        std::printf("--- SPRITES (%zu) ---\n", g->sprites.size());
        for (auto& kv : g->sprites) {
            const SpriteState& sp = kv.second;
            std::string tx = sp.text;
            for (char& ch : tx) if ((unsigned char)ch < 0x20) ch = '?';
            if (tx.size() > 28) tx = tx.substr(0, 28) + "...";
            int tnz = 0;
            if (sp.text_img) for (size_t ti = 3; ti < sp.text_img->bgra.size(); ti += 4) if (sp.text_img->bgra[ti]) tnz++;
            int inz = 0;
            if (sp.img) for (size_t ti = 3; ti < sp.img->bgra.size(); ti += 4) if (sp.img->bgra[ti]) inz++;
            std::printf("sp id=%d exists=%d show=%d z=%d alpha=%d pos=%d,%d %dx%d cg=%d img=%d inz=%d txt=\"%s\" timg=%dx%d tnz=%d tpos=%d,%d\n", sp.id, (int)sp.exists, (int)sp.show, sp.z, sp.alpha,
                        sp.x, sp.y, sp.w, sp.h, sp.cg_no, sp.img ? (int)sp.img->width : 0, inz, tx.c_str(),
                        sp.text_img ? sp.text_img->width : 0, sp.text_img ? sp.text_img->height : 0, tnz, sp.text_pos_x, sp.text_pos_y);
        }
    }
    std::printf("--- HLL calls (top %d) ---\n%s", maxhll, eng.trace_summary(maxhll).c_str());
    std::printf("--- MISSING HLL (%d shown) ---\n%s", maxmissing, eng.missing_summary(maxmissing).c_str());
    if (trace) {
        std::printf("--- TRACE TAIL ---\n%s", eng.get_trace(400).c_str());
    }
    return 0;
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
#ifdef _WIN32
    // Convert ANSI argv (GBK/CP936 on this machine) to UTF-8 for path handling.
    static std::vector<std::string> uargs;
    static std::vector<char*> up;
    for (int i = 0; i < argc; i++) {
        int wn = MultiByteToWideChar(CP_ACP, 0, argv[i], -1, nullptr, 0);
        std::wstring w(wn, L'\0');
        MultiByteToWideChar(CP_ACP, 0, argv[i], -1, &w[0], wn);
        int un = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
        std::string u(un, '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &u[0], un, nullptr, nullptr);
        if (!u.empty() && u.back() == '\0') u.pop_back();
        uargs.push_back(std::move(u));
    }
    up.resize(uargs.size());
    for (size_t i = 0; i < uargs.size(); i++) up[i] = &uargs[i][0];
    argv = up.data();
#endif
    if (argc < 3) {
        std::printf("usage: harness_sys4 <probe|info|list|extract|run> <dir> ...\n");
        return 1;
    }
    std::string cmd = argv[1], dir = argv[2];
    if (cmd == "probe") return cmd_probe(dir);
    if (cmd == "info") return cmd_info(dir);
    if (cmd == "disasm") return cmd_disasm(dir, argc > 3 ? argv[3] : "", argc > 4 ? std::atoi(argv[4]) : 3);
    if (cmd == "hllfuncs") return cmd_hllfuncs(dir, argc > 3 ? argv[3] : "");
    if (cmd == "structs") return cmd_structs(dir, argc > 3 ? argv[3] : "");
    if (cmd == "globals") return cmd_globals(dir, argc > 3 ? argv[3] : "");
    if (cmd == "funcs") return cmd_funcs(dir, argc > 3 ? argv[3] : "");
    if (cmd == "strs") return cmd_strs(dir, argc > 3 ? std::atoi(argv[3]) : 0, argc > 4 ? std::atoi(argv[4]) : 20);
    if (cmd == "list") return cmd_list(dir, argc > 3 ? argv[3] : "");
    if (cmd == "extract") {
        if (argc < 5) return 1;
        return cmd_extract(dir, argv[3], argv[4]);
    }
    if (cmd == "run") return cmd_run(dir, argc - 3, argv + 3);
    if (cmd == "img") {
        // harness_sys4 img <raw.qnt> <out.png>
        if (argc < 4) return 1;
        std::vector<uint8_t> data;
        if (!read_file_utf8(dir, data)) { std::printf("cannot read %s\n", dir.c_str()); return 1; }
        Image im;
        std::string err;
        if (!decode_sys4_image(data, im, &err)) { std::printf("decode failed: %s\n", err.c_str()); return 1; }
        Frame f;
        f.width = im.width;
        f.height = im.height;
        f.rgba.resize((size_t)im.width * im.height * 4);
        for (size_t i = 0; i < (size_t)im.width * im.height; i++) {
            f.rgba[i * 4 + 0] = im.bgra[i * 4 + 2];
            f.rgba[i * 4 + 1] = im.bgra[i * 4 + 1];
            f.rgba[i * 4 + 2] = im.bgra[i * 4 + 0];
            f.rgba[i * 4 + 3] = im.has_alpha ? im.bgra[i * 4 + 3] : 255;
        }
        bool ok = write_png(argv[3], f);
        std::printf("img %dx%d alpha=%d ok=%d\n", im.width, im.height, (int)im.has_alpha, (int)ok);
        return ok ? 0 : 1;
    }
    std::printf("unknown command %s\n", cmd.c_str());
    return 1;
}
