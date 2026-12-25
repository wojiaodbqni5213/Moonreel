// Moonreel core — Moonstone engine adapter (DATA$TOP) implementation.
// Clean-room C++17 from retail-data analysis of D:/那一天，去往何方 (see header).
#include "vgemu/moonstone_engine.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

#include "vgemu/fsutil.h"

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

}  // namespace

struct MoonstoneEngine::Impl {
    bool started = false;
    std::string err, log;
    MoonstoneStats stats;
    SoftGlyphRaster glyph;
};

MoonstoneEngine::MoonstoneEngine() : p_(new Impl()) {}
MoonstoneEngine::~MoonstoneEngine() = default;
const MoonstoneStats& MoonstoneEngine::stats() const { return p_->stats; }
const std::string& MoonstoneEngine::log_text() const { return p_->log; }
std::string MoonstoneEngine::last_error() const { return p_->err; }
void MoonstoneEngine::set_glyph_raster(SoftGlyphRaster raster) { p_->glyph = std::move(raster); }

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

    for (const auto& rel : roots) {
        std::string path = src.root + "/" + rel;
        DtArchive arc;
        std::string why;
        if (!parse_datatop(path, arc, &why)) { p_->log += "arc " + rel + " not DATA$TOP: " + why + "\n"; continue; }
        std::string lfile = lower_ascii(rel);
        bool is_overlay = lfile.find("_cn") != std::string::npos;
        bool is_media = is_overlay ? false : (lfile.find("bgm") != std::string::npos || lfile.find("voice") != std::string::npos);
        ++p_->stats.archives_opened;
        MoonstoneArchiveStat st;
        st.file = rel; st.size = arc.file_size; st.count_field = arc.count_field; st.records = (int)arc.recs.size();
        FILE* f = open_file_utf8(path, "rb");
        for (const auto& r : arc.recs) {
            std::string ext = ext_of(r.name);
            if (ext == ".png") ++st.png;
            else if (ext == ".txt") ++st.txt;
            else if (ext == ".ogg") ++st.ogg;
            else if (ext == ".wav") ++st.wav;
            else if (ext == ".pre") ++st.pre;
            else if (ext == ".exe") ++st.exe;
            else ++st.other;
            if (r.offset2 != r.offset) ++st.bad_offsets;
            uint64_t end = (uint64_t)r.offset + r.size;
            if (f && end <= arc.file_size) {
                uint8_t m[4] = {0, 0, 0, 0};
                bool ok = seek64(f, (int64_t)arc.base + (int64_t)r.offset) == 0 && fread(m, 1, 4, f) == 4;
                if (ok) {
                    bool match = false;
                    if (ext == ".png") match = m[0] == 0x89 && m[1] == 'P' && m[2] == 'N' && m[3] == 'G';
                    else if (ext == ".ogg") match = memcmp(m, "OggS", 4) == 0;
                    else if (ext == ".wav") match = memcmp(m, "RIFF", 4) == 0;
                    else if (ext == ".txt") match = (m[0] >= 0x20 || m[0] == '\r' || m[0] == '\n') || m[0] >= 0x80;
                    else match = true;
                    if (match) ++st.sig_ok;
                }
            }
            if (ext == ".txt" && !is_media && r.size > 0 && r.size <= 8u * 1024 * 1024 && f && end <= arc.file_size) {
                std::vector<uint8_t> raw(r.size);
                bool rdok = seek64(f, (int64_t)arc.base + (int64_t)r.offset) == 0 && fread(raw.data(), 1, raw.size(), f) == raw.size();
                if (rdok) {
                    unsigned cp = is_overlay ? 936u : 932u;
                    std::string txt = cp_to_utf8(raw.data(), raw.size(), cp);
                    uint64_t lines = 0, chars = 0;
                    std::vector<std::string> local;
                    bool want_sample = !is_overlay && r.name == "txt\\0001.txt";
                    count_text_lines(txt, lines, chars, want_sample ? &local : nullptr, 14);
                    if (is_overlay) { ++p_->stats.overlay_files; p_->stats.overlay_lines += lines; p_->stats.overlay_chars += chars; }
                    else { ++p_->stats.script_files; p_->stats.script_lines += lines; p_->stats.script_chars += chars; st.text_lines += lines; st.text_chars += chars; }
                    if (want_sample && p_->stats.sample_lines.empty())
                        for (const auto& l : local) p_->stats.sample_lines.push_back(l);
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
    if (p_->stats.archives_opened == 0) { p_->err = "no parseable DATA$TOP archive"; if (err) *err = p_->err; return false; }
    p_->stats.found_file = p_->stats.arcs[0].file;
    p_->stats.probe_score = 100;
    p_->stats.note = "PARTIAL: DATA$TOP index/classification + plaintext .txt script harvest; custom *011/*010 blobs, .mts, script VM and title CG not implemented";
    p_->log += p_->stats.note + "\n";
    p_->started = true;
    if (err) err->clear();
    return true;
}

bool MoonstoneEngine::step(Frame& frame, AudioChunk& audio) {
    if (!p_->started) return false;
    audio = AudioChunk();
    SoftSurface s; s.reset(kScreenW, kScreenH);
    s.clear(14, 16, 22, 255);
    s.fill_rect(0, 0, kScreenW, 72, 30, 44, 60, 255);
    s.fill_rect(48, 92, kScreenW - 96, 2, 120, 180, 240, 255);
    if (p_->glyph) {
        SoftTextStyle h; h.size = 34; h.r = 240; h.g = 244; h.b = 255; h.shadow = true;
        soft_draw_text(s, p_->glyph, "Moonstone — DATA$TOP (" + p_->stats.found_file + ")", 48, 18, kScreenW - 96, h, 1);
        SoftTextStyle sty; sty.size = 20; sty.r = 228; sty.g = 234; sty.b = 245; sty.line_height = 30;
        std::ostringstream os;
        os << "archives=" << p_->stats.archives_opened << "  records=" << p_->stats.records << "  png=" << p_->stats.png
           << "  txt=" << p_->stats.txt << "  ogg=" << p_->stats.ogg << "  wav=" << p_->stats.wav << "  other=" << p_->stats.other
           << "  sig_ok=" << p_->stats.sig_verified << "\n";
        for (const auto& a : p_->stats.arcs) {
            os << a.file << "  recs=" << a.records << "  png=" << a.png << " txt=" << a.txt << " ogg=" << a.ogg << " wav=" << a.wav
               << " other=" << (a.other + a.pre + a.exe) << "  contiguous=" << (a.contiguous ? "yes" : "no") << "\n";
        }
        os << "script .txt: files=" << p_->stats.script_files << "  lines=" << p_->stats.script_lines << "  chars=" << p_->stats.script_chars
           << "   [cn overlay: files=" << p_->stats.overlay_files << " lines=" << p_->stats.overlay_lines << " chars=" << p_->stats.overlay_chars << "]\n";
        os << "\nSample: data.pak txt\\0001.txt (decoded Shift-JIS):\n\n";
        for (const auto& l : p_->stats.sample_lines) {
            std::string t = l;
            if (t.size() > 92) { size_t cut = 92; while (cut > 0 && ((uint8_t)t[cut] & 0xc0) == 0x80) --cut; t = t.substr(0, cut) + "..."; }
            os << t << "\n";
        }
        soft_draw_text(s, p_->glyph, os.str(), 56, 108, kScreenW - 112, sty, 22);
    }
    s.to_frame(frame);
    return true;
}

}  // namespace vgemu

#include "vgemu/engine.h"
namespace vgemu {
REGISTER_ENGINE(MoonstoneEngine, "moonstone", "Moonstone (DATA$TOP)");
}  // namespace vgemu
