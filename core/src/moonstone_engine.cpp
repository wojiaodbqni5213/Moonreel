// Moonreel core — Moonstone engine adapter (DATA$TOP archives + script DSL VM).
// Clean-room C++17 from retail-data analysis of D:/那一天，去往何方 (see header).
#include "vgemu/moonstone_engine.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <sstream>

#include "vgemu/audio.h"
#include "vgemu/audio_codecs.h"
#include "vgemu/fsutil.h"
#include "vgemu/game_store.h"
#include "vgemu/png.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace vgemu {
namespace {

constexpr int kScreenW = 1280;
constexpr int kScreenH = 720;

uint32_t rd32le(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
uint64_t rd64le(const uint8_t* p) { return (uint64_t)rd32le(p) | ((uint64_t)rd32le(p + 4) << 32); }
int seek64(FILE* f, int64_t off) {
#ifdef _WIN32
    return _fseeki64(f, off, SEEK_SET);
#else
    return fseeko(f, (off_t)off, SEEK_SET);
#endif
}
std::string lower_ascii(std::string s) { for (char& c : s) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a'); return s; }
std::string upper_ascii(std::string s) { for (char& c : s) if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A'); return s; }
std::string trim_str(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}
size_t utf8_chars(const std::string& s) {
    size_t n = 0;
    for (uint8_t c : s) if ((c & 0xc0) != 0x80) ++n;
    return n;
}
std::string cp_to_utf8(const uint8_t* data, size_t size, unsigned cp) {
#ifdef _WIN32
    if (size == 0) return {};
    int wn = MultiByteToWideChar(cp, 0, (const char*)data, (int)size, nullptr, 0);
    if (wn <= 0) return std::string((const char*)data, size);
    std::wstring w((size_t)wn, wchar_t(0));
    MultiByteToWideChar(cp, 0, (const char*)data, (int)size, &w[0], wn);
    int un = WideCharToMultiByte(CP_UTF8, 0, w.data(), wn, nullptr, 0, nullptr, nullptr);
    if (un <= 0) return std::string((const char*)data, size);
    std::string out((size_t)un, char(0));
    WideCharToMultiByte(CP_UTF8, 0, w.data(), wn, &out[0], un, nullptr, nullptr);
    return out;
#else
    (void)cp;
    return std::string((const char*)data, size);
#endif
}
std::string basename_of(const std::string& p) { size_t k = p.find_last_of("/\\"); return k == std::string::npos ? p : p.substr(k + 1); }
std::string ext_of(const std::string& name) {
    std::string b = basename_of(name);
    size_t d = b.find_last_of('.');
    if (d == std::string::npos) return {};
    return lower_ascii(b.substr(d));
}
bool ends_with(const std::string& s, const std::string& suf) {
    return s.size() >= suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
}
bool starts_with(const std::string& s, const std::string& pre) { return s.size() >= pre.size() && s.compare(0, pre.size(), pre) == 0; }

struct DtRecord {
    std::string name;
    uint32_t offset = 0, offset2 = 0, size = 0, field3 = 0;
};
struct DtArchive {
    std::string file, path;
    uint64_t file_size = 0, count_field = 0;
    uint32_t base = 0;
    std::vector<DtRecord> recs;
};

bool parse_datatop(const std::string& path, DtArchive& arc, std::string* why) {
    auto fail = [&](const char* m) { if (why) *why = m; return false; };
    FILE* f = open_file_utf8(path, "rb");
    if (!f) return fail("cannot open");
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return fail("seek end"); }
#ifdef _WIN32
    int64_t fsz = _ftelli64(f);
#else
    int64_t fsz = ftello(f);
#endif
    if (fsz < 0x48) { fclose(f); return fail("too small"); }
    arc.file_size = (uint64_t)fsz;
    if (seek64(f, 0) != 0) { fclose(f); return fail("seek 0"); }
    uint8_t hdr[0x40];
    if (fread(hdr, 1, 0x40, f) != 0x40) { fclose(f); return fail("short header"); }
    if (memcmp(hdr, "DATA$TOP", 8) != 0) { fclose(f); return fail("bad magic"); }
    uint64_t n1 = rd64le(hdr + 0x38);
    if (n1 < 2 || n1 > 1000000) { fclose(f); return fail("bad count"); }
    uint64_t n = n1 - 1;
    uint64_t base64 = 0x40 + n * 0x40;
    if (base64 + 16 > arc.file_size || base64 > 64u * 1024 * 1024) { fclose(f); return fail("index beyond file"); }
    arc.base = (uint32_t)base64;
    arc.count_field = n1;
    std::vector<uint8_t> idx((size_t)n * 0x40);
    if (fread(idx.data(), 1, idx.size(), f) != idx.size()) { fclose(f); return fail("short index"); }
    fclose(f);
    arc.recs.reserve((size_t)n);
    for (uint64_t i = 0; i < n; ++i) {
        const uint8_t* b = idx.data() + (size_t)i * 0x40;
        DtRecord r;
        size_t nl = 0;
        while (nl < 0x30 && b[nl] != 0) ++nl;
        r.name = cp_to_utf8(b, nl, 932);
        r.offset = rd32le(b + 0x30);
        r.offset2 = rd32le(b + 0x34);
        r.size = rd32le(b + 0x38);
        r.field3 = rd32le(b + 0x3c);
        arc.recs.push_back(std::move(r));
    }
    return true;
}

void count_text_lines(const std::string& utf8, uint64_t& lines, uint64_t& chars, std::vector<std::string>* sample, size_t sample_cap) {
    size_t a = 0;
    while (a <= utf8.size()) {
        size_t b = utf8.find('\n', a);
        if (b == std::string::npos) b = utf8.size();
        std::string line = trim_str(utf8.substr(a, b - a));
        if (!line.empty()) {
            ++lines;
            chars += utf8_chars(line);
            if (sample && sample->size() < sample_cap) {
                bool cmd = line[0] == '#' || line[0] == '$' || line[0] == '*' || line[0] == '/';
                bool blank_ideo = (line == "\xE3\x80\x80");
                if (!cmd && !blank_ideo && line.size() >= 4) sample->push_back(line);
            }
        }
        if (b >= utf8.size()) break;
        a = b + 1;
    }
}

// ===========================================================================
// R11: Moonstone script DSL parser + VM
// ===========================================================================
enum class InstrKind : uint8_t { Label, Cmd, Var, Text, Note };
struct Instr {
    InstrKind kind = InstrKind::Label;
    std::string name;   // command name / label / variable name
    std::string arg;
    int target = -1;    // IF -> matching ENDIF index
    int line_no = 0;
};
struct Script {
    std::string name;   // archive member name as stored, e.g. "txt\\0001.txt"
    std::string lname;
    std::vector<Instr> ins;
};

// Fullwidth / marker byte sequences (UTF-8)
const char* const kTokNote = "\xEF\xBC\x85";            // ％
const char* const kTokOpenBracket = "\xE3\x80\x90";      // 【
const char* const kTokCloseBracket = "\xE3\x80\x91";     // 】
const char* const kTokEnd = "\xE7\xB5\x82\xE3\x82\x8F\xE3\x82\x8A";  // 終わり
const char* const kTokBlack = "\xE9\xBB\x92";            // 黒
const char* const kTokWhite = "\xE7\x99\xBD";            // 白
const char* const kTokBst = "\xEF\xBC\xA2\xEF\xBC\xB3\xEF\xBC\xB4\xEF\xBC\xBF";  // ＢＳＴ_
const char* const kTokBaseBody = "\xE5\x9F\xBA\xE6\x9C\xAC\xE7\xB4\xA0\xE4\xBD\x93";  // 基本素体

// Split "#NAME=arg" / "#NAME arg" / "#NAME"
void split_hash_cmd(const std::string& rest, std::string& name, std::string& arg) {
    size_t sep = rest.find_first_of("= \t");
    if (sep == std::string::npos) { name = rest; arg.clear(); return; }
    name = rest.substr(0, sep);
    arg = trim_str(rest.substr(sep + 1));
}

void parse_dsl_text(const std::string& text, Script& sc) {
    size_t pos = 0;
    int line_no = 0;
    while (pos <= text.size()) {
        size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) nl = text.size();
        std::string t = trim_str(text.substr(pos, nl - pos));
        ++line_no;
        pos = nl + 1;
        if (t.empty()) { if (nl >= text.size()) break; continue; }
        char c0 = t[0];
        if (c0 == '/') { if (nl >= text.size()) break; continue; }   // "/" and "//" = disabled / comment
        Instr in;
        in.line_no = line_no;
        if (c0 == '*') {
            in.kind = InstrKind::Label;
            in.name = trim_str(t.substr(1));
            if (!in.name.empty()) sc.ins.push_back(std::move(in));
        } else if (c0 == '#') {
            std::string rest = trim_str(t.substr(1));
            if (!rest.empty()) {
                in.kind = InstrKind::Cmd;
                split_hash_cmd(rest, in.name, in.arg);
                if (!in.name.empty()) sc.ins.push_back(std::move(in));
            }
        } else if (c0 == '$') {
            size_t eq = t.find('=');
            if (eq != std::string::npos) {
                in.kind = InstrKind::Var;
                in.name = trim_str(t.substr(1, eq - 1));
                in.arg = trim_str(t.substr(eq + 1));
                sc.ins.push_back(std::move(in));
            }
        } else if (t.size() > 4 && t.compare(0, 4, "GOTO") == 0 && (t[4] == ' ' || t[4] == '\t')) {
            in.kind = InstrKind::Cmd;
            in.name = "GOTO";
            in.arg = trim_str(t.substr(4));
            sc.ins.push_back(std::move(in));
        } else if (starts_with(t, kTokNote)) {
            in.kind = InstrKind::Note;
            in.arg = t;
            sc.ins.push_back(std::move(in));
        } else {
            in.kind = InstrKind::Text;
            in.arg = t;
            sc.ins.push_back(std::move(in));
        }
        if (nl >= text.size()) break;
    }
    // Pass 2: resolve IF -> ENDIF nesting.
    std::vector<int> stk;
    for (int i = 0; i < (int)sc.ins.size(); ++i) {
        Instr& in = sc.ins[(size_t)i];
        if (in.kind != InstrKind::Cmd) continue;
        if (in.name == "IF") stk.push_back(i);
        else if (in.name == "ENDIF") {
            if (!stk.empty()) { sc.ins[(size_t)stk.back()].target = i; stk.pop_back(); }
        }
    }
    for (int idx : stk) sc.ins[(size_t)idx].target = (int)sc.ins.size() - 1;  // unmatched IF -> skip to end
}

// ---- expression / condition evaluation -------------------------------------
struct ExprEval {
    const std::string& s;
    const std::map<std::string, int>& vars;
    size_t p = 0;
    bool ok = true;
    ExprEval(const std::string& s_, const std::map<std::string, int>& v) : s(s_), vars(v) {}
    void ws() { while (p < s.size() && (s[p] == ' ' || s[p] == '\t')) ++p; }
    int var_val(const std::string& n) const { auto it = vars.find(n); return it == vars.end() ? 0 : it->second; }
    int parse() { int v = term(); ws(); return ok ? v : 0; }
    int term() {
        int v = factor();
        for (;;) {
            ws();
            if (p >= s.size()) break;
            char c = s[p];
            if (c != '+' && c != '-') break;
            ++p;
            int r = factor();
            v = (c == '+') ? v + r : v - r;
        }
        return v;
    }
    int factor() {
        int v = unary();
        for (;;) {
            ws();
            if (p >= s.size()) break;
            char c = s[p];
            if (c != '*' && c != '/' && c != '%') break;
            ++p;
            int r = unary();
            if ((c == '/' || c == '%') && r == 0) { ok = false; v = 0; continue; }
            v = (c == '*') ? v * r : (c == '/') ? v / r : v % r;
        }
        return v;
    }
    int unary() {
        ws();
        if (p < s.size() && s[p] == '-') { ++p; return -unary(); }
        if (p < s.size() && s[p] == '+') { ++p; return unary(); }
        if (p < s.size() && s[p] == '(') {
            ++p;
            int v = term();
            ws();
            if (p < s.size() && s[p] == ')') ++p; else ok = false;
            return v;
        }
        if (p < s.size() && s[p] == '$') {
            ++p;
            size_t a = p;
            while (p < s.size() && (std::isalnum((unsigned char)s[p]) || s[p] == '_')) ++p;
            if (p == a) { ok = false; return 0; }
            return var_val(s.substr(a, p - a));
        }
        size_t a = p;
        while (p < s.size() && std::isdigit((unsigned char)s[p])) ++p;
        if (p == a) { ok = false; return 0; }
        return atoi(s.substr(a, p - a).c_str());
    }
};

bool eval_cond(const std::string& arg, const std::map<std::string, int>& vars, bool& ok) {
    ok = true;
    size_t p = 0;
    auto ws = [&]() { while (p < arg.size() && (arg[p] == ' ' || arg[p] == '\t')) ++p; };
    auto operand = [&](int& out) -> bool {
        ws();
        if (p < arg.size() && arg[p] == '$') {
            ++p; size_t a = p;
            while (p < arg.size() && (std::isalnum((unsigned char)arg[p]) || arg[p] == '_')) ++p;
            if (p == a) return false;
            auto it = vars.find(arg.substr(a, p - a));
            out = it == vars.end() ? 0 : it->second;
            return true;
        }
        bool neg = false;
        if (p < arg.size() && (arg[p] == '-' || arg[p] == '+')) { neg = arg[p] == '-'; ++p; }
        size_t a = p;
        while (p < arg.size() && std::isdigit((unsigned char)arg[p])) ++p;
        if (p == a) return false;
        out = atoi(arg.substr(a, p - a).c_str());
        if (neg) out = -out;
        return true;
    };
    int lhs = 0, rhs = 0;
    if (!operand(lhs)) { ok = false; return false; }
    ws();
    if (p >= arg.size()) { ok = false; return false; }
    std::string op;
    if (p + 1 < arg.size() && (arg.compare(p, 2, ">=") == 0 || arg.compare(p, 2, "<=") == 0 || arg.compare(p, 2, "!=") == 0 ||
                               arg.compare(p, 2, "==") == 0 || arg.compare(p, 2, "<>") == 0)) { op = arg.substr(p, 2); p += 2; }
    else if (arg[p] == '=' || arg[p] == '!' || arg[p] == '>' || arg[p] == '<') { op = arg.substr(p, 1); p += 1; }
    else { ok = false; return false; }
    if (!operand(rhs)) { ok = false; return false; }
    if (op == "=" || op == "==") return lhs == rhs;
    if (op == "!" || op == "!=" || op == "<>") return lhs != rhs;
    if (op == ">") return lhs > rhs;
    if (op == "<") return lhs < rhs;
    if (op == ">=") return lhs >= rhs;
    if (op == "<=") return lhs <= rhs;
    ok = false;
    return false;
}

// ---- serialisation helpers -------------------------------------------------
void put_u32(std::vector<uint8_t>& o, uint32_t v) { o.push_back((uint8_t)v); o.push_back((uint8_t)(v >> 8)); o.push_back((uint8_t)(v >> 16)); o.push_back((uint8_t)(v >> 24)); }
bool get_u32(const std::vector<uint8_t>& b, size_t& p, uint32_t& v) {
    if (p + 4 > b.size()) return false;
    v = rd32le(&b[p]); p += 4; return true;
}
void put_str(std::vector<uint8_t>& o, const std::string& s) { put_u32(o, (uint32_t)s.size()); o.insert(o.end(), s.begin(), s.end()); }
bool get_str(const std::vector<uint8_t>& b, size_t& p, std::string& s) {
    uint32_t n = 0;
    if (!get_u32(b, p, n) || p + n > b.size()) return false;
    s.assign((const char*)&b[p], n); p += n; return true;
}

}  // namespace

struct MoonstoneEngine::Impl {
    bool started = false;
    std::string err, log, root;
    MoonstoneStats stats;
    SoftGlyphRaster glyph;
    int phase = 0;
    int frames = 0;
    int pointer_x = 0, pointer_y = 0;
    int hover = 0;

    // ---- archive member table ----
    struct ArcFile { std::string rel, path; uint64_t base = 0; };
    struct Member { std::string name, lname; uint32_t off = 0, size = 0; int arc = 0; bool overlay = false; };
    std::vector<ArcFile> arc_files;
    std::vector<Member> members;
    std::map<std::string, int> member_ix;      // lower name -> member (overlay overrides)
    std::map<std::string, int> script_member;  // lower name -> member index (non-overlay .txt only)

    bool read_member(int ix, std::vector<uint8_t>& out) const {
        if (ix < 0 || ix >= (int)members.size()) return false;
        const Member& m = members[(size_t)ix];
        const ArcFile& af = arc_files[(size_t)m.arc];
        FILE* f = open_file_utf8(af.path, "rb");
        if (!f) return false;
        out.resize(m.size);
        bool ok = m.size == 0 || (seek64(f, (int64_t)(af.base + m.off)) == 0 && fread(out.data(), 1, out.size(), f) == out.size());
        fclose(f);
        return ok;
    }
    int find_member(const std::string& name) const {
        auto it = member_ix.find(lower_ascii(name));
        return it == member_ix.end() ? -1 : it->second;
    }
    bool has_member(const std::string& name) const { return find_member(name) >= 0; }

    // ---- PNG cache ----
    std::map<std::string, std::shared_ptr<Image>> png_cache;
    std::map<std::string, bool> png_cache_fail;
    std::shared_ptr<Image> get_png(const std::string& name) {
        std::string ln = lower_ascii(name);
        auto it = png_cache.find(ln);
        if (it != png_cache.end()) return it->second;
        auto ft = png_cache_fail.find(ln);
        if (ft != png_cache_fail.end()) return nullptr;
        int ix = find_member(name);
        if (ix < 0) { png_cache_fail[ln] = true; return nullptr; }
        std::vector<uint8_t> raw;
        if (!read_member(ix, raw) || raw.empty()) { png_cache_fail[ln] = true; return nullptr; }
        auto img = std::make_shared<Image>();
        std::string e;
        if (!png_decode(raw.data(), raw.size(), *img, &e)) {
            png_cache_fail[ln] = true;
            ++stats.png_decode_failed;
            return nullptr;
        }
        ++stats.png_decoded;
        png_cache[ln] = img;
        return img;
    }

    // ---- scripts / VM ----
    std::vector<Script> scripts;
    struct LabelRef { int script = -1; int pc = 0; };
    std::map<std::string, LabelRef> labels;
    struct Frame { int script = -1; int pc = 0; };
    std::vector<Frame> call_stack;
    int cur_script = -1, pc = 0;
    int wait_ = 0;  // 0 runnable, 1 text-page wait, 2 menu wait, 3 ended
    std::vector<MoonstoneMenuEntry> menu_build, menu;
    std::map<std::string, int> vars;
    uint32_t rng = 0x13579bdfu;
    std::string page_text, speaker, page_voice, voice, last_cmd, last_label;
    std::string cur_screen_png, cur_bg_png, cur_evt_png, cur_win_png;
    std::map<int, std::string> loaded_slot;
    int game_mode = 0;
    int pages_seen = 0;
    std::string vm_log;
    GameStore store;
    std::string save_dir;

    // ---- R12: bst busts / audio / presentation effects ----
    std::vector<std::string> bst_names;                 // lowercase member names pic\bst\*.png (overlay first? base only)
    std::shared_ptr<Image> bust_img;
    std::string bust_member;
    float bust_zoom = 1.0f;
    bool bust_mirror = false;
    int bust_anchor = 0;                                // -1 left, 0 center, 1 right
    OggPcm bgm_pcm, se_pcm;
    size_t bgm_pos = 0, se_pos = 0;
    bool have_bgm = false, have_se = false;
    struct Fx { std::string name; int frames = 0; int dur = 0; int a = 0; };
    std::vector<Fx> fx;

    int next_rand() { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return (int)(rng & 0x7fffffff); }

    void reset_vm() {
        call_stack.clear(); cur_script = -1; pc = 0; wait_ = 0; menu_build.clear(); menu.clear(); vars.clear();
        rng = 0x13579bdfu; page_text.clear(); speaker.clear(); page_voice.clear(); voice.clear(); last_cmd.clear(); last_label.clear();
        cur_screen_png.clear(); cur_bg_png.clear(); cur_evt_png.clear(); cur_win_png.clear(); loaded_slot.clear(); game_mode = 0; pages_seen = 0; hover = 0;
    }

    const Instr* cur_instr() const {
        if (cur_script < 0 || cur_script >= (int)scripts.size()) return nullptr;
        const Script& sc = scripts[(size_t)cur_script];
        if (pc < 0 || pc >= (int)sc.ins.size()) return nullptr;
        return &sc.ins[(size_t)pc];
    }

    void do_goto(const std::string& target, MoonstoneVmStats& V) {
        auto it = labels.find(target);
        if (it == labels.end()) {
            ++V.errors;
            V.last_error = "missing label " + target + " in " + (cur_script >= 0 ? scripts[(size_t)cur_script].name : "?");
            return;
        }
        ++V.gotos;
        const LabelRef r = it->second;
        if (r.script != cur_script) {
            // tail position? (only labels / notes / EOF remain after the GOTO)
            bool tail = true;
            if (cur_script >= 0 && cur_script < (int)scripts.size()) {
                const Script& sc = scripts[(size_t)cur_script];
                for (int i = pc; i < (int)sc.ins.size(); ++i) {
                    InstrKind k = sc.ins[(size_t)i].kind;
                    if (k == InstrKind::Label || k == InstrKind::Note) continue;
                    tail = false; break;
                }
            }
            if (!tail && call_stack.size() < 256) {
                call_stack.push_back({cur_script, pc});
                ++V.calls;
                V.max_depth = std::max(V.max_depth, (int)call_stack.size() + 1);
            } else if (tail) {
                ++V.tail_gotos;
            }
        }
        cur_script = r.script;
        pc = r.pc;
    }

    // Resolve a Japanese-named resource command (#bg_07..., #ao_01b, #ＢＳＴ_..., #黒, ...).
    void exec_symbol(const std::string& name, MoonstoneVmStats& V) {
        if (name.empty()) return;
        if (starts_with(name, kTokEnd)) { ++V.named_symbols; return; }
        if (starts_with(name, "bg_")) {
            std::string stem;
            for (char c : name) { if (std::isalnum((unsigned char)c) || c == '_') stem.push_back(c); else break; }
            std::string mem = "pic\\bg\\" + stem + ".png";
            if (has_member(mem)) { cur_bg_png = mem; cur_screen_png.clear(); cur_evt_png.clear(); ++V.bg_resolved; }
            else { ++V.bg_missing; }
            return;
        }
        if (name == kTokBlack) { cur_screen_png = "black.png"; cur_bg_png.clear(); cur_evt_png.clear(); ++V.named_symbols; return; }
        if (name == kTokWhite) { cur_screen_png.clear(); cur_bg_png.clear(); cur_evt_png.clear(); ++V.named_symbols; return; }
        if (starts_with(name, kTokBst) || starts_with(name, kTokBaseBody)) { ++V.bst_refs; map_bst_symbol(name); return; }
        std::string mem = "pic\\evt\\" + name + ".png";
        if (has_member(mem)) { cur_evt_png = mem; ++V.evt_resolved; return; }
        ++V.named_symbols;
    }

    void exec_text(const Instr& in, MoonstoneVmStats& V) {
        const std::string& s = in.arg;
        if (starts_with(s, kTokOpenBracket) && ends_with(s, kTokCloseBracket) && utf8_chars(s) <= 16) {
            speaker = s.substr(strlen(kTokOpenBracket), s.size() - strlen(kTokOpenBracket) - strlen(kTokCloseBracket));
            ++V.speaker_lines;
            return;
        }
        if (!page_text.empty()) page_text.push_back('\n');
        page_text += s;
        V.page_chars += utf8_chars(s);
        ++V.text_lines;
    }

    void exec_var(const Instr& in, MoonstoneVmStats& V) {
        ExprEval ev(in.arg, vars);
        int v = ev.parse();
        if (!ev.ok) { ++V.errors; V.last_error = "bad expr: $" + in.name + "=" + in.arg; return; }
        vars[in.name] = v;
        ++V.vars_assigned;
    }

    // Execute command at pc; manages pc itself.
    void exec_cmd(const Instr& in, MoonstoneVmStats& V) {
        const std::string& n = in.name;
        last_cmd = n;
        ++V.commands;
        if (n == "IF") {
            ++V.branches;
            bool ok = false;
            bool take = eval_cond(in.arg, vars, ok);
            if (!ok) { ++V.errors; V.last_error = "bad IF: " + in.arg; }
            if (take) { ++V.branches_taken; ++pc; }
            else { ++V.branches_skipped; pc = (in.target >= 0 ? in.target + 1 : (int)scripts[(size_t)cur_script].ins.size()); }
            return;
        }
        if (n == "ENDIF") { ++pc; return; }
        ++pc;  // default: fall through to next instruction
        if (n == "GOTO") { do_goto(in.arg, V); return; }
        if (n == "RETURN") {
            ++V.returns;
            if (call_stack.empty()) { wait_ = 3; ++V.done; return; }
            Frame f = call_stack.back(); call_stack.pop_back();
            cur_script = f.script; pc = f.pc;
            return;
        }
        if (n == "NEXT" || n == "KEY_WAIT") {
            wait_ = 1; ++V.pages; ++V.wait_next; ++V.blocks; ++pages_seen;
            return;
        }
        if (n == "RANDOM") {
            int a = 0, b = 0;
            if (sscanf(in.arg.c_str(), "%d,%d", &a, &b) == 2 && b >= a) {
                vars["0"] = a + next_rand() % (b - a + 1);
                ++V.vars_assigned;
            }
            return;
        }
        if (n == "SELECT_PARAM_INIT" || n == "SELECT_READY" || n == "SELECT_SAVE") { menu_build.clear(); return; }
        if (n == "SELECT_PARAM" || n == "SELECT_PARAM2") {
            MoonstoneMenuEntry e;
            if (sscanf(in.arg.c_str(), "%d,%d,%d,%d,%d", &e.id, &e.x, &e.y, &e.w, &e.h) >= 5) menu_build.push_back(e);
            return;
        }
        if (n == "MENU_GO" || n == "SELECT_GO") {
            menu = menu_build;
            menu_build.clear();
            wait_ = 2; ++V.menus; ++V.wait_menu; ++V.blocks;
            return;
        }
        if (n == "SCRIPT_LOAD") {
            // resource registration only: "path[,slot]" (no execution; see header)
            std::string path = in.arg; size_t comma = path.find(',');
            if (comma != std::string::npos) path = trim_str(path.substr(0, comma));
            if (!script_member.count(lower_ascii(path))) ++V.errors;
            return;
        }
        if (n == "SCENARIO_LOAD2" || n == "SCENARIO_LOAD") { do_goto("0001", V); return; }
        if (n == "SCREEN") {
            std::string a = lower_ascii(in.arg);
            if (ends_with(a, ".png")) { cur_screen_png = in.arg; cur_bg_png.clear(); cur_evt_png.clear(); }
            return;
        }
        if (n == "LOADPNG" || n == "PNGLOAD") {
            size_t comma = in.arg.rfind(',');
            if (comma != std::string::npos) {
                std::string nm = trim_str(in.arg.substr(0, comma));
                int slot = atoi(trim_str(in.arg.substr(comma + 1)).c_str());
                if (ends_with(lower_ascii(nm), ".png")) loaded_slot[slot] = nm;
            }
            return;
        }
        if (n == "VOICE") {
            std::string a = in.arg;
            if (!a.empty() && a[0] == '=') a = a.substr(1);
            voice = trim_str(a);
            if (!voice.empty()) page_voice = voice;
            return;
        }
        if (n == "MES_WINDOW_LOAD") { cur_win_png = "mes_win.png"; return; }
        if (n == "NOVEL_WINDOW_LOAD") { cur_win_png = "mes_win2.png"; return; }
        if (n == "MES_WINDOW_OFF" || n == "NOVEL_WINDOW_OFF") { cur_win_png.clear(); return; }
        if (n == "GAME_MODE") { game_mode = atoi(in.arg.c_str()); return; }
        if (n == "EXIT") { wait_ = 3; ++V.done; return; }
        // Everything else: engine command without VM effect (rendering/audio/timers/effects),
        // or a resource-symbol command (#bg_07..., #ao_01b, ...).
        ++V.engine_noops;
        if (fx_name(n)) push_fx(n);   // R12: record presentation effects (fade/shake/flash/wait/mask/...)
        exec_symbol(n, V);
    }

    void run_loop(int max_steps) {
        MoonstoneVmStats& V = stats.vm;
        int steps = 0;
        while (wait_ == 0 && steps < max_steps) {
            if (cur_script < 0 || cur_script >= (int)scripts.size()) { wait_ = 3; ++V.done; break; }
            const Script& sc = scripts[(size_t)cur_script];
            if (pc < 0 || pc >= (int)sc.ins.size()) {
                // implicit RETURN at end of script
                if (call_stack.empty()) { wait_ = 3; ++V.done; break; }
                Frame f = call_stack.back(); call_stack.pop_back();
                cur_script = f.script; pc = f.pc;
                ++V.returns;
                continue;
            }
            const Instr in = sc.ins[(size_t)pc];
            ++steps; ++V.steps; ++V.instructions;
            switch (in.kind) {
                case InstrKind::Label: last_label = in.name; ++pc; break;
                case InstrKind::Note: ++V.notes; ++pc; break;
                case InstrKind::Text: exec_text(in, V); ++pc; break;
                case InstrKind::Var: exec_var(in, V); ++pc; break;
                case InstrKind::Cmd: exec_cmd(in, V); break;
            }
        }
        if (steps >= max_steps && wait_ == 0) { ++V.step_limit_hits; V.last_error = "step limit"; wait_ = 4; }  // 4 = stuck/wait-loop (no input)
    }

    // ------------------------------------------------------------------
    // R12: Ogg/WAV audio, bst bust mapping, presentation effects
    // ------------------------------------------------------------------
    bool decode_pcm_member(const std::string& member, OggPcm& out, bool* was_ogg = nullptr, std::string* why = nullptr) {
        int ix = find_member(member);
        if (ix < 0) { if (why) *why = "no member " + member; return false; }
        std::vector<uint8_t> raw;
        if (!read_member(ix, raw) || raw.size() < 16) { if (why) *why = "short member"; return false; }
        if (memcmp(raw.data(), "OggS", 4) == 0) { if (was_ogg) *was_ogg = true; return decode_ogg(raw.data(), raw.size(), out); }
        if (memcmp(raw.data(), "RIFF", 4) == 0) { if (was_ogg) *was_ogg = false; return decode_wav(raw.data(), raw.size(), out); }
        if (why) *why = "not OggS/RIFF";
        return false;
    }
    bool load_audio(const std::string& member, bool as_bgm) {
        OggPcm pcm; bool ogg = false; std::string why;
        if (decode_pcm_member(member, pcm, &ogg, &why) && !pcm.pcm.empty()) {
            int peak = 0; for (int16_t v : pcm.pcm) { int a = std::abs((int)v); if (a > peak) peak = a; }
            if (as_bgm) {
                bgm_pcm = std::move(pcm); bgm_pos = 0; have_bgm = true; ++stats.bgm_decoded;
                stats.bgm_rate = bgm_pcm.sample_rate; stats.bgm_channels = bgm_pcm.channels; stats.bgm_frames = (long long)bgm_pcm.frames();
                stats.bgm_peak = peak; stats.bgm_member = member;
            } else {
                se_pcm = std::move(pcm); se_pos = 0; have_se = true; ++stats.se_decoded;
                stats.se_frames = (long long)se_pcm.frames(); stats.se_peak = peak; stats.se_member = member;
            }
            return true;
        }
        if (as_bgm) ++stats.bgm_failed; else ++stats.se_failed;
        return false;
    }
    static bool fx_name(const std::string& n) {
        static const char* kFx[] = {"FADE", "FADEOUT", "FADEIN", "FADEINOUT", "CROSS_FADE", "SYSTEM_CROSS_FADE", "SHAKE", "SHAKE2", "QUAKE",
                                    "FLASH", "FLASH_WHITE", "WAIT", "WAIT_TIME", "WAIT_KEY", "INIT_WAIT", "END_WAIT", "EFFECT_SWITCH", "MASK", "LOADMASK",
                                    "MES_SPEED", "MES_SPEED2", "TEXT_COL", "TEXTSPEED"};
        for (const char* k : kFx) if (n == k) return true;
        return false;
    }
    void push_fx(const std::string& n) {
        Fx f; f.name = n;
        if (n == "FADE" || n == "FADEOUT" || n == "FADEIN" || n == "FADEINOUT" || n == "CROSS_FADE" || n == "SYSTEM_CROSS_FADE") f.dur = 24;
        else if (n == "SHAKE" || n == "SHAKE2" || n == "QUAKE") f.dur = 16;
        else if (n == "WAIT" || n == "WAIT_TIME" || n == "INIT_WAIT" || n == "END_WAIT") f.dur = 12;
        else f.dur = 10;
        fx.push_back(f);
        ++stats.fx_commands; stats.fx_last = n;
        bool seen = false; for (const auto& s : stats.fx_seen) if (s == n) { seen = true; break; }
        if (!seen) stats.fx_seen.push_back(n);
    }
    // ＢＳＴ_<chara><NN><outfit>_<expr>_<position>  ->  pic\bst\bst<code><NN><letter><idx>.png
    // 801 members: codes ao(青井) ch(千尋) em(絵麻) ka(桐李) ki(木之下) mi(三木村/ミッキー)
    //   oj(おじさん) ry(?) sa(三枝) si(島) to(智久) yu(雪絵); letter a/b/c/x = pose set, idx = frame.
    void map_bst_symbol(const std::string& sym) {
        ++stats.bst_refs; stats.bst_last_symbol = sym;
        if (ends_with(sym, "_left")) { bust_anchor = -1; stats.bst_anchor = -1; }
        else if (ends_with(sym, "_right")) { bust_anchor = 1; stats.bst_anchor = 1; }
        else { bust_anchor = 0; stats.bst_anchor = 0; }
        std::string rest;
        if (starts_with(sym, kTokBst)) rest = sym.substr(strlen(kTokBst));
        else if (starts_with(sym, kTokBaseBody)) rest = sym.substr(strlen(kTokBaseBody));
        else { ++stats.bst_missing; return; }   // 基本素体_<chara>... shares the same bst file pool
        if (!rest.empty() && rest[0] == '_') rest.erase(0, 1);
        auto fwdigit = [&](size_t i) -> int {
            if ((uint8_t)rest[i] == 0xEF && i + 2 < rest.size() && (uint8_t)rest[i + 1] == 0xBC && (uint8_t)rest[i + 2] >= 0x90 && (uint8_t)rest[i + 2] <= 0x99) return (int)((uint8_t)rest[i + 2] - 0x90);
            if (rest[i] >= '0' && rest[i] <= '9') return rest[i] - '0';
            return -1;
        };
        size_t i = 0;
        while (i < rest.size() && fwdigit(i) < 0) ++i;
        std::string cname = rest.substr(0, i);
        std::string digits;
        while (i < rest.size() && digits.size() < 2) { int d = fwdigit(i); if (d < 0) break; digits.push_back((char)('0' + d)); i += (rest[i] >= '0' && rest[i] <= '9') ? 1 : 3; }
        if (digits.size() != 2 || cname.empty()) { ++stats.bst_missing; return; }
        static const struct { const char* nm; const char* code; } kChara[] = {
            {"絵麻", "em"}, {"青井", "ao"}, {"千尋", "ch"}, {"雪絵", "yu"}, {"三枝", "sa"}, {"おじさん", "oj"},
            {"島", "si"}, {"木之下", "ki"}, {"三木村", "mi"}, {"ミッキー", "mi"}, {"智久", "to"}, {"桐李", "ka"}, {"一葉", "ka"},
        };
        std::string code;
        for (const auto& m : kChara) if (cname == m.nm) { code = m.code; break; }
        if (code.empty()) { ++stats.bst_missing; return; }
        std::string pref = "pic\\bst\\bst" + code + digits;
        std::string pick;
        for (const auto& m : bst_names) if (starts_with(m, pref) && ends_with(m, "a01.png")) { pick = m; break; }
        if (pick.empty()) for (const auto& m : bst_names) if (starts_with(m, pref)) { pick = m; break; }
        if (pick.empty()) { ++stats.bst_missing; return; }
        ++stats.bst_resolved; stats.bst_last_member = pick;
        auto img = get_png(pick);
        if (img) { bust_img = img; bust_member = pick; ++stats.bst_decoded; stats.bst_w = img->width; stats.bst_h = img->height; }
        else { ++stats.bst_failed; }
    }
};

MoonstoneEngine::MoonstoneEngine() : p_(new Impl()) {}
MoonstoneEngine::~MoonstoneEngine() = default;
const MoonstoneStats& MoonstoneEngine::stats() const { return p_->stats; }
const std::string& MoonstoneEngine::log_text() const { return p_->log; }
std::string MoonstoneEngine::last_error() const { return p_->err; }
void MoonstoneEngine::set_glyph_raster(SoftGlyphRaster raster) { p_->glyph = std::move(raster); }
int MoonstoneEngine::phase() const { return p_->phase; }

int MoonstoneEngine::probe(const GameSource& src) const {
    std::vector<DirEntry> list;
    if (!list_dir_utf8(src.root, list)) return 0;
    int found = 0;
    for (const auto& d : list) {
        if (d.is_dir) continue;
        std::string p = src.root + "/" + d.name;
        FILE* f = open_file_utf8(p, "rb");
        if (!f) continue;
        uint8_t h[0x40];
        size_t n = fread(h, 1, 0x40, f);
        fclose(f);
        if (n >= 0x40 && memcmp(h, "DATA$TOP", 8) == 0) {
            uint64_t n1 = rd64le(h + 0x38);
            if (n1 >= 2 && n1 <= 1000000) ++found;
        }
    }
    if (found <= 0) return 0;
    return 100;
}

bool MoonstoneEngine::start(const GameSource& src, std::string* err) {
    p_->err.clear(); p_->log.clear(); p_->stats = MoonstoneStats(); p_->started = false;
    p_->phase = 0; p_->frames = 0;
    p_->arc_files.clear(); p_->members.clear(); p_->member_ix.clear(); p_->script_member.clear();
    p_->png_cache.clear(); p_->png_cache_fail.clear();
    p_->scripts.clear(); p_->labels.clear();
    p_->bst_names.clear(); p_->bust_img.reset(); p_->bust_member.clear(); p_->bust_zoom = 1.0f; p_->bust_mirror = false; p_->bust_anchor = 0;
    p_->bgm_pcm = OggPcm(); p_->se_pcm = OggPcm(); p_->bgm_pos = 0; p_->se_pos = 0; p_->have_bgm = false; p_->have_se = false; p_->fx.clear();
    p_->reset_vm();
    p_->root = src.root;
    std::vector<DirEntry> list;
    if (!list_dir_utf8(src.root, list)) { p_->err = "cannot list game dir"; if (err) *err = p_->err; return false; }
    std::vector<std::string> roots;
    for (const auto& d : list) {
        if (d.is_dir) continue;
        std::string lo = lower_ascii(d.name);
        if (lo.size() > 4 && lo.substr(lo.size() - 4) == ".pak") roots.push_back(d.name);
        else if (lo.find("data$top") == 0) roots.push_back(d.name);
    }
    if (roots.empty()) { p_->err = "no DATA$TOP archive found (Moonstone sample required)"; if (err) *err = p_->err; return false; }
    auto rank = [](const std::string& n) { std::string l = lower_ascii(n); return l == "data.pak" ? 0 : (l.find("_cn") != std::string::npos ? 2 : 1); };
    std::stable_sort(roots.begin(), roots.end(), [&](const std::string& a, const std::string& b) { return rank(a) < rank(b); });

    // Non-overlay archives first, overlay (*_cn) last so overlay members win lookups.
    for (int pass = 0; pass < 2; ++pass) {
        for (const auto& rel : roots) {
            std::string lfile = lower_ascii(rel);
            bool is_overlay = lfile.find("_cn") != std::string::npos;
            if ((pass == 0) == is_overlay) continue;
            std::string path = src.root + "/" + rel;
            DtArchive arc;
            std::string why;
            if (!parse_datatop(path, arc, &why)) { p_->log += "arc " + rel + " not DATA$TOP: " + why + "\n"; continue; }
            bool is_media = is_overlay ? false : (lfile.find("bgm") != std::string::npos || lfile.find("voice") != std::string::npos);
            ++p_->stats.archives_opened;
            int arc_index = (int)p_->arc_files.size();
            p_->arc_files.push_back({rel, path, arc.base});
            MoonstoneArchiveStat st;
            st.file = rel; st.size = arc.file_size; st.count_field = arc.count_field; st.records = (int)arc.recs.size();
            std::vector<uint8_t> fbuf;
            FILE* f = open_file_utf8(path, "rb");
            for (const auto& r : arc.recs) {
                std::string ext = ext_of(r.name);
                std::string ln = lower_ascii(r.name);
                if (ext == ".png") ++st.png;
                else if (ext == ".txt") ++st.txt;
                else if (ext == ".ogg") ++st.ogg;
                else if (ext == ".wav") ++st.wav;
                else if (ext == ".pre") ++st.pre;
                else if (ext == ".exe") ++st.exe;
                else ++st.other;
                if (ln.find(".mts") != std::string::npos) ++p_->stats.mts_files;
                Impl::Member m;
                m.name = r.name; m.lname = ln; m.off = r.offset; m.size = r.size; m.arc = arc_index; m.overlay = is_overlay;
                p_->members.push_back(std::move(m));
                if (r.offset2 != r.offset) ++st.bad_offsets;
                uint64_t end = (uint64_t)r.offset + r.size;
                if (f && end <= arc.file_size) {
                    uint8_t m4[4] = {0, 0, 0, 0};
                    bool ok = seek64(f, (int64_t)arc.base + (int64_t)r.offset) == 0 && fread(m4, 1, 4, f) == 4;
                    if (ok) {
                        bool match = false;
                        if (ext == ".png") match = m4[0] == 0x89 && m4[1] == 'P' && m4[2] == 'N' && m4[3] == 'G';
                        else if (ext == ".ogg") match = memcmp(m4, "OggS", 4) == 0;
                        else if (ext == ".wav") match = memcmp(m4, "RIFF", 4) == 0;
                        else if (ext == ".txt") match = (m4[0] >= 0x20 || m4[0] == '\r' || m4[0] == '\n') || m4[0] >= 0x80;
                        else match = true;
                        if (match) ++st.sig_ok;
                        if (ext == ".png" && match) ++p_->stats.png_passthrough_ok;
                    }
                }
                // media category counts
                std::string full = ln;
                if (ext == ".png" && !is_overlay) {
                    if (starts_with(full, "pic\\evt\\")) ++p_->stats.evt_png_members;
                    else if (starts_with(full, "pic\\bg\\")) ++p_->stats.bg_png_members;
                    else if (starts_with(full, "pic\\thum\\")) ++p_->stats.thum_png_members;
                    else if (starts_with(full, "pic\\bst\\")) ++p_->stats.bst_png_members;
                    else if (starts_with(full, "pic\\chip\\")) ++p_->stats.chip_png_members;
                }
                if (ext == ".txt" && !is_media && r.size > 0 && r.size <= 8u * 1024 * 1024 && f && end <= arc.file_size) {
                    fbuf.resize(r.size);
                    bool rdok = seek64(f, (int64_t)arc.base + (int64_t)r.offset) == 0 && fread(fbuf.data(), 1, fbuf.size(), f) == fbuf.size();
                    if (rdok) {
                        unsigned cp = is_overlay ? 936u : 932u;
                        std::string txt = cp_to_utf8(fbuf.data(), fbuf.size(), cp);
                        uint64_t lines = 0, chars = 0;
                        std::vector<std::string> local;
                        bool want_sample = !is_overlay && r.name == "txt\\0001.txt";
                        count_text_lines(txt, lines, chars, want_sample ? &local : nullptr, 14);
                        if (is_overlay) { ++p_->stats.overlay_files; p_->stats.overlay_lines += lines; p_->stats.overlay_chars += chars; }
                        else { ++p_->stats.script_files; p_->stats.script_lines += lines; p_->stats.script_chars += chars; st.text_lines += lines; st.text_chars += chars; }
                        if (want_sample && p_->stats.sample_lines.empty())
                            for (const auto& l : local) p_->stats.sample_lines.push_back(l);
                        if (!is_overlay && lfile.find("updata") == std::string::npos) {
                            // R11: build the script table (504 base scripts from data.pak; the 13 updata.pak
                            // patch copies are not indexed so label targets stay the base scripts)
                            Script sc;
                            sc.name = r.name; sc.lname = ln;
                            parse_dsl_text(txt, sc);
                            int six = (int)p_->scripts.size();
                            for (int i = 0; i < (int)sc.ins.size(); ++i) {
                                if (sc.ins[(size_t)i].kind != InstrKind::Label) continue;
                                // first definition wins; labels observed globally unique
                                if (!p_->labels.count(sc.ins[(size_t)i].name)) p_->labels[sc.ins[(size_t)i].name] = {six, i};
                            }
                            p_->scripts.push_back(std::move(sc));
                            p_->script_member[ln] = (int)p_->members.size() - 1;
                        }
                    }
                }
                if (p_->stats.sample_names.size() < 16) p_->stats.sample_names.push_back(r.name);
            }
            if (!arc.recs.empty()) {
                std::vector<std::pair<uint32_t, uint32_t>> iv;
                iv.reserve(arc.recs.size());
                for (const auto& r : arc.recs) iv.push_back({r.offset, r.size});
                std::sort(iv.begin(), iv.end());
                bool contiguous = true;
                uint64_t expect = 0;
                for (const auto& v : iv) { if (v.first != expect) { contiguous = false; break; } expect = (uint64_t)v.first + v.second; }
                st.contiguous = contiguous && expect == arc.file_size - arc.base;
            }
            if (f) fclose(f);
            p_->stats.records += st.records;
            p_->stats.png += st.png; p_->stats.txt += st.txt; p_->stats.ogg += st.ogg; p_->stats.wav += st.wav;
            p_->stats.other += st.other + st.pre + st.exe;
            p_->stats.sig_verified += st.sig_ok;
            p_->stats.arcs.push_back(st);
            p_->log += rel + " size=" + std::to_string(arc.file_size) + " recs=" + std::to_string(st.records) +
                       " png=" + std::to_string(st.png) + " txt=" + std::to_string(st.txt) + " ogg=" + std::to_string(st.ogg) +
                       " wav=" + std::to_string(st.wav) + " other=" + std::to_string(st.other + st.pre + st.exe) +
                       " sig_ok=" + std::to_string(st.sig_ok) + " contiguous=" + (st.contiguous ? "1" : "0") + "\n";
        }
    }
    if (p_->stats.archives_opened == 0) { p_->err = "no parseable DATA$TOP archive"; if (err) *err = p_->err; return false; }
    // member lookup table: later (overlay) entries override earlier ones
    for (int i = 0; i < (int)p_->members.size(); ++i) p_->member_ix[p_->members[(size_t)i].lname] = i;

    // R12: collect pic\bst\*.png members (801, base archive) for bust mapping
    for (const auto& m : p_->members) if (!m.overlay && starts_with(m.lname, "pic\\bst\\") && ends_with(m.lname, ".png")) p_->bst_names.push_back(m.name);
    p_->log += "bst members=" + std::to_string(p_->bst_names.size()) + "\n";
    p_->stats.found_file = p_->stats.arcs[0].file;
    p_->stats.probe_score = 100;
    p_->stats.vm.scripts_indexed = (int)p_->scripts.size();
    p_->stats.vm.labels_indexed = (int)p_->labels.size();

    // ---- R11: decode title PNGs (real data.pak members) ----
    {
        auto mark = [&](const std::string& name, bool& ok, int& w, int& h, std::string& nm) {
            auto img = p_->get_png(name);
            if (img) { ok = true; w = img->width; h = img->height; nm = name; return true; }
            return false;
        };
        mark("title.png", p_->stats.title_ok, p_->stats.title_w, p_->stats.title_h, p_->stats.title_png_name);
        mark("title_sel0.png", p_->stats.title_overlay_ok, p_->stats.title_overlay_w, p_->stats.title_overlay_h, p_->stats.title_overlay_px ? p_->stats.title_png_name : p_->stats.title_png_name);
        if (p_->stats.title_overlay_ok) {
            auto ov = p_->get_png("title_sel0.png");
            int n = 0;
            if (ov) for (size_t i = 3; i < ov->bgra.size(); i += 4) if (ov->bgra[i] != 0) ++n;
            p_->stats.title_overlay_px = n;
        }
        mark("pic\\evt\\ao_01a.png", p_->stats.cg_ok, p_->stats.cg_w, p_->stats.cg_h, p_->stats.cg_png_name);
        mark("pic\\bg\\bg_07.png", p_->stats.bg_ok, p_->stats.bg_w, p_->stats.bg_h, p_->stats.bg_png_name);
    }

    // ---- R11: boot the VM at first.txt *TITLE_START (runs to the title MENU_GO wait) ----
    bool vm_ok = vm_start("TITLE_START");
    p_->stats.vm_status = vm_ok ? "TITLE_START -> wait=" + std::to_string(p_->wait_) + " script=" + (p_->cur_script >= 0 ? p_->scripts[(size_t)p_->cur_script].name : "?") +
                                      " menu=" + std::to_string(p_->menu.size())
                                : "vm_start failed";
    p_->log += "vm " + p_->stats.vm_status + "\n";
    // R12: decode real BGM (Ogg/WAV from bgm.pak) so frame audio is real from the start.
    if (!p_->load_audio("bgm\\a6_01004.ogg", true)) p_->load_audio("bgm\\m_01.wav", true);
    p_->log += "R12 bgm decoded=" + std::to_string(p_->stats.bgm_decoded) + " rate=" + std::to_string(p_->stats.bgm_rate) + " ch=" + std::to_string(p_->stats.bgm_channels) +
               " frames=" + std::to_string(p_->stats.bgm_frames) + " peak=" + std::to_string(p_->stats.bgm_peak) + " member=" + p_->stats.bgm_member + "\n";
    p_->stats.note = "R12: DATA$TOP + DSL VM + bst bust mapping/composition (pos/zoom/mirror) + Ogg/WAV BGM/SE + fade/shake/flash/wait effects; .mts never observed -> not claimed";
    p_->log += p_->stats.note + "\n";
    p_->started = true;
    if (err) err->clear();
    return true;
}

// ===========================================================================
// R11 VM public API
// ===========================================================================
bool MoonstoneEngine::vm_start(const std::string& label) {
    p_->reset_vm();
    auto it = p_->labels.find(label);
    if (it == p_->labels.end()) { p_->err = "vm_start: no label " + label; return false; }
    p_->cur_script = it->second.script;
    p_->pc = it->second.pc;
    p_->wait_ = 0;
    p_->run_loop(400000);
    return true;
}

bool MoonstoneEngine::vm_goto_label(const std::string& label) {
    auto it = p_->labels.find(label);
    if (it == p_->labels.end()) return false;
    p_->call_stack.clear();
    p_->cur_script = it->second.script; p_->pc = it->second.pc; p_->wait_ = 0;
    p_->page_text.clear(); p_->speaker.clear(); p_->menu.clear(); p_->menu_build.clear();
    p_->run_loop(400000);
    return true;
}

bool MoonstoneEngine::vm_run(int max_steps) {
    if (p_->wait_ != 0) return true;
    p_->run_loop(max_steps);
    return p_->wait_ != 0;
}

bool MoonstoneEngine::vm_advance() {
    if (p_->wait_ != 1) return false;
    p_->page_text.clear();
    p_->speaker.clear();
    p_->page_voice.clear();
    p_->wait_ = 0;
    p_->run_loop(400000);
    return p_->wait_ != 0;
}

bool MoonstoneEngine::vm_choose(int id) {
    if (p_->wait_ != 2) return false;
    bool found = false;
    for (const auto& e : p_->menu) if (e.id == id) { found = true; break; }
    if (!found) return false;
    p_->vars["10"] = id;
    p_->menu.clear();
    p_->menu_build.clear();
    p_->wait_ = 0;
    p_->run_loop(400000);
    return true;
}

bool MoonstoneEngine::vm_menu_active() const { return p_->wait_ == 2; }
const std::vector<MoonstoneMenuEntry>& MoonstoneEngine::vm_menu() const { return p_->menu; }
const std::string& MoonstoneEngine::vm_text() const { return p_->page_text; }
const std::string& MoonstoneEngine::vm_speaker() const { return p_->speaker; }
const std::string& MoonstoneEngine::vm_script() const {
    static const std::string kEmpty;
    return (p_->cur_script >= 0 && p_->cur_script < (int)p_->scripts.size()) ? p_->scripts[(size_t)p_->cur_script].name : kEmpty;
}
int MoonstoneEngine::vm_pc() const { return p_->pc; }
int MoonstoneEngine::vm_wait() const { return p_->wait_; }
int MoonstoneEngine::vm_var(const std::string& name) const {
    auto it = p_->vars.find(name);
    return it == p_->vars.end() ? 0 : it->second;
}
void MoonstoneEngine::vm_set_var(const std::string& name, int value) { p_->vars[name] = value; }
std::string MoonstoneEngine::vm_last_command() const { return p_->last_cmd; }

int MoonstoneEngine::debug_run_label(const std::string& label, int max_pages) {
    auto it = p_->labels.find(label);
    if (it == p_->labels.end()) return -1;
    p_->reset_vm();
    p_->cur_script = it->second.script;
    p_->pc = it->second.pc;
    p_->wait_ = 0;
    p_->run_loop(400000);
    int pages = 0;
    while (p_->wait_ == 1 && pages < max_pages) { ++pages; vm_advance(); }
    if (p_->wait_ == 1) ++pages;
    return pages;
}

bool MoonstoneEngine::debug_decode_png(const std::string& member, int& w, int& h) {
    auto img = p_->get_png(member);
    if (!img) return false;
    w = img->width; h = img->height;
    return true;
}
bool MoonstoneEngine::debug_raw_member(const std::string& member, std::vector<uint8_t>& out) const {
    int ix = p_->find_member(member);
    if (ix < 0) return false;
    return p_->read_member(ix, out);
}
bool MoonstoneEngine::debug_has_member(const std::string& member) const { return p_->has_member(member); }
int MoonstoneEngine::debug_member_count() const { return (int)p_->members.size(); }
std::string MoonstoneEngine::debug_member_name(int index) const {
    if (index < 0 || index >= (int)p_->members.size()) return {};
    return p_->members[(size_t)index].name;
}

// ===========================================================================
// R11 save / load
// ===========================================================================
bool MoonstoneEngine::vm_save_state(std::vector<uint8_t>& out) const {
    out.clear();
    const char* magic = "MSVM1";
    out.insert(out.end(), magic, magic + 5);
    put_u32(out, 1);  // version
    put_u32(out, (uint32_t)p_->cur_script);
    put_u32(out, (uint32_t)p_->pc);
    put_u32(out, (uint32_t)p_->wait_);
    put_u32(out, (uint32_t)p_->call_stack.size());
    for (const auto& f : p_->call_stack) { put_u32(out, (uint32_t)f.script); put_u32(out, (uint32_t)f.pc); }
    put_u32(out, (uint32_t)p_->vars.size());
    for (const auto& kv : p_->vars) { put_str(out, kv.first); put_u32(out, (uint32_t)kv.second); }
    auto put_menu = [&](const std::vector<MoonstoneMenuEntry>& m) {
        put_u32(out, (uint32_t)m.size());
        for (const auto& e : m) { put_u32(out, (uint32_t)e.id); put_u32(out, (uint32_t)e.x); put_u32(out, (uint32_t)e.y); put_u32(out, (uint32_t)e.w); put_u32(out, (uint32_t)e.h); put_str(out, e.label); }
    };
    put_menu(p_->menu_build);
    put_menu(p_->menu);
    put_str(out, p_->page_text);
    put_str(out, p_->speaker);
    put_str(out, p_->page_voice);
    put_str(out, p_->voice);
    put_str(out, p_->last_cmd);
    put_str(out, p_->last_label);
    put_str(out, p_->cur_screen_png);
    put_str(out, p_->cur_bg_png);
    put_str(out, p_->cur_evt_png);
    put_str(out, p_->cur_win_png);
    put_u32(out, (uint32_t)p_->loaded_slot.size());
    for (const auto& kv : p_->loaded_slot) { put_u32(out, (uint32_t)kv.first); put_str(out, kv.second); }
    put_u32(out, (uint32_t)p_->game_mode);
    put_u32(out, p_->rng);
    put_u32(out, (uint32_t)p_->hover);
    put_u32(out, (uint32_t)p_->pages_seen);
    // trailing checksum (FNV-1a 32) over the payload
    uint32_t h = 2166136261u;
    for (uint8_t c : out) { h ^= c; h *= 16777619u; }
    put_u32(out, h);
    return true;
}

bool MoonstoneEngine::vm_load_state(const std::vector<uint8_t>& in) {
    size_t p = 0;
    if (in.size() < 12 || memcmp(in.data(), "MSVM1", 5) != 0) return false;
    uint32_t want_h = rd32le(&in[in.size() - 4]);
    uint32_t h = 2166136261u;
    for (size_t i = 0; i + 4 < in.size(); ++i) { h ^= in[i]; h *= 16777619u; }
    if (h != want_h) return false;
    p = 5;
    uint32_t ver = 0;
    if (!get_u32(in, p, ver) || ver != 1) return false;
    auto u32 = [&](uint32_t& v) { return get_u32(in, p, v); };
    uint32_t cur = 0, npc = 0, nwait = 0, nf = 0;
    if (!u32(cur) || !u32(npc) || !u32(nwait) || !u32(nf)) return false;
    if (cur != 0xffffffffu && cur >= (uint32_t)p_->scripts.size()) return false;
    if (nwait > 4) return false;
    if (nf > 1024) return false;
    std::vector<Impl::Frame> fr; fr.reserve(nf);
    for (uint32_t i = 0; i < nf; ++i) {
        uint32_t a = 0, b = 0;
        if (!u32(a) || !u32(b) || a >= (uint32_t)p_->scripts.size()) return false;
        fr.push_back({(int)a, (int)b});
    }
    uint32_t nv = 0;
    if (!u32(nv) || nv > 100000) return false;
    std::map<std::string, int> vs;
    for (uint32_t i = 0; i < nv; ++i) { std::string k; uint32_t v = 0; if (!get_str(in, p, k) || !u32(v)) return false; vs[k] = (int)v; }
    auto get_menu = [&](std::vector<MoonstoneMenuEntry>& m) -> bool {
        uint32_t n = 0;
        if (!u32(n) || n > 4096) return false;
        for (uint32_t i = 0; i < n; ++i) {
            MoonstoneMenuEntry e; uint32_t a = 0, b = 0, c = 0, d = 0, f = 0;
            if (!u32(a) || !u32(b) || !u32(c) || !u32(d) || !u32(f) || !get_str(in, p, e.label)) return false;
            e.id = (int)a; e.x = (int)b; e.y = (int)c; e.w = (int)d; e.h = (int)f;
            m.push_back(e);
        }
        return true;
    };
    std::vector<MoonstoneMenuEntry> mb, mm;
    if (!get_menu(mb) || !get_menu(mm)) return false;
    std::string page, spk, pv, voi, lc, ll, scr, bg, evt, win;
    if (!get_str(in, p, page) || !get_str(in, p, spk) || !get_str(in, p, pv) || !get_str(in, p, voi) || !get_str(in, p, lc) || !get_str(in, p, ll) ||
        !get_str(in, p, scr) || !get_str(in, p, bg) || !get_str(in, p, evt) || !get_str(in, p, win)) return false;
    uint32_t ns = 0;
    if (!u32(ns) || ns > 4096) return false;
    std::map<int, std::string> slots;
    for (uint32_t i = 0; i < ns; ++i) { uint32_t slot = 0; std::string nm; if (!u32(slot) || !get_str(in, p, nm)) return false; slots[(int)slot] = nm; }
    uint32_t gm = 0, rng = 0, hv = 0, pg = 0;
    if (!u32(gm) || !u32(rng) || !u32(hv) || !u32(pg)) return false;
    // commit
    p_->cur_script = (int)cur; p_->pc = (int)npc; p_->wait_ = (int)nwait; p_->call_stack = std::move(fr); p_->vars = std::move(vs);
    p_->menu_build = std::move(mb); p_->menu = std::move(mm);
    p_->page_text = page; p_->speaker = spk; p_->page_voice = pv; p_->voice = voi; p_->last_cmd = lc; p_->last_label = ll;
    p_->cur_screen_png = scr; p_->cur_bg_png = bg; p_->cur_evt_png = evt; p_->cur_win_png = win;
    p_->loaded_slot = std::move(slots); p_->game_mode = (int)gm; p_->rng = rng; p_->hover = (int)hv; p_->pages_seen = (int)pg;
    ++p_->stats.save_roundtrips;
    return true;
}

void MoonstoneEngine::set_save_dir(const std::string& dir) { p_->save_dir = dir; p_->store.set_dir(dir); }

bool MoonstoneEngine::save_to_slot(int slot) {
    std::vector<uint8_t> blob;
    vm_save_state(blob);
    std::ostringstream meta;
    meta << "script=" << vm_script() << " pc=" << p_->pc << " wait=" << p_->wait_ << " pages=" << p_->pages_seen
         << " speaker=" << p_->speaker;
    std::string e;
    return p_->store.save_slot("moonstone", slot, meta.str(), std::string((const char*)blob.data(), blob.size()), &e);
}

bool MoonstoneEngine::load_from_slot(int slot) {
    std::string meta, blob, e;
    if (!p_->store.load_slot("moonstone", slot, meta, blob, &e)) return false;
    std::vector<uint8_t> b(blob.begin(), blob.end());
    return vm_load_state(b);
}

bool MoonstoneEngine::has_slot(int slot) const { return p_->store.has_slot("moonstone", slot); }

// ===========================================================================
// R12: bst busts / audio / effects — debug + test API
// ===========================================================================
const std::vector<std::string>& MoonstoneEngine::debug_bst_names() const { return p_->bst_names; }

bool MoonstoneEngine::debug_decode_bst(const std::string& member, int& w, int& h) {
    auto img = p_->get_png(member);
    if (!img) { ++p_->stats.bst_failed; return false; }
    p_->bust_img = img; p_->bust_member = member; ++p_->stats.bst_decoded;
    p_->stats.bst_w = img->width; p_->stats.bst_h = img->height; p_->stats.bst_last_member = member;
    w = img->width; h = img->height;
    return true;
}

void MoonstoneEngine::debug_set_bust_pose(int anchor, float zoom, bool mirror) {
    p_->bust_anchor = anchor < 0 ? -1 : (anchor > 0 ? 1 : 0);
    p_->bust_zoom = zoom;
    p_->bust_mirror = mirror;
    p_->stats.bst_anchor = p_->bust_anchor;
}

bool MoonstoneEngine::debug_play_audio(const std::string& member, bool as_bgm) { return p_->load_audio(member, as_bgm); }

void MoonstoneEngine::debug_trigger_fx(const std::string& name) { p_->push_fx(name); }

int MoonstoneEngine::debug_audio_steps() const { return p_->stats.audio_steps; }

// ===========================================================================
// Rendering
// ===========================================================================
namespace {

// R12: nearest-neighbour scaled blit with optional horizontal mirror (bst bust composition).
void blit_scaled_mirror(SoftSurface& s, const Image& img, int dx, int dy, int dw, int dh, bool mirror, uint8_t opacity = 255) {
    if (img.width <= 0 || img.height <= 0 || dw <= 0 || dh <= 0 || img.bgra.size() < (size_t)img.width * img.height * 4) return;
    for (int y = 0; y < dh; ++y) {
        int sy = (int)((int64_t)y * img.height / dh); if (sy >= img.height) sy = img.height - 1;
        int ty = dy + y; if (ty < 0 || ty >= s.height) continue;
        for (int x = 0; x < dw; ++x) {
            int sx = (int)((int64_t)x * img.width / dw); if (sx >= img.width) sx = img.width - 1;
            if (mirror) sx = img.width - 1 - sx;
            int tx = dx + x; if (tx < 0 || tx >= s.width) continue;
            const uint8_t* p = &img.bgra[((size_t)sy * img.width + sx) * 4];
            uint8_t a = (uint8_t)(p[3] * opacity / 255);
            if (!a) continue;
            uint8_t* d = &s.rgba[((size_t)ty * s.width + tx) * 4];
            if (a == 255) { d[0] = p[2]; d[1] = p[1]; d[2] = p[0]; d[3] = 255; }
            else { int ia = 255 - a; d[0] = (uint8_t)((p[2] * a + d[0] * ia) / 255); d[1] = (uint8_t)((p[1] * a + d[1] * ia) / 255); d[2] = (uint8_t)((p[0] * a + d[2] * ia) / 255); d[3] = 255; }
        }
    }
}

void fit_blit(SoftSurface& s, const Image& img, int rx, int ry, int rw, int rh, uint8_t opacity = 255) {
    if (img.width <= 0 || img.height <= 0 || rw <= 0 || rh <= 0) return;
    int dw = rw, dh = rh;
    if ((int64_t)img.width * rh >= (int64_t)img.height * rw) dh = (int)((int64_t)img.height * rw / img.width);
    else dw = (int)((int64_t)img.width * rh / img.height);
    if (dw <= 0) dw = 1;
    if (dh <= 0) dh = 1;
    int dx = rx + (rw - dw) / 2, dy = ry + (rh - dh) / 2;
    s.blit_bgra_scaled(img, dx, dy, dw, dh, opacity);
}

}  // namespace

void MoonstoneEngine::set_pointer(int x, int y) {
    p_->pointer_x = x; p_->pointer_y = y;
    if (p_->wait_ == 2 && !p_->menu.empty()) {
        // menu rects are in the 800x600 script coordinate system; frame is 1280x720 (aspect-fit 960x720 at x=160)
        int sx = (int)((int64_t)(x - 160) * 800 / 960);
        int sy = (int)((int64_t)y * 600 / 720);
        for (size_t i = 0; i < p_->menu.size(); ++i) {
            const auto& e = p_->menu[i];
            if (e.w > 0 && e.h > 0 && sx >= e.x && sx < e.x + e.w && sy >= e.y && sy < e.y + e.h) { p_->hover = (int)i; break; }
        }
    }
}

void MoonstoneEngine::input(int key, bool down) {
    if (!down) return;
    if (p_->phase == 0) {
        if (key == 13 || key == 10) {
            p_->load_audio("-select.wav", false);   // R12: real WAV SE on menu confirm
            // Title: answer the VM menu with the hovered entry (default first = Start -> $10=1).
            if (p_->wait_ == 2 && !p_->menu.empty()) {
                int ix = p_->hover >= 0 && p_->hover < (int)p_->menu.size() ? p_->hover : 0;
                int id = p_->menu[(size_t)ix].id;
                vm_choose(id);
                if (p_->wait_ == 1) p_->phase = 1;
            } else if (p_->wait_ == 0) {
                vm_run();
                if (p_->wait_ == 1) p_->phase = 1;
            } else if (p_->wait_ == 3) {
                // ended: restart title
                vm_start("TITLE_START");
            }
        } else if (key == 32) {
            p_->phase = 2;  // info page
        } else if (key == 38 || key == 40) {
            if (p_->wait_ == 2 && !p_->menu.empty()) {
                int n = (int)p_->menu.size();
                p_->hover = (key == 40) ? (p_->hover + 1) % n : (p_->hover + n - 1) % n;
            }
        } else if (key == 27) {
            vm_start("TITLE_START");
        }
    } else if (p_->phase == 1) {
        if (key == 13 || key == 10 || key == 32) {
            // Story: advance the VM to the next page.
            if (p_->wait_ == 2) {
                int ix = p_->hover >= 0 && p_->hover < (int)p_->menu.size() ? p_->hover : 0;
                vm_choose(p_->menu[(size_t)ix].id);
            } else if (p_->wait_ == 1) {
                vm_advance();
            } else if (p_->wait_ == 0) {
                vm_run();
            }
            if (p_->wait_ == 3) p_->phase = 2;
            else if (p_->wait_ == 2) { /* choice menu: stays on story page */ }
        } else if (key == 38 || key == 40) {
            if (p_->wait_ == 2 && !p_->menu.empty()) {
                int n = (int)p_->menu.size();
                p_->hover = (key == 40) ? (p_->hover + 1) % n : (p_->hover + n - 1) % n;
            } else if (p_->wait_ == 1) {
                vm_advance();
            }
        } else if (key == 27) {
            vm_start("TITLE_START");
            p_->phase = 0;
        }
    } else {
        if (key == 13 || key == 10 || key == 27 || key == 32) p_->phase = 0;
    }
}

bool MoonstoneEngine::step(Frame& frame, AudioChunk& audio) {
    if (!p_->started) return false;
    ++p_->frames;
    audio = AudioChunk();
    // ---- R12: Ogg/WAV audio out (looped BGM + one-shot SE), presentation effects clock ----
    if (p_->have_bgm && !p_->bgm_pcm.pcm.empty()) {
        int ch = p_->bgm_pcm.channels > 0 ? p_->bgm_pcm.channels : 1;
        size_t total = p_->bgm_pcm.frames();
        const size_t chunk_frames = 2205;   // ~50ms @44.1k
        audio.sample_rate = p_->bgm_pcm.sample_rate; audio.channels = ch;
        audio.pcm.assign(chunk_frames * (size_t)ch, 0);
        for (size_t i = 0; i < chunk_frames; ++i) {
            size_t srcf = (p_->bgm_pos + i) % total;
            for (int c = 0; c < ch; ++c) audio.pcm[i * ch + c] = p_->bgm_pcm.pcm[srcf * ch + c];
        }
        p_->bgm_pos = (p_->bgm_pos + chunk_frames) % total;
        ++p_->stats.audio_steps;
    }
    if (p_->have_se && !p_->se_pcm.pcm.empty()) {
        int ch = p_->se_pcm.channels > 0 ? p_->se_pcm.channels : 1;
        size_t total = p_->se_pcm.frames();
        if (audio.pcm.empty()) { audio.sample_rate = p_->se_pcm.sample_rate; audio.channels = ch; audio.pcm.assign(2205 * (size_t)ch, 0); }
        size_t n = std::min<size_t>(2205, total - p_->se_pos);
        int ach = audio.channels > 0 ? audio.channels : 1;
        for (size_t i = 0; i < n; ++i) for (int c = 0; c < ach; ++c) {
            int mix = audio.pcm[i * ach + c] + p_->se_pcm.pcm[(p_->se_pos + i) * ch + std::min(c, ch - 1)];
            audio.pcm[i * ach + c] = (int16_t)std::max(-32768, std::min(32767, mix));
        }
        p_->se_pos += n;
        if (p_->se_pos >= total) { p_->have_se = false; p_->se_pos = 0; }
    }
    // effect animation clock
    if (!p_->fx.empty()) {
        ++p_->stats.fx_rendered_frames;
        for (auto& f : p_->fx) ++f.frames;
        p_->fx.erase(std::remove_if(p_->fx.begin(), p_->fx.end(), [](const MoonstoneEngine::Impl::Fx& f) { return f.frames >= f.dur; }), p_->fx.end());
    }
    p_->stats.fx_active = (int)p_->fx.size();
    SoftSurface s;
    s.reset(kScreenW, kScreenH);

    if (p_->phase == 0) {
        // ---- title: title.png (VM #SCREEN=) + title_sel0.png (VM #LOADPNG slot 2) alpha overlay ----
        s.clear(0, 0, 0, 255);
        std::string tname = ends_with(lower_ascii(p_->cur_screen_png), ".png") ? p_->cur_screen_png : std::string("title.png");
        bool drew = false;
        if (auto bg = p_->get_png(tname)) { fit_blit(s, *bg, 0, 0, kScreenW, kScreenH, 255); drew = true; }
        auto sit = p_->loaded_slot.find(2);
        if (sit != p_->loaded_slot.end()) {
            if (auto ov = p_->get_png(sit->second)) fit_blit(s, *ov, 0, 0, kScreenW, kScreenH, 255);
        }
        if (!drew) {
            s.fill_rect(0, 0, kScreenW, kScreenH, 24, 18, 40, 255);
        }
        // hovered menu entry marker (menu rects are 800x600 script coordinates -> mapped to the 960x720 aspect-fit box)
        if (p_->wait_ == 2 && !p_->menu.empty() && p_->glyph) {
            const auto& e = p_->menu[(size_t)(p_->hover >= 0 && p_->hover < (int)p_->menu.size() ? p_->hover : 0)];
            int mx = 160 + e.x * 960 / 800, my = e.y * 720 / 600, mw = e.w * 960 / 800, mh = e.h * 720 / 600;
            s.fill_rect(mx, my, mw, 2, 255, 230, 140, 220);
            s.fill_rect(mx, my + mh - 2, mw, 2, 255, 230, 140, 220);
            SoftTextStyle st; st.size = 20; st.r = 255; st.g = 240; st.b = 200; st.shadow = true;
            std::string hint = "Moonstone VM: title menu id=" + std::to_string(e.id) + "  [Enter] start  [Esc] reset  [Space] info";
            soft_draw_text(s, p_->glyph, hint, 24, kScreenH - 30, kScreenW - 48, st, 1);
        }
        s.to_frame(frame);
        return true;
    }

    if (p_->phase == 1) {
        // ---- story page: VM-driven PNG (CG > bg > screen) + text box + page text ----
        s.clear(8, 8, 14, 255);
        bool drew = false;
        auto try_draw = [&](const std::string& name) -> bool {
            if (name.empty()) return false;
            auto img = p_->get_png(name);
            if (!img) return false;
            fit_blit(s, *img, 0, 0, kScreenW, kScreenH, 255);
            return true;
        };
        if (p_->cur_evt_png.size() && try_draw(p_->cur_evt_png)) drew = true;
        else if (p_->cur_bg_png.size() && try_draw(p_->cur_bg_png)) drew = true;
        else if (p_->cur_screen_png.size() && lower_ascii(p_->cur_screen_png) != "black.png" && try_draw(p_->cur_screen_png)) drew = true;
        if (!drew) {
            for (int y = 0; y < kScreenH; ++y) s.fill_rect(0, y, kScreenW, 1, (uint8_t)(12 + y / 12), (uint8_t)(14 + y / 20), (uint8_t)(30 + y / 10), 255);
        }
        // ---- R12: bst bust composite (anchor left/center/right from symbol suffix, zoom, mirror) ----
        if (p_->bust_img && p_->bust_img->width > 0 && !p_->bust_img->bgra.empty()) {
            const Image& bi = *p_->bust_img;
            float zoom = p_->bust_zoom; if (zoom < 1.0f) zoom = 1.0f; if (zoom > 2.5f) zoom = 2.5f;
            int dh = (int)(kScreenH * 0.98f * zoom);
            int dw = (int)((int64_t)bi.width * dh / bi.height);
            if (dw > kScreenW * 2) { dw = kScreenW * 2; dh = (int)((int64_t)bi.height * dw / bi.width); }
            int dx = p_->bust_anchor < 0 ? 0 : (p_->bust_anchor > 0 ? kScreenW - dw : (kScreenW - dw) / 2);
            int dy = kScreenH - dh + 20;
            blit_scaled_mirror(s, *p_->bust_img, dx, dy, dw, dh, p_->bust_mirror, 255);
        }
        // message box
        s.fill_rect(36, 430, kScreenW - 72, 252, 8, 8, 24, 190);
        s.fill_rect(36, 430, kScreenW - 72, 2, 170, 150, 220, 200);
        s.fill_rect(36, 680, kScreenW - 72, 2, 170, 150, 220, 200);
        if (p_->glyph) {
            if (!p_->speaker.empty()) {
                s.fill_rect(52, 392, 80 + (int)p_->speaker.size() * 2, 42, 64, 26, 70, 235);
                SoftTextStyle sp; sp.size = 24; sp.r = 255; sp.g = 232; sp.b = 210; sp.shadow = true;
                soft_draw_text(s, p_->glyph, p_->speaker, 68, 399, 520, sp, 1);
            }
            SoftTextStyle sty; sty.size = 22; sty.r = 244; sty.g = 240; sty.b = 250; sty.line_height = 33;
            std::string body = p_->page_text;
            if (p_->wait_ == 2 && !p_->menu.empty()) {
                // choice prompt: list the selectable ids below the page text
                std::string ch;
                for (const auto& e : p_->menu) ch += (ch.empty() ? "" : "   ") + std::string("[") + std::to_string(e.id) + (e.id == 1 ? ":Start]" : e.id == 3 ? ":Config]" : e.id == 4 ? ":Extra]" : e.id == 6 ? ":Exit]" : "]");
                body += "\n" + ch;
            }
            if (body.empty()) body = "(no text)";
            soft_draw_text(s, p_->glyph, body, 60, 444, kScreenW - 120, sty, 7);
            SoftTextStyle ft; ft.size = 16; ft.r = 190; ft.g = 186; ft.b = 214;
            std::string foot = p_->scripts[(size_t)std::max(0, p_->cur_script)].name + "  page " + std::to_string(p_->pages_seen) + "  pc=" + std::to_string(p_->pc) +
                               "  [Enter/Space] next  [Esc] title  wait=" + std::to_string(p_->wait_);
            soft_draw_text(s, p_->glyph, foot, 48, 696, kScreenW - 96, ft, 1);
        }
        // ---- R12: presentation effects on the composed story frame (fade / shake / flash / wait) ----
        {
            bool shake = false; int fadeA = 0, flashA = 0;
            for (const auto& f : p_->fx) {
                float t = (float)f.frames / (float)std::max(1, f.dur);
                if (f.name == "SHAKE" || f.name == "SHAKE2" || f.name == "QUAKE") shake = true;
                else if (f.name == "FADEOUT" || f.name == "FADE") fadeA = std::max(fadeA, (int)(210 * t));
                else if (f.name == "FLASH" || f.name == "FLASH_WHITE") flashA = std::max(flashA, (int)(220 * (1.0f - t)));
            }
            if (shake && (int)s.rgba.size() == kScreenW * kScreenH * 4) {
                std::vector<uint8_t> copy = s.rgba;
                int dx = ((p_->frames & 1) ? 1 : -1) * 14;
                for (int y = 0; y < kScreenH; ++y) {
                    for (int x = 0; x < kScreenW; ++x) {
                        uint8_t* d = &s.rgba[((size_t)y * kScreenW + x) * 4];
                        int sx = x - dx;
                        if (sx < 0 || sx >= kScreenW) { d[0] = d[1] = d[2] = 0; d[3] = 255; continue; }
                        memcpy(d, &copy[((size_t)y * kScreenW + sx) * 4], 4);
                    }
                }
            }
            if (fadeA > 0 || flashA > 0) {
                for (size_t i = 0; i + 3 < s.rgba.size(); i += 4) {
                    if (fadeA > 0) { s.rgba[i] = (uint8_t)(s.rgba[i] * (255 - fadeA) / 255); s.rgba[i + 1] = (uint8_t)(s.rgba[i + 1] * (255 - fadeA) / 255); s.rgba[i + 2] = (uint8_t)(s.rgba[i + 2] * (255 - fadeA) / 255); }
                    if (flashA > 0) { s.rgba[i] = (uint8_t)(s.rgba[i] + (255 - s.rgba[i]) * flashA / 255); s.rgba[i + 1] = (uint8_t)(s.rgba[i + 1] + (255 - s.rgba[i + 1]) * flashA / 255); s.rgba[i + 2] = (uint8_t)(s.rgba[i + 2] + (255 - s.rgba[i + 2]) * flashA / 255); }
                }
            }
            if (!p_->fx.empty() && p_->glyph) {
                SoftTextStyle fxst; fxst.size = 16; fxst.r = 255; fxst.g = 230; fxst.b = 150;
                std::string nm; for (const auto& f : p_->fx) { if (!nm.empty()) nm += "+"; nm += f.name; }
                soft_draw_text(s, p_->glyph, "FX: " + nm, 48, 8, kScreenW - 96, fxst, 1);
            }
        }
        s.to_frame(frame);
        return true;
    }

    // ---- phase 2: info page ----
    s.clear(14, 16, 22, 255);
    s.fill_rect(0, 0, kScreenW, 72, 30, 44, 60, 255);
    s.fill_rect(48, 92, kScreenW - 96, 2, 120, 180, 240, 255);
    if (p_->glyph) {
        SoftTextStyle h; h.size = 34; h.r = 240; h.g = 244; h.b = 255; h.shadow = true;
        soft_draw_text(s, p_->glyph, "Moonstone — DATA$TOP (" + p_->stats.found_file + ")", 48, 18, kScreenW - 96, h, 1);
        SoftTextStyle sty; sty.size = 20; sty.r = 228; sty.g = 234; sty.b = 245; sty.line_height = 30;
        const MoonstoneVmStats& V = p_->stats.vm;
        std::ostringstream os;
        os << "archives=" << p_->stats.archives_opened << "  records=" << p_->stats.records << "  png=" << p_->stats.png
           << "  txt=" << p_->stats.txt << "  ogg=" << p_->stats.ogg << "  wav=" << p_->stats.wav << "  other=" << p_->stats.other
           << "  sig_ok=" << p_->stats.sig_verified << "\n";
        for (const auto& a : p_->stats.arcs) {
            os << a.file << "  recs=" << a.records << "  png=" << a.png << " txt=" << a.txt << " ogg=" << a.ogg << " wav=" << a.wav
               << " other=" << (a.other + a.pre + a.exe) << "  contiguous=" << (a.contiguous ? "yes" : "no") << "\n";
        }
        os << "script .txt: files=" << p_->stats.script_files << "  lines=" << p_->stats.script_lines << "  chars=" << p_->stats.script_chars
           << "   [cn overlay: files=" << p_->stats.overlay_files << " lines=" << p_->stats.overlay_lines << "]\n";
        os << "VM: scripts=" << V.scripts_indexed << " labels=" << V.labels_indexed << " steps=" << V.steps << " pages=" << V.pages
           << " branches=" << V.branches << " (taken " << V.branches_taken << "/skip " << V.branches_skipped << ") gotos=" << V.gotos
           << " calls=" << V.calls << " returns=" << V.returns << "\n";
        os << "PNG: passthrough=" << p_->stats.png_passthrough_ok << " decoded=" << p_->stats.png_decoded << " title=" << p_->stats.title_w << "x" << p_->stats.title_h
           << " cg=" << p_->stats.cg_w << "x" << p_->stats.cg_h << " bg=" << p_->stats.bg_w << "x" << p_->stats.bg_h
           << " evt=" << p_->stats.evt_png_members << " bg=" << p_->stats.bg_png_members << " bst=" << p_->stats.bst_png_members << "\n";
        os << "vm: " << p_->stats.vm_status << "  .mts files=" << p_->stats.mts_files << " (not claimed)\n";
        os << "R12 bst: members=" << p_->bst_names.size() << " refs=" << p_->stats.bst_refs << " resolved=" << p_->stats.bst_resolved << " missing=" << p_->stats.bst_missing
           << " decoded=" << p_->stats.bst_decoded << " (" << p_->stats.bst_w << "x" << p_->stats.bst_h << ") anchor=" << p_->stats.bst_anchor << " mirror=" << (p_->bust_mirror ? 1 : 0) << "\n";
        os << "R12 audio: bgm=" << p_->stats.bgm_member << " " << p_->stats.bgm_rate << "Hz ch=" << p_->stats.bgm_channels << " frames=" << p_->stats.bgm_frames
           << " peak=" << p_->stats.bgm_peak << "  se=" << p_->stats.se_member << " peak=" << p_->stats.se_peak << " steps=" << p_->stats.audio_steps << "\n";
        os << "R12 fx: commands=" << p_->stats.fx_commands << " active=" << p_->stats.fx_active << " rendered_frames=" << p_->stats.fx_rendered_frames << " last=" << p_->stats.fx_last << "\n";
        os << "\nSample: " << p_->stats.vm_status << "\n\n";
        for (const auto& l : p_->stats.sample_lines) {
            std::string t = l;
            if (t.size() > 92) { size_t cut = 92; while (cut > 0 && ((uint8_t)t[cut] & 0xc0) == 0x80) --cut; t = t.substr(0, cut) + "..."; }
            os << t << "\n";
        }
        soft_draw_text(s, p_->glyph, os.str(), 56, 104, kScreenW - 112, sty, 22);
    }
    s.to_frame(frame);
    return true;
}

}  // namespace vgemu

#include "vgemu/engine.h"
namespace vgemu {
REGISTER_ENGINE(MoonstoneEngine, "moonstone", "Moonstone (DATA$TOP)");
}  // namespace vgemu
