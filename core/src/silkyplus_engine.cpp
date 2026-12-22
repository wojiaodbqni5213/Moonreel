// Moonreel core — Silky's PLUS engine adapter (implementation).
// Clean-room C++17 from retail-data analysis; see header for format facts.
#include "vgemu/silkyplus_engine.h"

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
uint32_t rd32be(const uint8_t* p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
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
std::string cp932_to_utf8(const uint8_t* data, size_t size) {
#ifdef _WIN32
    if (size == 0) return {};
    int wn = MultiByteToWideChar(932, 0, (const char*)data, (int)size, nullptr, 0);
    if (wn <= 0) return std::string((const char*)data, size);
    std::wstring w((size_t)wn, wchar_t(0));
    MultiByteToWideChar(932, 0, (const char*)data, (int)size, &w[0], wn);
    int un = WideCharToMultiByte(CP_UTF8, 0, w.data(), wn, nullptr, 0, nullptr, nullptr);
    if (un <= 0) return std::string((const char*)data, size);
    std::string out((size_t)un, char(0));
    WideCharToMultiByte(CP_UTF8, 0, w.data(), wn, &out[0], un, nullptr, nullptr);
    return out;
#else
    return std::string((const char*)data, size);
#endif
}

struct SpEntry {
    uint8_t raw_name_len = 0;
    std::vector<uint8_t> raw_name;
    std::string name;       // decoded (best effort, CP932 → UTF-8)
    bool ascii_only = false;
    uint32_t stored = 0, unpacked = 0, offset = 0;
    std::string magic;
};
struct SpArchive {
    std::string file, path;
    int encode = -1;
    uint32_t index_size = 0;
    int key = -1;
    std::vector<SpEntry> entries;
};

bool is_name_byte(uint8_t c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == '.' || c == '-' || c == '/';
}

bool parse_arc(const std::string& path, SpArchive& arc, std::string* err) {
    FILE* f = open_file_utf8(path, "rb");
    if (!f) { if (err) *err = "cannot open"; return false; }
    uint8_t hdr[4];
    if (fread(hdr, 1, 4, f) != 4) { fclose(f); if (err) *err = "short header"; return false; }
    uint32_t isz = rd32le(hdr);
    arc.index_size = isz;
    if (isz < 8 || isz > 32u * 1024 * 1024) { fclose(f); if (err) *err = "bad index size"; return false; }
    std::vector<uint8_t> idx(isz);
    if (fread(idx.data(), 1, isz, f) != isz) { fclose(f); if (err) *err = "short index"; return false; }
    size_t pos = 0;
    while (pos < isz) {
        uint8_t nl = idx[pos];
        if (nl == 0 || pos + 1 + (size_t)nl + 12 > isz) { fclose(f); if (err) *err = "index record overrun"; return false; }
        SpEntry e;
        e.raw_name_len = nl;
        e.raw_name.assign(idx.begin() + (ptrdiff_t)pos + 1, idx.begin() + (ptrdiff_t)(pos + 1 + nl));
        const uint8_t* p = idx.data() + pos + 1 + nl;
        e.stored = rd32be(p); e.unpacked = rd32be(p + 4); e.offset = rd32be(p + 8);
        arc.entries.push_back(std::move(e));
        pos += 1 + (size_t)nl + 12;
    }
    // recover per-archive name obfuscation constant K (plain[i] = byte - K - i)
    int best_k = -1; double best_score = -1;
    for (int k = 0; k < 256; ++k) {
        int good = 0, total = 0;
        for (const auto& e : arc.entries) {
            for (size_t i = 0; i < e.raw_name.size(); ++i) {
                uint8_t c = (uint8_t)(e.raw_name[i] - k - (int)i);
                ++total;
                if (is_name_byte(c) || c >= 0x80) ++good;
            }
        }
        (void)good; (void)total;
        // Prefer keys that yield names ending in ".<3-4 uppercase letters>" (extensions) —
        // far more selective than raw printable ratio for archives with SJIS names.
        double score = 0;
        for (const auto& e : arc.entries) {
            std::vector<uint8_t> d(e.raw_name.size());
            for (size_t i = 0; i < e.raw_name.size(); ++i) d[i] = (uint8_t)(e.raw_name[i] - k - (int)i);
            size_t dot = d.size();
            for (size_t i = d.size(); i-- > 0;) if (d[i] == '.') { dot = i; break; }
            if (dot < d.size() && d.size() - dot >= 3 && d.size() - dot <= 5) {
                bool ok = true;
                for (size_t i = dot + 1; i < d.size(); ++i) if (!(d[i] >= 'A' && d[i] <= 'Z') && !(d[i] >= '0' && d[i] <= '9')) { ok = false; break; }
                if (ok) score += 20;
            }
            // small bonus for purely alphanumeric names
            bool alnum = !d.empty(); int printable = 0;
            for (uint8_t c : d) { if (is_name_byte(c)) ++printable; }
            if (alnum && printable == (int)d.size()) score += 3;
        }
        if (score > best_score) { best_score = score; best_k = k; }
    }
    arc.key = best_k;
    for (auto& e : arc.entries) {
        std::vector<uint8_t> d(e.raw_name.size());
        bool ascii = true;
        for (size_t i = 0; i < e.raw_name.size(); ++i) {
            uint8_t c = (uint8_t)(e.raw_name[i] - best_k - (int)i);
            d[i] = c;
            if (c < 0x20 || c >= 0x7f) ascii = false;
        }
        e.ascii_only = ascii;
        e.name = cp932_to_utf8(d.data(), d.size());
        // classify by magic of payload (only raw archives are meaningful)
        if (arc.encode != 1) {
            if (seek64(f, (int64_t)e.offset) == 0) {
                uint8_t m[4] = {0, 0, 0, 0};
                size_t n = fread(m, 1, 4, f);
                if (n == 4) {
                    if (memcmp(m, "AKB ", 4) == 0 || memcmp(m, "AKB+", 4) == 0) e.magic = "AKB";
                    else if (memcmp(m, "OggS", 4) == 0) e.magic = "OGG";
                    else if (memcmp(m, "RIFF", 4) == 0) e.magic = "RIFF";
                    else { char hex[8]; snprintf(hex, sizeof(hex), "%02x%02x%02x%02x", m[0], m[1], m[2], m[3]); e.magic = hex; }
                }
            }
        }
    }
    fclose(f);
    arc.file = path.substr(path.find_last_of("/\\") + 1);
    arc.path = path;
    return true;
}

struct XmlArchive { std::string file; int encode = -1; std::string title; };

std::vector<XmlArchive> parse_fileinfo(const std::string& xml) {
    std::vector<XmlArchive> out;
    size_t pos = 0;
    while (true) {
        size_t a = xml.find('<', pos);
        if (a == std::string::npos) break;
        size_t b = xml.find('>', a);
        if (b == std::string::npos) break;
        std::string tag = xml.substr(a + 1, b - a - 1);
        if (tag.size() > 7 && tag.substr(tag.size() - 7) == "Archive") {
            size_t close = xml.find("</" + tag + ">", b);
            if (close == std::string::npos) { pos = b + 1; continue; }
            std::string body = xml.substr(b + 1, close - b - 1);
            XmlArchive xa;
            auto tagval = [&](const std::string& t) -> std::string {
                size_t ta = body.find("<" + t + ">");
                if (ta == std::string::npos) return {};
                size_t tb = body.find("</" + t + ">", ta);
                if (tb == std::string::npos) return {};
                return trim_str(body.substr(ta + t.size() + 2, tb - ta - t.size() - 2));
            };
            xa.file = tagval("File");
            std::string enc = tagval("Encode");
            if (!enc.empty()) xa.encode = atoi(enc.c_str());
            if (!xa.file.empty()) out.push_back(xa);
            pos = close + tag.size() + 3;
        } else pos = b + 1;
    }
    return out;
}

}  // namespace

struct SilkyPlusEngine::Impl {
    std::string root;
    bool started = false;
    std::string err, log;
    SilkyPlusStats stats;
    std::vector<SpArchive> arcs;
    SoftGlyphRaster glyph;
    int phase = 0, frames = 0;
    int pointer_x = 0, pointer_y = 0;
};

SilkyPlusEngine::SilkyPlusEngine() : p_(new Impl()) {}
SilkyPlusEngine::~SilkyPlusEngine() = default;
void SilkyPlusEngine::set_glyph_raster(SoftGlyphRaster raster) { p_->glyph = std::move(raster); }
const SilkyPlusStats& SilkyPlusEngine::stats() const { return p_->stats; }
const std::string& SilkyPlusEngine::log_text() const { return p_->log; }
int SilkyPlusEngine::phase() const { return p_->phase; }
bool SilkyPlusEngine::exited() const { return false; }
std::string SilkyPlusEngine::last_error() const { return p_->err; }

int SilkyPlusEngine::probe(const GameSource& src) const {
    std::vector<uint8_t> b;
    if (!src.read_file("FileInfo.xml", b) || b.empty()) return 0;
    std::string x((const char*)b.data(), b.size());
    int score = 0;
    if (x.find("<GameFile>") != std::string::npos) score += 30;
    if (x.find("<ScriptArchive>") != std::string::npos) score += 30;
    if (x.find("<LayerArchive>") != std::string::npos) score += 30;
    if (x.find("<DataArchive>") != std::string::npos) score += 10;
    return std::min(100, score);
}

bool SilkyPlusEngine::start(const GameSource& src, std::string* err) {
    p_->root = src.root; p_->err.clear(); p_->log.clear(); p_->stats = SilkyPlusStats(); p_->arcs.clear(); p_->phase = 0; p_->frames = 0;
    VgemuConfig cfg;
    if (!load_vgemu_config(src.root, cfg)) { p_->err = std::string("vgemu_config: ") + cfg.error; if (err) *err = p_->err; return false; }
    std::vector<uint8_t> xb;
    if (!src.read_file("FileInfo.xml", xb) || xb.empty()) { p_->err = "missing FileInfo.xml"; if (err) *err = p_->err; return false; }
    std::string xml((const char*)xb.data(), xb.size());
    std::vector<XmlArchive> xa = parse_fileinfo(xml);
    p_->stats.xml_archives = (int)xa.size();
    std::string title;
    for (const auto& x : xa) {
        std::string path = src.root + "/" + x.file;
        p_->log += "xml arc " + x.file + " encode=" + std::to_string(x.encode) + "\n";
        if (!path_exists_utf8(path)) { p_->log += "  missing on disk\n"; continue; }
        SpArchive arc; arc.encode = x.encode; std::string e;
        if (!parse_arc(path, arc, &e)) { p_->log += "  parse failed: " + e + "\n"; continue; }
        ++p_->stats.archives_opened;
        SilkyPlusArchiveStat st;
        st.file = x.file; st.encode = x.encode; st.index_size = arc.index_size; st.entries = (int)arc.entries.size(); st.name_key = arc.key;
        for (const auto& en : arc.entries) {
            if (en.ascii_only) ++st.ascii_names;
            if (en.magic == "AKB") ++p_->stats.akb_entries;
            if (lower_ascii(x.file).find("script") != std::string::npos) ++p_->stats.script_entries;
            if (lower_ascii(x.file).find("voice") != std::string::npos) ++p_->stats.voice_entries;
            if (en.ascii_only && p_->stats.sample_names.size() < 24) p_->stats.sample_names.push_back(en.name);
        }
        p_->stats.entries += (int)arc.entries.size();
        p_->stats.ascii_names += st.ascii_names;
        if (!arc.entries.empty()) {
            st.first_payload_offset = arc.entries[0].offset;
            st.first_magic = arc.entries[0].magic.empty() ? "(encode=1 payload)" : arc.entries[0].magic;
        }
        p_->stats.arcs.push_back(st);
        p_->log += "  " + x.file + " entries=" + std::to_string(arc.entries.size()) + " key=" + std::to_string(arc.key) + " ascii_names=" + std::to_string(st.ascii_names) + " first_magic=" + st.first_magic + "\n";
        p_->arcs.push_back(std::move(arc));
    }
    // title from GameExe name or folder name heuristic
    p_->stats.title = "Silky's PLUS";
    size_t sl = src.root.find_last_of("/\\");
    if (sl != std::string::npos && sl + 1 < src.root.size()) p_->stats.title += " — " + src.root.substr(sl + 1);
    p_->stats.note = "Encode=1 payload transform (script.arc/data.arc text) and AKB image decode NOT implemented; PARTIAL (index/names only)";
    p_->log += p_->stats.note + "\n";
    p_->started = true;
    if (err) err->clear();
    return true;
}

std::vector<std::string> SilkyPlusEngine::debug_list_names(const std::string& arc_name, int limit) const {
    std::vector<std::string> out;
    for (const auto& a : p_->arcs) {
        if (lower_ascii(a.file) != lower_ascii(arc_name)) continue;
        for (const auto& e : a.entries) {
            if ((int)out.size() >= limit) break;
            if (e.ascii_only) out.push_back(e.name);
        }
    }
    return out;
}

void SilkyPlusEngine::input(int key, bool down) {
    if (!down) return;
    if (key == 13 || key == 32 || key == 10) p_->phase = 1 - p_->phase;
    else if (key == 27) p_->phase = 0;
}
void SilkyPlusEngine::set_pointer(int x, int y) { (void)x; (void)y; }

bool SilkyPlusEngine::step(Frame& frame, AudioChunk& audio) {
    if (!p_->started) return false;
    ++p_->frames;
    audio = AudioChunk();
    SoftSurface s; s.reset(kScreenW, kScreenH);
    s.clear(24, 18, 34, 255);
    s.fill_rect(0, 0, kScreenW, 90, 44, 32, 66, 255);
    s.fill_rect(64, 104, kScreenW - 128, 2, 200, 180, 240, 255);
    if (p_->glyph) {
        SoftTextStyle h; h.size = 38; h.r = 245; h.g = 240; h.b = 255; h.shadow = true;
        soft_draw_text(s, p_->glyph, p_->stats.title, 72, 26, kScreenW - 144, h, 1);
        SoftTextStyle sty; sty.size = 22; sty.r = 232; sty.g = 226; sty.b = 245; sty.line_height = 34;
        std::ostringstream os;
        os << "FileInfo.xml archives=" << p_->stats.xml_archives << " opened=" << p_->stats.archives_opened << " entries=" << p_->stats.entries << "\n";
        os << "layer AKB entries=" << p_->stats.akb_entries << "  ascii names recovered=" << p_->stats.ascii_names << "\n\n";
        for (const auto& a : p_->stats.arcs) {
            os << a.file << "  entries=" << a.entries << "  key=" << a.name_key << "  encode=" << a.encode << "  first=" << a.first_magic << "\n";
        }
        os << "\n";
        for (size_t i = 0; i < p_->stats.sample_names.size() && i < (p_->phase == 0 ? 5u : 12u); ++i) os << p_->stats.sample_names[i] << "\n";
        os << "\n" << p_->stats.note << "\nEnter: more names  Esc: back";
        soft_draw_text(s, p_->glyph, os.str(), 72, 128, kScreenW - 144, sty, 14);
    }
    s.to_frame(frame);
    return true;
}

}  // namespace vgemu

#include "vgemu/engine.h"
namespace vgemu {
REGISTER_ENGINE(SilkyPlusEngine, "silkyplus", "Silky's PLUS (FileInfo.xml/ARC)");
}  // namespace vgemu
