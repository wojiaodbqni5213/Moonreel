// VGEmu core — CatSystem2 (cs2) 引擎实现
#include "vgemu/cs2_engine.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>

#include "vgemu/fsutil.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace vgemu {

struct Cs2ImageData {
    int width = 0, height = 0;
    int offset_x = 0, offset_y = 0;
    int base_x = 0, base_y = 0;
    std::vector<uint8_t> rgba;
};

namespace {

std::string lower_ascii(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

std::vector<std::string> split_ws(const std::string& s) {
    std::vector<std::string> out;
    size_t i = 0, n = s.size();
    while (i < n) {
        while (i < n && (s[i] == ' ' || s[i] == '\t')) ++i;
        if (i >= n) break;
        size_t j = i;
        while (j < n && s[j] != ' ' && s[j] != '\t') ++j;
        out.push_back(s.substr(i, j - i));
        i = j;
    }
    return out;
}

std::string xml_tag(const std::string& xml, const std::string& tag) {
    std::string open = "<" + tag + ">", close = "</" + tag + ">";
    size_t a = xml.find(open);
    if (a == std::string::npos) return {};
    a += open.size();
    size_t b = xml.find(close, a);
    if (b == std::string::npos) return {};
    return trim(xml.substr(a, b - a));
}

double parse_percent(const std::string& s) {
    std::string t = s;
    if (!t.empty() && t.back() == '%') t.pop_back();
    return std::atof(t.c_str()) / 100.0;
}

bool is_number_start(const std::string& s) {
    return !s.empty() && ((s[0] >= '0' && s[0] <= '9') || s[0] == '-' || s[0] == '+' || s[0] == '.');
}

bool color_by_name(const std::string& w, uint8_t& r, uint8_t& g, uint8_t& b) {
    if (w == "white") { r = g = b = 255; return true; }
    if (w == "black") { r = g = b = 0; return true; }
    if (w == "red") { r = 255; g = 0; b = 0; return true; }
    if (w == "blue") { r = 0; g = 0; b = 255; return true; }
    if (w == "green") { r = 0; g = 255; b = 0; return true; }
    if (w == "yellow") { r = 255; g = 255; b = 0; return true; }
    if (w == "gray" || w == "grey") { r = g = b = 128; return true; }
    return false;
}

// 清理 CatScene 文本中的内联控制码（\@ \n \f±N \fn \wN; \p[c|r] \c0xAARRGGBB）
std::string clean_message(const std::string& raw) {
    std::string out;
    size_t i = 0, n = raw.size();
    auto is_digit = [](char c) { return c >= '0' && c <= '9'; };
    auto is_hex = [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); };
    while (i < n) {
        char c = raw[i];
        if (c == '\\' && i + 1 < n) {
            char d = raw[i + 1];
            if (d == 'n') {
                out.push_back('\n');
                i += 2;
            } else if (d == '@') {
                i += 2;
            } else if (d == 'f') {
                i += 2;
                if (i < n && raw[i] == 'n') {
                    ++i;
                } else {
                    if (i < n && (raw[i] == '+' || raw[i] == '-')) ++i;
                    while (i < n && is_digit(raw[i])) ++i;
                }
            } else if (d == 'w') {
                i += 2;
                while (i < n && is_digit(raw[i])) ++i;
                if (i < n && raw[i] == ';') ++i;
            } else if (d == 'p') {
                i += 2;
                if (i < n && (raw[i] == 'c' || raw[i] == 'r' || raw[i] == 'l')) ++i;
            } else if (d == 'c') {
                i += 2;
                if (i < n && raw[i] == 'r') ++i;
                if (i + 1 < n && raw[i] == '0' && (raw[i + 1] == 'x' || raw[i + 1] == 'X')) {
                    i += 2;
                    while (i < n && is_hex(raw[i])) ++i;
                    if (i < n && raw[i] == ';') ++i;
                }
            } else {
                ++i;  // 丢弃反斜杠，下一轮正常输出 d
            }
            continue;
        }
        // 日文 ruby 注音 [漢字/かんじ] → 保留汉字部分
        if (c == '[') {
            size_t close = raw.find(']', i + 1);
            size_t slash = raw.find('/', i + 1);
            if (close != std::string::npos && slash != std::string::npos && slash < close && close - i < 80) {
                out.append(raw, i + 1, slash - i - 1);
                i = close + 1;
                continue;
            }
        }
        out.push_back(c);
        ++i;
    }
    return trim(out);
}

#ifdef _WIN32
SoftGlyphRaster make_default_glyph_raster() {
    struct GdiState {
        HDC dc = nullptr;
        HFONT font = nullptr;
        HBITMAP bmp = nullptr;
        void* bits = nullptr;
        int size = -1, w = 0, h = 0;
    };
    auto st = std::make_shared<GdiState>();
    return [st](uint32_t cp, int size, SoftGlyph& out) -> bool {
        if (cp == 0 || cp > 0xFFFF) return false;
        if (!st->dc) st->dc = CreateCompatibleDC(nullptr);
        if (st->size != size || !st->bmp) {
            if (st->bmp) { DeleteObject(st->bmp); st->bmp = nullptr; }
            if (st->font) { DeleteObject(st->font); st->font = nullptr; }
            const wchar_t* faces[] = {L"Microsoft YaHei", L"SimHei", L"MS Gothic", L"SimSun"};
            for (const wchar_t* face : faces) {
                st->font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                       CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, face);
                if (st->font) break;
            }
            int tm_h = size;
            if (st->font) {
                TEXTMETRICW tm{};
                HGDIOBJ of = SelectObject(st->dc, st->font);
                GetTextMetricsW(st->dc, &tm);
                SelectObject(st->dc, of);
                if (tm.tmHeight > tm_h) tm_h = tm.tmHeight;
            }
            st->w = size + 4;
            st->h = tm_h + 4;
            BITMAPINFO bi;
            std::memset(&bi, 0, sizeof(bi));
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = st->w;
            bi.bmiHeader.biHeight = -st->h;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            st->bmp = CreateDIBSection(st->dc, &bi, DIB_RGB_COLORS, &st->bits, nullptr, 0);
            st->size = size;
        }
        if (!st->bmp) return false;
        wchar_t wc[2] = {(wchar_t)cp, 0};
        HGDIOBJ oldbmp = SelectObject(st->dc, st->bmp);
        HGDIOBJ oldfont = SelectObject(st->dc, st->font);
        RECT rc = {0, 0, st->w, st->h};
        HBRUSH black = (HBRUSH)GetStockObject(BLACK_BRUSH);
        FillRect(st->dc, &rc, black);
        SetBkMode(st->dc, TRANSPARENT);
        SetTextColor(st->dc, RGB(255, 255, 255));
        TextOutW(st->dc, 2, 2, wc, 1);
        GdiFlush();
        out.width = st->w;
        out.height = st->h;
        out.alpha.assign((size_t)st->w * (size_t)st->h, 0);
        const uint8_t* px = (const uint8_t*)st->bits;
        for (int i = 0; i < st->w * st->h; ++i) out.alpha[(size_t)i] = px[i * 4 + 1];
        SelectObject(st->dc, oldfont);
        SelectObject(st->dc, oldbmp);
        return true;
    };
}
#endif

}  // namespace

Cs2Engine::Cs2Engine() = default;
Cs2Engine::~Cs2Engine() = default;

void Cs2Engine::log_line(const std::string& s) {
    log_ += s;
    log_ += '\n';
    std::fprintf(stderr, "[cs2] %s\n", s.c_str());
}

int Cs2Engine::probe(const GameSource& src) const {
    int score = 0;
    std::vector<uint8_t> vp;
    bool ikikoi = false;
    if (src.read_file && src.read_file("version.pak", vp)) {
        std::string s(vp.begin(), vp.end());
        if (s.find("APP=ikikoi") != std::string::npos) {
            ikikoi = true;
            score += 85;
        }
    }
    std::vector<uint8_t> xml;
    if (src.read_file && src.read_file("config/startup.xml", xml)) {
        std::string s(xml.begin(), xml.end());
        if (s.find("<camouflage>") != std::string::npos && s.find("<v_code>") != std::string::npos) score += 5;
    }
    uint64_t sz = 0;
    if (src.file_size && src.file_size("image.int", sz) && sz > 1000) score += 3;
    if (src.file_size && src.file_size("scene.int", sz) && sz > 1000) score += 3;
    if (src.file_size && src.file_size("cs2.exe", sz)) score += 2;
    if (src.file_size && src.file_size("boot.dfn", sz)) score += 1;
    if (!ikikoi && score > 12) {
        // 其他 CatSystem2 游戏：只有指纹、没有 ikikoi 标识时给中等分
        score = std::min(score, 60);
    }
    return std::min(score, 100);
}

int Cs2Engine::find_file(const std::string& name) const {
    auto it = index_.find(lower_ascii(name));
    if (it == index_.end()) return -1;
    return it->second.archive;
}

int Cs2Engine::entry_count(int archive_idx) const {
    if (archive_idx < 0 || archive_idx >= (int)archives_.size()) return 0;
    return (int)archives_[archive_idx]->entries().size();
}

bool Cs2Engine::read_file(const std::string& name, std::vector<uint8_t>& out) const {
    auto it = index_.find(lower_ascii(name));
    if (it == index_.end()) return false;
    int a = it->second.archive, e = it->second.entry;
    if (a < 0 || a >= (int)archives_.size()) return false;
    return archives_[a]->read(e, out);
}

bool Cs2Engine::start(const GameSource& src, std::string* err) {
    src_ = src;
    archives_.clear();
    index_.clear();
    img_cache_.clear();
    img_failed_.clear();
    title_frames_.clear();
    mw_frames_.clear();
    mw_ok_ = false;
    log_.clear();
    err_.clear();
    stats_ = Cs2Stats();
    // R7-09: per-game 外置配置（json > env > auto）
    if (!load_vgemu_config(src.root, game_cfg_)) { cs2::set_text_config(nullptr); err_ = "vgemu_config: " + game_cfg_.error; if (err) *err = err_; return false; }
    cs2::set_text_config(&game_cfg_);
    for (const auto& n : game_cfg_.notes) log_line("[vgemu_config] " + n);
    if (game_cfg_.text.has_font_file) {
        std::string fp, fe;
        if (game_config_resolve_font(game_cfg_, src.root, fp, &fe)) log_line("[vgemu_config] font_file=" + fp + " (字体族覆盖由平台字形光栅/宿主消费)");
        else log_line("[vgemu_config] font ignored: " + fe);
    }
    state_ = State::Title;
    vcode_.clear();
    vcode_key_ = 0;
    game_title_.clear();
    bgm_tracks_.clear();
    se_tracks_.clear();
    voice_track_ = AudioTrack{};
    auto fail = [&](const std::string& m) {
        err_ = m;
        if (err) *err = m;
        log_line("start FAIL: " + m);
        return false;
    };

    // version.pak
    std::vector<uint8_t> tmp;
    if (src.read_file) src.read_file("version.pak", tmp);

    // startup.xml
    std::string xml;
    if (src.read_file && src.read_file("config/startup.xml", tmp)) xml.assign(tmp.begin(), tmp.end());
    if (xml.empty()) return fail("missing config/startup.xml");
    std::string sw = xml_tag(xml, "width"), sh = xml_tag(xml, "height");
    if (!sw.empty()) width_ = std::atoi(sw.c_str());
    if (!sh.empty()) height_ = std::atoi(sh.c_str());
    if (width_ < 320 || width_ > 4096) width_ = 1024;
    if (height_ < 240 || height_ > 4096) height_ = 576;
    std::string vt = xml_tag(xml, "v_code");
    vcode_ = vt;
    if (!vcode_.empty()) vcode_key_ = cs2::name_key_from_vcode(vcode_);
    std::string tt = xml_tag(xml, "title");
    if (!tt.empty()) game_title_ = cs2::decode_text_bytes((const uint8_t*)tt.data(), tt.size(), nullptr);
    stats_.width = width_;
    stats_.height = height_;
    stats_.title = game_title_;

    // 枚举 .int 归档（非 UPDATE 先加载，UPDATE* 后加载并覆盖同名条目）
    std::vector<DirEntry> dir;
    list_dir_utf8(src.root, dir);
    std::vector<std::string> base, updates;
    for (const auto& e : dir) {
        if (e.is_dir) continue;
        std::string ln = lower_ascii(e.name);
        if (ln.size() < 4 || ln.compare(ln.size() - 4, 4, ".int") != 0) continue;
        if (ln.compare(0, 6, "update") == 0)
            updates.push_back(e.name);
        else
            base.push_back(e.name);
    }
    std::sort(base.begin(), base.end());
    std::sort(updates.begin(), updates.end());
    std::vector<std::string> ordered = base;
    ordered.insert(ordered.end(), updates.begin(), updates.end());
    if (ordered.empty()) return fail("no .int archives");

    auto load_all = [&](uint32_t key) -> int {
        archives_.clear();
        index_.clear();
        stats_.archives = 0;
        stats_.encrypted_archives = 0;
        stats_.entries = 0;
        for (const auto& name : ordered) {
            auto ar = std::make_unique<cs2::KifArchive>();
            std::string e;
            std::string full = src.root + "/" + name;
            if (!ar->open(full, key, &e)) {
                log_line("archive open failed: " + name + " (" + e + ")");
                continue;
            }
            int ai = (int)archives_.size();
            stats_.archives++;
            if (ar->encrypted()) stats_.encrypted_archives++;
            stats_.entries += (int)ar->entries().size();
            for (int ei = 0; ei < (int)ar->entries().size(); ++ei) {
                const auto& ent = ar->entries()[ei];
                if (!ent.named) continue;
                index_[lower_ascii(ent.name)] = Loc{ai, ei};
            }
            archives_.push_back(std::move(ar));
        }
        return (int)index_.size();
    };
    int named_vcode = load_all(vcode_key_);
    auto has = [&](const char* n) { return index_.find(lower_ascii(n)) != index_.end(); };
    if (vcode_key_ != 0) {
        // vcode 派生的移位只对部分条目有效（shift=0 的子集）；其余条目按内容魔数恢复移位。
        // 合并两套名字（归档加载顺序一致，Loc 下标相同）。
        auto idx_vcode = index_;
        int named_zero = load_all(0);
        int added = 0;
        for (const auto& kv : idx_vcode) {
            if (!index_.count(kv.first)) {
                index_[kv.first] = kv.second;
                ++added;
            }
        }
        log_line("names merged: vcode=" + std::to_string(named_vcode) + " content=" + std::to_string(named_zero) +
                 " added=" + std::to_string(added) + " total=" + std::to_string(index_.size()));
    }
    if (archives_.empty()) return fail("no readable KIF archives");
    if (!has("sys_title.hg3")) return fail("sys_title.hg3 not found in archives");

    // 标题帧
    if (read_file("sys_title.hg3", tmp)) {
        std::vector<cs2::Hg3Frame> frames;
        std::vector<int> ids = {1, 2, 3, 100, 101, 102, 103, 200, 300, 400, 500, 600, 700};
        std::string he;
        if (cs2::hg3_decode_ids(tmp.data(), tmp.size(), ids, frames, &he)) {
            for (auto& f : frames)
                if (!f.rgba.empty()) title_frames_[f.id] = std::move(f);
        } else {
            log_line("title decode failed: " + he);
        }
        stats_.title_frames = (int)title_frames_.size();
    }
    if (title_frames_.empty()) return fail("failed to decode sys_title.hg3");

    // 消息窗帧（sys_mwnd.hg3: id 2=窗框, id 3=名字板）
    if (has("sys_mwnd.hg3") && read_file("sys_mwnd.hg3", tmp)) {
        std::vector<cs2::Hg3Frame> frames;
        std::vector<int> ids = {2, 3};
        std::string he;
        if (cs2::hg3_decode_ids(tmp.data(), tmp.size(), ids, frames, &he)) {
            for (auto& f : frames)
                if (!f.rgba.empty()) mw_frames_[f.id] = std::move(f);
            mw_ok_ = mw_frames_.count(2) && mw_frames_.count(3);
        }
    }

    // 首个场景
    stats_.first_scene = "common00.cst";
    if (!has("common00.cst")) {
        for (const char* cand : {"common01.cst", "common02_01.cst", "eika_ind01.cst", "ryo_ind01.cst"}) {
            if (has(cand)) {
                stats_.first_scene = cand;
                break;
            }
        }
    }
    if (!has(stats_.first_scene.c_str())) return fail("no story scene (.cst) found");

    if (!glyph_) init_default_glyph();
    glyph_cached_fn_ = [this](uint32_t cp, int size, SoftGlyph& out) -> bool { return glyph_cached(cp, size, out); };
    surface_.reset(width_, height_);
    state_ = State::Title;
    status_ = "标题画面";
    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "start ok: title=\"%s\" size=%dx%d archives=%d encrypted=%d entries=%d vcode=%s key=0x%08x title_frames=%d mw=%s first_scene=%s",
                  game_title_.c_str(), width_, height_, stats_.archives, stats_.encrypted_archives, stats_.entries,
                  vcode_.c_str(), vcode_key_, (int)title_frames_.size(), mw_ok_ ? "ok" : "no", stats_.first_scene.c_str());
    log_line(buf);
    return true;
}

void Cs2Engine::init_default_glyph() {
#ifdef _WIN32
    glyph_ = make_default_glyph_raster();
#endif
}

bool Cs2Engine::glyph_cached(uint32_t cp, int size, SoftGlyph& out) {
    uint64_t key = ((uint64_t)size << 32) | cp;
    auto it = glyph_cache_.find(key);
    if (it != glyph_cache_.end()) {
        out = it->second;
        return !out.alpha.empty();
    }
    SoftGlyph g;
    bool ok = glyph_ && glyph_(cp, size, g);
    glyph_cache_[key] = g;
    out = std::move(g);
    return ok && !out.alpha.empty();
}

std::shared_ptr<Cs2ImageData> Cs2Engine::get_image(const std::string& name) {
    std::string key = lower_ascii(name);
    if (key.find('.') == std::string::npos) key += ".hg3";
    auto it = img_cache_.find(key);
    if (it != img_cache_.end()) return it->second;
    if (img_failed_.count(key)) return nullptr;
    std::vector<uint8_t> data;
    if (!read_file(key, data)) {
        img_failed_[key] = true;
        stats_.images_failed++;
        log_line("image not found: " + key);
        return nullptr;
    }
    std::vector<cs2::Hg3Frame> frames;
    std::string he;
    bool ok = cs2::hg3_decode_ids(data.data(), data.size(), {0}, frames, &he) && !frames.empty();
    if (ok && frames[0].rgba.empty()) {
        std::vector<cs2::Hg3Frame> all;
        frames.clear();
        ok = cs2::hg3_decode(data.data(), data.size(), all, true, &he) && !all.empty();
        if (ok) frames.push_back(std::move(all[0]));
    }
    if (!ok || frames.empty() || frames[0].rgba.empty()) {
        img_failed_[key] = true;
        stats_.images_failed++;
        log_line("image decode failed: " + key + (he.empty() ? "" : " (" + he + ")"));
        return nullptr;
    }
    auto d = std::make_shared<Cs2ImageData>();
    d->width = frames[0].width;
    d->height = frames[0].height;
    d->offset_x = frames[0].offset_x;
    d->offset_y = frames[0].offset_y;
    d->base_x = frames[0].base_x;
    d->base_y = frames[0].base_y;
    d->rgba = std::move(frames[0].rgba);
    stats_.images_decoded++;
    img_cache_[key] = d;
    return d;
}

void Cs2Engine::reset_story() {
    bg_.clear();
    cg_.clear();
    eg_.clear();
    stack_.clear();
    msg_name_.clear();
    msg_text_.clear();
    pending_name_.clear();
    blocked_click_ = false;
    clicked_ = false;
    has_message_ = false;
    wait_frames_ = 0;
    auto_timer_ = 0;
    bgm_tracks_.clear();
    se_tracks_.clear();
    voice_track_ = AudioTrack{};
}

void Cs2Engine::enter_scene(const std::string& name, bool push) {
    std::string nm = lower_ascii(name);
    if (nm.find('.') == std::string::npos) nm += ".cst";
    std::vector<uint8_t> data;
    if (!read_file(nm, data)) {
        log_line("scene not found: " + nm);
        if (!push) stack_.clear();
        return;
    }
    auto sc = std::make_shared<CstScene>();
    std::string e;
    if (!sc->parse(data.data(), data.size(), &e)) {
        log_line("scene parse failed: " + nm + " (" + e + ")");
        if (!push) stack_.clear();
        return;
    }
    CallFrame f;
    f.name = nm;
    f.scene = sc;
    f.pc = 0;
    if (push) {
        if (stack_.size() >= 32) {
            log_line("scene call depth limit");
            return;
        }
        stack_.push_back(std::move(f));
    } else if (!stack_.empty()) {
        stack_.back() = std::move(f);
    } else {
        stack_.push_back(std::move(f));
    }
    stats_.scenes++;
    char buf[256];
    std::snprintf(buf, sizeof(buf), "scene: %s lines=%d blocks=%d (stack=%d)", nm.c_str(), (int)sc->lines.size(),
                  sc->block_count, (int)stack_.size());
    log_line(buf);
}

void Cs2Engine::advance_animations() {
    auto step_pic = [](Picture& p) {
        if (p.moving) {
            p.mv_t++;
            double k = p.mv_total > 0 ? (double)p.mv_t / (double)p.mv_total : 1.0;
            if (k >= 1.0) {
                k = 1.0;
                p.moving = false;
            }
            p.x = p.mv_sx + (p.mv_ex - p.mv_sx) * k;
            p.y = p.mv_sy + (p.mv_ey - p.mv_sy) * k;
        }
        if (p.fading) {
            p.fd_t++;
            double k = p.fd_total > 0 ? (double)p.fd_t / (double)p.fd_total : 1.0;
            if (k >= 1.0) {
                k = 1.0;
                p.fading = false;
            }
            p.alpha = p.fd_from + (p.fd_to - p.fd_from) * k;
        }
    };
    for (auto& kv : bg_) step_pic(kv.second);
    for (auto& kv : cg_) step_pic(kv.second);
    for (auto& kv : eg_) step_pic(kv.second);
}

void Cs2Engine::handle_confirm() {
    if (state_ == State::Title) {
        reset_story();
        enter_scene(stats_.first_scene, false);
        if (stack_.empty()) {
            state_ = State::Ended;
            status_ = "结束";
            log_line("failed to enter first scene");
            return;
        }
        state_ = State::Story;
        status_ = "正文";
        log_line("title confirm -> start story");
        return;
    }
    if (state_ == State::Story) {
        if (wait_frames_ > 0) {
            wait_frames_ = 0;
            return;
        }
        if (blocked_click_) {
            blocked_click_ = false;
            clicked_ = true;
            stats_.clicks++;
            msg_name_.clear();
            msg_text_.clear();
            has_message_ = false;
            pending_name_.clear();
            auto_timer_ = 0;
        }
    }
}

void Cs2Engine::input(int key, bool down) {
    if (key == 0) {
        if (down && !confirm_down_) {
            confirm_down_ = true;
            handle_confirm();
        } else if (!down) {
            confirm_down_ = false;
        }
    } else if (key == 8) {
        auto_ = down;
    } else if (key == 1 && down) {
        // 取消键：等待中选择项/Auto 暂不处理
    }
}

void Cs2Engine::set_pointer(int x, int y) {
    pointer_x_ = x;
    pointer_y_ = y;
}

namespace {
// 最小 RIFF/WAVE PCM 解码（16-bit PCM；CatSystem2 归档里绝大多数是 OGG，少量 WAV）
bool cs2_decode_wav_pcm(const uint8_t* d, size_t n, OggPcm& out) {
    out = OggPcm{};
    if (n < 44 || std::memcmp(d, "RIFF", 4) != 0 || std::memcmp(d + 8, "WAVE", 4) != 0) return false;
    size_t p = 12;
    int fmt = 0, ch = 0, rate = 0, bits = 0;
    const uint8_t* data = nullptr;
    size_t dlen = 0;
    while (p + 8 <= n) {
        uint32_t sz = (uint32_t)d[p + 4] | ((uint32_t)d[p + 5] << 8) | ((uint32_t)d[p + 6] << 16) | ((uint32_t)d[p + 7] << 24);
        const uint8_t* c = d + p + 8;
        size_t avail = n - (p + 8);
        if (sz > avail) sz = (uint32_t)avail;
        if (std::memcmp(d + p, "fmt ", 4) == 0 && sz >= 16) {
            fmt = (int)(c[0] | (c[1] << 8));
            ch = c[2] | (c[3] << 8);
            rate = (int)((uint32_t)c[4] | ((uint32_t)c[5] << 8) | ((uint32_t)c[6] << 16) | ((uint32_t)c[7] << 24));
            bits = c[14] | (c[15] << 8);
        } else if (std::memcmp(d + p, "data", 4) == 0) {
            data = c;
            dlen = sz;
            break;
        }
        p += 8 + (size_t)sz + (sz & 1u);
    }
    if (!data || fmt != 1 || (ch != 1 && ch != 2) || bits != 16 || rate <= 0 || rate > 192000) return false;
    out.sample_rate = rate;
    out.channels = ch;
    size_t samples = dlen / 2;
    samples -= samples % (size_t)ch;
    out.pcm.resize(samples);
    for (size_t i = 0; i < samples; ++i) {
        uint16_t v = (uint16_t)(data[i * 2] | (data[i * 2 + 1] << 8));
        out.pcm[i] = (int16_t)v;
    }
    return samples > 0;
}
}  // namespace

bool Cs2Engine::load_audio_asset(const std::string& name, OggPcm& out) {
    out = OggPcm{};
    if (name.empty()) return false;
    std::string low = lower_ascii(name);
    std::vector<std::string> cands;
    auto has_ext = [](const std::string& s) {
        return (s.size() >= 4 && (s.compare(s.size() - 4, 4, ".ogg") == 0 || s.compare(s.size() - 4, 4, ".wav") == 0));
    };
    if (has_ext(low)) {
        cands.push_back(low);
    } else {
        cands.push_back(low + ".ogg");
        cands.push_back(low + ".wav");
        cands.push_back("sound/" + low + ".ogg");
        cands.push_back("bgm/" + low + ".ogg");
    }
    for (const auto& c : cands) {
        std::vector<uint8_t> bytes;
        if (!read_file(c, bytes) || bytes.size() < 12) continue;
        OggPcm pcm;
        bool ok = false;
        if (std::memcmp(bytes.data(), "OggS", 4) == 0) ok = decode_ogg(bytes.data(), bytes.size(), pcm);
        else if (std::memcmp(bytes.data(), "RIFF", 4) == 0) ok = cs2_decode_wav_pcm(bytes.data(), bytes.size(), pcm);
        if (ok && pcm.frames() > 0) {
            out = std::move(pcm);
            log_line("[cs2] audio: " + name + " -> " + c + " sr=" + std::to_string(out.sample_rate) + " ch=" +
                     std::to_string(out.channels) + " frames=" + std::to_string(out.frames()));
            return true;
        }
    }
    return false;
}

void Cs2Engine::handle_audio_command(const std::vector<std::string>& w, const std::string& verb) {
    if (verb == "pcm") {
        if (w.size() < 2) return;
        std::string sub = lower_ascii(w[1]);
        if (sub == "stop" || sub == "end" || sub == "all") {
            voice_track_ = AudioTrack{};
            return;
        }
        OggPcm pcm;
        if (!load_audio_asset(w[1], pcm)) {
            stats_.audio_failed++;
            log_line("[cs2] pcm missing: " + w[1]);
            return;
        }
        AudioTrack t;
        t.pcm = std::move(pcm);
        t.pos = 0.0;
        t.active = true;
        t.loop = false;
        t.gain = t.gain_to = 1.0;
        voice_track_ = std::move(t);
        stats_.audio_pcm_plays++;
        return;
    }
    int ch = w.size() >= 2 ? std::atoi(w[1].c_str()) : 0;
    if (w.size() < 3) return;
    std::string sub = lower_ascii(w[2]);
    if (verb == "se") {
        if (sub == "stop" || sub == "end" || sub == "all" || sub == "clear") {
            se_tracks_.erase(ch);
            return;
        }
        OggPcm pcm;
        if (!load_audio_asset(w[2], pcm)) {
            stats_.audio_failed++;
            log_line("[cs2] se missing: " + w[2]);
            return;
        }
        AudioTrack t;
        t.pcm = std::move(pcm);
        t.pos = 0.0;
        t.active = true;
        t.loop = false;
        t.gain = t.gain_to = 1.0;
        se_tracks_[ch] = std::move(t);
        stats_.audio_se_plays++;
        return;
    }
    // bgm <channel> <sub|name> [args...]
    if (sub == "end" || sub == "stop" || sub == "all" || sub == "clear") {
        auto it = bgm_tracks_.find(ch);
        if (it == bgm_tracks_.end()) return;
        int fade = (w.size() >= 4 && sub != "stop") ? std::atoi(w[3].c_str()) : 0;
        if (fade > 0 && it->second.active) {
            it->second.gain_from = it->second.gain;
            it->second.gain_to = 0.0;
            it->second.fade_total = fade;
            it->second.fade_t = 0;
            it->second.stop_after_fade = true;
        } else {
            bgm_tracks_.erase(it);
        }
        return;
    }
    if (sub == "fade") {
        // bgm <ch> fade <frames> <from%> <to%>
        auto it = bgm_tracks_.find(ch);
        if (it == bgm_tracks_.end()) return;
        int frames = w.size() >= 4 ? std::atoi(w[3].c_str()) : 0;
        double from = (w.size() >= 5 ? std::atof(w[4].c_str()) : 0.0) / 100.0;
        double to = (w.size() >= 6 ? std::atof(w[5].c_str()) : 100.0) / 100.0;
        if (from < 0) from = 0;
        if (to < 0) to = 0;
        it->second.gain_from = from;
        it->second.gain = from;
        it->second.gain_to = to;
        it->second.fade_total = frames;
        it->second.fade_t = 0;
        it->second.stop_after_fade = false;
        return;
    }
    if (sub == "vol" || sub == "volume" || sub == "amp") {
        auto it = bgm_tracks_.find(ch);
        if (it == bgm_tracks_.end() || w.size() < 4) return;
        double g = std::atof(w[3].c_str()) / 100.0;
        if (g < 0) g = 0;
        it->second.gain = it->second.gain_to = it->second.gain_from = g;
        it->second.fade_total = 0;
        return;
    }
    // bgm <ch> <name>：循环播放
    OggPcm pcm;
    if (!load_audio_asset(w[2], pcm)) {
        stats_.audio_failed++;
        log_line("[cs2] bgm missing: " + w[2]);
        return;
    }
    AudioTrack t;
    t.pcm = std::move(pcm);
    t.pos = 0.0;
    t.active = true;
    t.loop = true;
    t.gain = t.gain_to = t.gain_from = 1.0;
    bgm_tracks_[ch] = std::move(t);
    stats_.audio_bgm_plays++;
}

void Cs2Engine::pump_audio(AudioChunk& audio) {
    audio = AudioChunk{};
    const int out_rate = 44100;
    const size_t nframes = (size_t)out_rate * 16 / 1000;  // 与 60fps 帧节拍一致（约 16ms）
    bool any = false;
    auto is_live = [](const AudioTrack& t) { return t.active && t.pcm.frames() > 0; };
    for (const auto& kv : bgm_tracks_) if (is_live(kv.second)) any = true;
    for (const auto& kv : se_tracks_) if (is_live(kv.second)) any = true;
    if (is_live(voice_track_)) any = true;
    if (!any) return;
    std::vector<int32_t> acc(nframes * 2, 0);
    auto mix = [&](AudioTrack& t) {
        if (!t.active || t.pcm.frames() == 0) return;
        int tr = t.pcm.sample_rate > 0 ? t.pcm.sample_rate : out_rate;
        int ch = t.pcm.channels > 0 ? t.pcm.channels : 1;
        size_t total = t.pcm.frames();
        const int16_t* src = t.pcm.pcm.data();
        if (t.fade_total > 0) {
            t.fade_t += (int)nframes;
            double k = (double)t.fade_t / (double)t.fade_total;
            if (k > 1.0) k = 1.0;
            t.gain = t.gain_from + (t.gain_to - t.gain_from) * k;
            if (t.fade_t >= t.fade_total) {
                t.gain = t.gain_to;
                t.fade_total = 0;
                if (t.stop_after_fade) {
                    t.active = false;
                    return;
                }
            }
        }
        double step = (double)tr / (double)out_rate;
        double g = t.gain;
        for (size_t i = 0; i < nframes; ++i) {
            if (t.pos >= (double)total) {
                if (t.loop) {
                    t.pos = std::fmod(t.pos, (double)total);
                } else {
                    t.active = false;
                    break;
                }
            }
            size_t idx = (size_t)t.pos;
            if (idx >= total) idx = total - 1;
            int16_t l = src[idx * (size_t)ch];
            int16_t r = ch > 1 ? src[idx * (size_t)ch + 1] : l;
            acc[i * 2] += (int32_t)((double)l * g);
            acc[i * 2 + 1] += (int32_t)((double)r * g);
            t.pos += step;
        }
    };
    for (auto& kv : bgm_tracks_) mix(kv.second);
    for (auto& kv : se_tracks_) mix(kv.second);
    mix(voice_track_);
    // 清理结束的一次性轨道
    for (auto it = se_tracks_.begin(); it != se_tracks_.end();) {
        if (!it->second.active) it = se_tracks_.erase(it);
        else ++it;
    }
    if (!voice_track_.active) voice_track_ = AudioTrack{};
    audio.sample_rate = out_rate;
    audio.channels = 2;
    audio.pcm.resize(nframes * 2);
    for (size_t i = 0; i < nframes * 2; ++i) {
        int32_t v = acc[i];
        if (v > 32767) { v = 32767; stats_.audio_clipped++; }
        if (v < -32768) { v = -32768; stats_.audio_clipped++; }
        audio.pcm[i] = (int16_t)v;
        int a = v < 0 ? -v : v;
        if (a > stats_.audio_peak) stats_.audio_peak = a;
    }
    stats_.audio_samples += (long long)(nframes * 2);
}

void Cs2Engine::execute_command(const std::string& line) {
    std::string s = trim(line);
    if (s.empty()) return;
    if (s[0] == '#') return;  // 变量赋值
    std::vector<std::string> w = split_ws(s);
    if (w.empty()) return;
    std::string verb = lower_ascii(w[0]);
    // 去掉 if(...) 前导：本实现只支持简单情况（条件不满足时跳过整行）
    if (verb == "if") return;
    if (verb == "bgm" || verb == "se" || verb == "pcm") { handle_audio_command(w, verb); return; }
    if (verb == "bg" || verb == "cg" || verb == "eg" || verb == "fg" || verb == "fw") {
        std::map<int, Picture>& layers = (verb == "bg") ? bg_ : (verb == "cg") ? cg_ : eg_;
        bool is_bg = verb == "bg";
        bool is_cg = verb == "cg";
        if (w.size() < 2) {
            // 清空该类全部图层
            for (auto it = layers.begin(); it != layers.end();) {
                if (verb == "fg" || verb == "fw")
                    it = layers.erase(it);
                else
                    it = layers.erase(it);
            }
            return;
        }
        int slot = std::atoi(w[1].c_str());
        if (w.size() == 2) {
            layers.erase(slot);
            return;
        }
        std::string word = w[2];
        std::vector<std::string> vals;
        for (size_t i = 3; i < w.size(); ++i)
            if (!w[i].empty() && w[i][0] != '\\') vals.push_back(w[i]);
        static const std::set<std::string> kVerbs = {
            "pos", "scale", "amp", "move", "amove", "amove1", "amove2", "amove3", "blend", "fade", "stop", "quake", "mode",
            "tone", "blur", "rot", "mscale", "m2scale", "mrot", "m2rot", "base", "pri", "bmode", "offset", "ascale1",
            "ascale2", "ascale3", "amove4"};
        if (kVerbs.count(word)) {
            auto it = layers.find(slot);
            if (it == layers.end()) return;
            Picture& p = it->second;
            if (word == "pos") {
                if (vals.size() >= 1) p.x = atof(vals[0].c_str());
                if (vals.size() >= 2) p.y = atof(vals[1].c_str());
                if (is_cg && vals.size() == 1) { /* 只给 x */ }
            } else if (word == "scale" || word == "mscale" || word == "m2scale") {
                if (vals.size() >= 1) {
                    double sx = parse_percent(vals[0]);
                    p.scale_x = sx;
                    p.scale_y = sx;
                }
                if (vals.size() >= 2) p.scale_y = parse_percent(vals[1]);
            } else if (word == "move" || word == "amove" || word == "amove1" || word == "amove2" || word == "amove3" || word == "amove4") {
                size_t base = (word == "move") ? 0 : 1;  // amove 可能是 frames 或 mode frames
                if (vals.size() > base) {
                    int frames = std::atoi(vals[base].c_str());
                    auto resolve = [](const std::string& t, double cur) -> double {
                        if (t.empty() || t[0] != '@') return atof(t.c_str());
                        if (t.size() == 1) return cur;
                        return cur + atof(t.c_str() + 1);
                    };
                    double tx = vals.size() > base + 1 ? resolve(vals[base + 1], p.x) : p.x;
                    double ty = vals.size() > base + 2 ? resolve(vals[base + 2], p.y) : p.y;
                    p.moving = true;
                    p.mv_sx = p.x;
                    p.mv_sy = p.y;
                    p.mv_ex = tx;
                    p.mv_ey = ty;
                    p.mv_total = frames;
                    p.mv_t = 0;
                }
            } else if (word == "stop") {
                p.moving = false;
            } else if (word == "fade") {
                if (vals.size() >= 3) {
                    int frames = std::atoi(vals[0].c_str());
                    double from = atof(vals[1].c_str()), to = atof(vals[2].c_str());
                    double denom = (verb == "eg") ? 100.0 : 255.0;
                    p.fading = true;
                    p.fd_from = from / denom;
                    p.fd_to = to / denom;
                    p.fd_total = frames;
                    p.fd_t = 0;
                    p.alpha = p.fd_from;
                }
            } else if (word == "blend") {
                if (!vals.empty()) p.alpha = atof(vals[0].c_str()) / 255.0;
            }
            return;
        }
        // 新建图片/颜色
        Picture p;
        p.active = true;
        uint8_t cr, cg2, cb;
        if (color_by_name(lower_ascii(word), cr, cg2, cb)) {
            p.is_color = true;
            p.cr = cr;
            p.cg = cg2;
            p.cb = cb;
            p.x = 0;
            p.y = 0;
            if (verb == "eg") {
                // eg 5 white @ @ 3：最后一个数值视为不透明度百分比
                for (const auto& v : vals) {
                    if (is_number_start(v)) {
                        p.alpha = std::max(0.0, std::min(1.0, atof(v.c_str()) / 100.0));
                    }
                }
            }
        } else {
            p.file = lower_ascii(word);
            p.img = get_image(p.file);
            if (is_cg) {
                p.x = width_ / 2.0;
                p.y = (double)height_;
                stats_.cg_switches++;
            } else if (is_bg) {
                p.x = 0;
                p.y = 0;
                stats_.bg_switches++;
            } else {
                p.x = 0;
                p.y = 0;
            }
            if (!p.img) {
                // 解码失败：保留空图层，避免崩溃
            }
        }
        layers[slot] = std::move(p);
        return;
    }
    if (verb == "pl") {
        if (w.size() < 3) return;
        int slot = std::atoi(w[1].c_str());
        std::string word = w[2];
        std::vector<std::string> vals;
        for (size_t i = 3; i < w.size(); ++i)
            if (!w[i].empty() && w[i][0] != '\\') vals.push_back(w[i]);
        auto apply = [&](std::map<int, Picture>& m) {
            auto it = m.find(slot);
            if (it == m.end()) return;
            Picture& p = it->second;
            if (word == "scale" || word == "mscale" || word == "m2scale") {
                if (vals.size() >= 1) {
                    double sx = parse_percent(vals[0]);
                    p.scale_x = sx;
                    if (word == "scale") p.scale_y = sx;
                }
                if (vals.size() >= 2 && word == "scale") p.scale_y = parse_percent(vals[1]);
            } else if (word == "pos") {
                if (vals.size() >= 1) p.x = atof(vals[0].c_str());
                if (vals.size() >= 2) p.y = atof(vals[1].c_str());
            } else if (word == "move" || word == "amove" || word == "amove1") {
                if (!vals.empty()) {
                    int frames = std::atoi(vals[0].c_str());
                    auto resolve = [](const std::string& t, double cur) -> double {
                        if (t.empty() || t[0] != '@') return atof(t.c_str());
                        if (t.size() == 1) return cur;
                        return cur + atof(t.c_str() + 1);
                    };
                    double tx = vals.size() > 1 ? resolve(vals[1], p.x) : p.x;
                    double ty = vals.size() > 2 ? resolve(vals[2], p.y) : p.y;
                    p.moving = true;
                    p.mv_sx = p.x;
                    p.mv_sy = p.y;
                    p.mv_ex = tx;
                    p.mv_ey = ty;
                    p.mv_total = frames;
                    p.mv_t = 0;
                }
            } else if (word == "fade") {
                if (vals.size() >= 3) {
                    int frames = std::atoi(vals[0].c_str());
                    p.fading = true;
                    p.fd_from = atof(vals[1].c_str()) / 255.0;
                    p.fd_to = atof(vals[2].c_str()) / 255.0;
                    p.fd_total = frames;
                    p.fd_t = 0;
                    p.alpha = p.fd_from;
                }
            } else if (word == "blend") {
                if (!vals.empty()) p.alpha = atof(vals[0].c_str()) / 255.0;
            } else if (word == "stop") {
                p.moving = false;
            }
        };
        apply(bg_);
        apply(cg_);
        apply(eg_);
        return;
    }
    // 其他命令（rdraw/rwipe/wait/bgm/se/pcm/frameon/frameoff/...）在 run_until_block 或此处处理
}

void Cs2Engine::run_until_block() {
    int guard = 0;
    while (!stack_.empty() && guard++ < 20000) {
        if (stack_.empty()) break;
        CallFrame& fr = stack_.back();
        if (!fr.scene || fr.pc >= fr.scene->lines.size()) {
            std::string ended_name = fr.name;
            stack_.pop_back();
            log_line("scene end: " + ended_name + (stack_.empty() ? " (story end)" : " (return)"));
            if (stack_.empty()) {
                state_ = State::Ended;
                status_ = "结束";
                return;
            }
            continue;
        }
        const CstLine ln = fr.scene->lines[fr.pc++];
        switch (ln.kind) {
            case 0x21:  // 说话人
                pending_name_ = ln.text;
                break;
            case 0x20: {  // 文本
                std::string cleaned = clean_message(ln.text);
                if (cleaned.empty()) {
                    // \@ 段落的结束标记：保持当前文本，等待点击
                    blocked_click_ = true;
                    clicked_ = false;
                    status_ = "正文: 等待点击";
                    return;
                }
                msg_name_ = pending_name_;
                pending_name_.clear();
                msg_text_ = cleaned;
                has_message_ = true;
                stats_.messages++;
                break;
            }
            case 0x02:  // 点击等待
            case 0x03:  // 翻页等待
                blocked_click_ = true;
                clicked_ = false;
                status_ = "正文: 等待点击";
                return;
            case 0x30: {  // 命令
                std::vector<std::string> w = split_ws(ln.text);
                if (w.empty()) break;
                std::string verb = lower_ascii(w[0]);
                if (verb == "wait" || verb == "wawit" || verb == "wiat" || verb == "waitt") {
                    int n = w.size() >= 2 ? std::atoi(w[1].c_str()) : 0;
                    wait_frames_ = n > 0 ? n : 1;
                    status_ = "正文: 等待";
                    return;
                }
                if (verb == "next") {
                    if (w.size() >= 2) {
                        enter_scene(w[1], false);
                        if (stack_.empty()) {
                            state_ = State::Ended;
                            status_ = "结束";
                            return;
                        }
                    }
                    break;
                }
                if (verb == "call") {
                    if (w.size() >= 2) enter_scene(w[1], true);
                    break;
                }
                if (verb == "title") {
                    state_ = State::Title;
                    stack_.clear();
                    status_ = "标题画面";
                    log_line("command title -> back to title");
                    return;
                }
                execute_command(ln.text);
                break;
            }
            case 0xF0:
            case 0xF1:
            default:
                break;
        }
    }
    if (stack_.empty() && state_ == State::Story) {
        state_ = State::Ended;
        status_ = "结束";
    }
}

void Cs2Engine::blit_rgba(const uint8_t* src, int sw, int sh, double dx, double dy, double scale_x, double scale_y,
                          double alpha, bool flip_y) {
    if (!src || sw <= 0 || sh <= 0 || scale_x == 0 || scale_y == 0 || alpha <= 0.001) return;
    if (scale_x < 0) {
        dx += sw * scale_x;
        scale_x = -scale_x;
    }
    if (scale_y < 0) {
        dy += sh * scale_y;
        scale_y = -scale_y;
    }
    double dw = sw * scale_x, dh = sh * scale_y;
    int x0 = std::max(0, (int)std::floor(dx));
    int y0 = std::max(0, (int)std::floor(dy));
    int x1 = std::min(width_, (int)std::ceil(dx + dw));
    int y1 = std::min(height_, (int)std::ceil(dy + dh));
    if (x1 <= x0 || y1 <= y0) return;
    double inv_x = 1.0 / scale_x, inv_y = 1.0 / scale_y;
    int op = (int)(alpha * 255.0 + 0.5);
    if (op <= 0) return;
    uint8_t* dst = surface_.rgba.data();
    for (int yy = y0; yy < y1; ++yy) {
        int sy = (int)((yy - dy) * inv_y);
        if (sy < 0) sy = 0;
        if (sy >= sh) sy = sh - 1;
        if (flip_y) sy = sh - 1 - sy;
        const uint8_t* srow = src + (size_t)sy * sw * 4;
        uint8_t* drow = dst + ((size_t)yy * width_) * 4;
        for (int xx = x0; xx < x1; ++xx) {
            int sx = (int)((xx - dx) * inv_x);
            if (sx < 0) sx = 0;
            if (sx >= sw) sx = sw - 1;
            const uint8_t* s = srow + (size_t)sx * 4;
            uint32_t a = s[3];
            if (a == 0) continue;
            if (op != 255) a = a * (uint32_t)op / 255;
            uint8_t* d = drow + (size_t)xx * 4;
            if (a == 255) {
                d[0] = s[0];
                d[1] = s[1];
                d[2] = s[2];
                d[3] = 255;
            } else {
                uint32_t inv = 255 - a;
                d[0] = (uint8_t)((s[0] * a + d[0] * inv + 127) / 255);
                d[1] = (uint8_t)((s[1] * a + d[1] * inv + 127) / 255);
                d[2] = (uint8_t)((s[2] * a + d[2] * inv + 127) / 255);
                d[3] = 255;
            }
        }
    }
}

void Cs2Engine::draw_picture(const Picture& p) {
    if (!p.active || p.alpha <= 0.001) return;
    if (p.is_color) {
        surface_.fill_rect(0, 0, width_, height_, p.cr, p.cg, p.cb, (uint8_t)std::max(0.0, std::min(255.0, p.alpha * 255.0)));
        return;
    }
    if (!p.img || p.img->rgba.empty()) return;
    const Cs2ImageData& im = *p.img;
    double left = p.x + ((double)im.offset_x - (double)im.base_x) * p.scale_x;
    double top = p.y + ((double)im.offset_y - (double)im.base_y) * p.scale_y;
    blit_rgba(im.rgba.data(), im.width, im.height, left, top, p.scale_x, p.scale_y, p.alpha);
}

void Cs2Engine::render_title() {
    surface_.clear(0, 0, 0, 255);
    auto drawf = [&](int id, double alpha = 1.0) {
        auto it = title_frames_.find(id);
        if (it == title_frames_.end()) return;
        const cs2::Hg3Frame& f = it->second;
        if (f.rgba.empty()) return;
        blit_rgba(f.rgba.data(), f.width, f.height, f.offset_x, f.offset_y, 1.0, 1.0, alpha);
    };
    drawf(1);
    drawf(3);
    drawf(2);
    drawf(hover_start_ ? 102 : 100);
    drawf(200);
    drawf(300);
    drawf(400);
    drawf(500);
    drawf(600);
    drawf(700);
}

void Cs2Engine::render_story() {
    surface_.clear(0, 0, 0, 255);
    for (const auto& kv : bg_) draw_picture(kv.second);
    for (const auto& kv : cg_) draw_picture(kv.second);
    for (const auto& kv : eg_) draw_picture(kv.second);

    bool show_window = blocked_click_ || has_message_;
    if (!show_window) return;
    if (!has_message_ && msg_text_.empty() && msg_name_.empty()) return;

    int canvas_y = height_ - 186;
    if (canvas_y < 0) canvas_y = 0;
    if (mw_ok_) {
        auto it = mw_frames_.find(2);
        if (it != mw_frames_.end()) {
            const cs2::Hg3Frame& f = it->second;
            blit_rgba(f.rgba.data(), f.width, f.height, f.offset_x, canvas_y + f.offset_y, 1.0, 1.0, 1.0);
        }
        if (!msg_name_.empty()) {
            auto nit = mw_frames_.find(3);
            if (nit != mw_frames_.end()) {
                const cs2::Hg3Frame& nf = nit->second;
                blit_rgba(nf.rgba.data(), nf.width, nf.height, nf.offset_x, canvas_y + nf.offset_y, 1.0, 1.0, 1.0);
                SoftTextStyle ns;
                ns.size = 20;
                ns.r = 255; ns.g = 250; ns.b = 252; ns.a = 255;
                ns.shadow = true;
                int tw = soft_text_width(msg_name_, ns.size);
                int nx = nf.offset_x + (nf.width - tw) / 2;
                int ny = canvas_y + nf.offset_y + 5;
                soft_draw_text(surface_, glyph_cached_fn_, msg_name_, nx, ny, 0, ns, 1);
            }
        }
    }
    if (!msg_text_.empty()) {
        SoftTextStyle ts;
        ts.size = 24;
        ts.r = 248; ts.g = 248; ts.b = 252; ts.a = 255;
        ts.line_height = 33;
        ts.shadow = true;
        const int tx = 128;
        int ty = canvas_y + 52;
        const int max_w = 780;
        // 按显式换行切分，再自动折行
        size_t pos = 0;
        while (pos <= msg_text_.size() && ty < height_ - 8) {
            size_t nl = msg_text_.find('\n', pos);
            std::string logical = msg_text_.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
            auto wrapped = soft_wrap_text(logical, ts.size, max_w);
            for (const auto& wl : wrapped) {
                if (ty >= height_ - 8) break;
                soft_draw_text(surface_, glyph_cached_fn_, wl, tx, ty, 0, ts, 1);
                ty += ts.line_height;
            }
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
    }
}

bool Cs2Engine::step(Frame& frame, AudioChunk& audio) {
    stats_.frames++;
    audio.sample_rate = 0;
    audio.channels = 2;
    audio.pcm.clear();
    advance_animations();
    if (state_ == State::Title) {
        hover_start_ = pointer_x_ >= 247 && pointer_x_ <= 247 + 178 && pointer_y_ >= 471 && pointer_y_ <= 471 + 34;
        render_title();
    } else if (state_ == State::Story) {
        if (wait_frames_ > 0) {
            wait_frames_--;
        } else if (blocked_click_) {
            if (auto_) {
                if (++auto_timer_ >= 45) {
                    handle_confirm();
                    run_until_block();
                }
            }
        } else {
            run_until_block();
        }
        render_story();
    } else {
        surface_.clear(0, 0, 0, 255);
    }
    pump_audio(audio);
    surface_.to_frame(frame);
    return true;
}

REGISTER_ENGINE(Cs2Engine, "cs2", "CatSystem2 (cs2)")

}  // namespace vgemu
