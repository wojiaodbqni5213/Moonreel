// Moonreel core — AliceSoft System 1-3 ("system3-sdl2" family) probe-only adapter.
// See header for scope/licence facts. Clean-room C++17; no GPL code copied.
#include "vgemu/system3_engine.h"

#include <algorithm>
#include <cstring>
#include <set>

#include "vgemu/fsutil.h"

namespace vgemu {
namespace {

std::string lower_ascii(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

bool starts_with(const std::string& s, const char* p) {
    size_t n = std::strlen(p);
    return s.size() >= n && s.compare(0, n, p) == 0;
}
bool ends_with(const std::string& s, const char* p) {
    size_t n = std::strlen(p);
    return s.size() >= n && s.compare(s.size() - n, n, p) == 0;
}

// system3-sdl2 port config: "system3.ini" with a [config] section and a game= key.
bool ini_is_system3_port(const std::vector<uint8_t>& raw) {
    std::string s((const char*)raw.data(), raw.size());
    std::string l = lower_ascii(s);
    if (l.find("[config]") == std::string::npos) return false;
    size_t p = l.find("\ngame");
    if (p != std::string::npos) {
        size_t eq = l.find('=', p + 1);
        size_t nl = l.find('\n', p + 1);
        if (eq != std::string::npos && (nl == std::string::npos || eq < nl) && eq + 1 < l.size()) return true;
    }
    return false;
}

}  // namespace

struct System3Engine::Impl {
    System3ProbeInfo info;
    std::string err;
};

System3Engine::System3Engine() : p_(new Impl()) {}
System3Engine::~System3Engine() = default;
const System3ProbeInfo& System3Engine::probe_info() const { return p_->info; }
std::string System3Engine::last_error() const { return p_->err; }

int System3Engine::probe(const GameSource& src) const {
    p_->info = System3ProbeInfo();
    std::vector<DirEntry> list;
    if (!list_dir_utf8(src.root, list)) return 0;

    std::set<std::string> names;      // lower-case file names
    std::string sys3_ini_name, asleep_name;
    std::vector<std::string> dat_files;
    for (const auto& d : list) {
        if (d.is_dir) continue;
        std::string l = lower_ascii(d.name);
        names.insert(l);
        if (l == "system3.ini" && sys3_ini_name.empty()) sys3_ini_name = d.name;
        if (starts_with(l, "asleep_") && ends_with(l, ".dat") && asleep_name.empty()) asleep_name = d.name;
        if (ends_with(l, ".dat")) dat_files.push_back(d.name);
    }
    if (names.empty()) return 0;

    bool acg = names.count("acg.dat") > 0;
    bool adisk = names.count("adisk.dat") > 0;
    bool bcg = names.count("bcg.dat") > 0;
    bool ccg = names.count("ccg.dat") > 0;
    bool amus = names.count("amus.dat") > 0;
    bool gaiji = names.count("gaiji.dat") > 0;
    bool msgskip = names.count("msgskip.dat") > 0;
    bool aisys = names.count("aisys.exe") > 0 || names.count("aisys.com") > 0;
    bool system3_exe = names.count("system3.exe") > 0 || names.count("system3.0.exe") > 0;
    int dat_count = (int)dat_files.size();

    bool sys3_ini = false;
    if (!sys3_ini_name.empty()) {
        std::vector<uint8_t> raw;
        if (src.read_file(sys3_ini_name, raw) && raw.size() <= 16384 && !raw.empty())
            sys3_ini = ini_is_system3_port(raw);
    }

    bool asleep_sig = false;
    if (!asleep_name.empty()) {
        std::string path = src.root + "/" + asleep_name;
        FILE* f = open_file_utf8(path, "rb");
        if (f) {
            char hdr[96] = {0};
            size_t n = std::fread(hdr, 1, sizeof(hdr) - 1, f);
            std::fclose(f);
            if (n >= 32 && std::strstr(hdr, "This is save data for System3") != nullptr) asleep_sig = true;
        }
    }

    // ---- scoring (capped at 75; sys35 scores 80..95 on the same System 3.0 DAT layout) ----
    int score = 0;
    bool strong = false;
    std::string why;
    auto add = [&](int pts, const char* tag) {
        score += pts;
        if (!why.empty()) why += "+";
        why += tag;
    };

    // System 1/2 launcher names (documented; no sample on disk).
    if (aisys) { add(50, "AISYS.EXE/COM"); strong = true; }
    // System 3.0 DAT flavour (real samples: Rance 4.1 / 4.2 on D:).
    if (acg && adisk && (bcg || ccg)) { add(40, "ACG+ADISK+BCG/CCG.DAT"); strong = true; }
    else if (acg && adisk && dat_count >= 4) { add(30, "ACG+ADISK+DAT>=4"); strong = true; }
    else if (dat_count >= 3) { add(15, "DAT>=3"); strong = true; }
    if (amus) add(4, "AMUS.DAT");
    if (gaiji) add(3, "GAIJI.DAT");
    if (msgskip) add(2, "MSGSKIP.DAT");
    if (asleep_sig) { add(10, "ASLEEP System3 sig"); strong = true; }
    if (sys3_ini) add(15, "system3.ini[config]game=");
    if (system3_exe) add(5, "system3.exe");
    if (aisys && dat_count >= 1) add(5, "AISYS+DAT");

    if (!strong || score < 50) {
        p_->info.note = "no System 1-3 markers";
        return 0;
    }
    score = std::min(score, 75);
    p_->info.score = score;
    p_->info.note = why;
    return score;
}

bool System3Engine::start(const GameSource& src, std::string* err) {
    (void)src;
    p_->err =
        "AliceSoft System 1-3 adapter is probe-only: System 3.0 .DAT titles (Rance 4.1/4.2) are played by "
        "the sys35 engine (sys35_s3); no System 1/2 sample exists on disk to verify a VM";
    if (err) *err = p_->err;
    return false;
}

bool System3Engine::step(Frame& frame, AudioChunk& audio) {
    (void)frame;
    (void)audio;
    return false;
}

}  // namespace vgemu

#include "vgemu/engine.h"
namespace vgemu {
REGISTER_ENGINE(System3Engine, "system3", "AliceSoft System 1-3 (system3-sdl2, probe-only)");
}  // namespace vgemu
