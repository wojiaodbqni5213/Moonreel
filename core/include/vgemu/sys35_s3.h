// VGEmu core — AliceSoft System 3.0/3.x (ADISK.DAT / ACG.DAT) VM + graphics subset.
// Used by the "dat" flavor of the sys35 engine (Rance 4.1 / 4.2 Chinese patches).
// Reimplemented in C++ from format research (system3-sdl2 reference).
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "vgemu/sys35.h"
#include "vgemu/sys35_fm.h"
#include "vgemu/sys35_impl.h"
#include "vgemu/sys35_sact.h"
#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace vgemu {

struct S3Dri {
    std::vector<uint8_t> file;
    std::vector<uint8_t> link;
    std::string path;
    bool loaded = false;

    bool open(const std::string& filepath) {
        path = filepath;
        loaded = read_file_utf8(filepath, file) && file.size() >= 768;
        if (!loaded) return false;
        int link_sector = file[0] | (file[1] << 8);
        int data_sector = file[2] | (file[3] << 8);
        if (link_sector <= 0 || data_sector <= link_sector) { loaded = false; return false; }
        size_t off = (size_t)(link_sector - 1) * 256;
        size_t len = (size_t)(data_sector - link_sector) * 256;
        if (off + len > file.size()) len = (off < file.size()) ? file.size() - off : 0;
        if (len == 0) { loaded = false; return false; }
        link.assign(file.begin() + off, file.begin() + off + len);
        return true;
    }
    std::vector<uint8_t> load(int page) const {
        if (!loaded || page < 1) return {};
        size_t i = (size_t)(page - 1) * 2;
        if (i + 1 >= link.size()) return {};
        int disk_index = link[i], link_index = link[i + 1];
        if (disk_index == 0 || disk_index == 0x1a) return {};
        size_t o = (size_t)link_index * 2;
        if (o + 4 > file.size()) return {};
        int ss = file[o] | (file[o + 1] << 8);
        int es = file[o + 2] | (file[o + 3] << 8);
        if (es <= ss) return {};
        size_t start = (size_t)(ss - 1) * 256, size = (size_t)(es - ss) * 256;
        if (start >= file.size()) return {};
        if (start + size > file.size()) size = file.size() - start;
        return std::vector<uint8_t>(file.begin() + start, file.begin() + start + size);
    }
};

// Single-file DRI archive (AMUS.DAT = disk A): u16 link table + sector table, as used by the
// System3 PCM players (load_amus_pcm / load_amse_pcm / load_awav_pcm in system3-sdl2).
struct S3DriM {
    std::vector<uint8_t> file;
    std::vector<uint8_t> link;
    bool loaded = false;
    bool open(const std::string& filepath) {
        loaded = false;
        if (!read_file_utf8(filepath, file) || file.size() < 1024) return false;
        int link_sector = file[0] | (file[1] << 8);
        int data_sector = file[2] | (file[3] << 8);
        if (link_sector <= 0 || data_sector <= link_sector) return false;
        size_t off = (size_t)(link_sector - 1) * 256, len = (size_t)(data_sector - link_sector) * 256;
        if (off + len > file.size()) return false;
        link.assign(file.begin() + off, file.begin() + off + len);
        loaded = true;
        return true;
    }
    std::vector<uint8_t> load(int page) const {
        if (!loaded || page < 1) return {};
        size_t i = (size_t)(page - 1) * 2;
        if (i + 1 >= link.size()) return {};
        int disk = link[i], li = link[i + 1];
        if (disk == 0 || disk == 0x1a || disk != 1) return {};
        size_t o = (size_t)li * 2;
        if (o + 4 > file.size()) return {};
        int ss = file[o] | (file[o + 1] << 8), es = file[o + 2] | (file[o + 3] << 8);
        if (es <= ss) return {};
        size_t start = (size_t)(ss - 1) * 256, size = (size_t)(es - ss) * 256;
        if (start >= file.size()) return {};
        if (start + size > file.size()) size = file.size() - start;
        return std::vector<uint8_t>(file.begin() + start, file.begin() + start + size);
    }
};

// Shared state for AMUS.DAT FM playback. Detached render workers keep a shared_ptr to this
// object (and to the mixer), so a worker that outlives a session can detect invalidation
// (generation bump) without touching the S35S3 object itself.
struct AmusShared {
    std::mutex mu;
    long long gen = 0;
    std::map<int, std::shared_ptr<const S35Sound>> cache;       // music page -> rendered FM PCM
    std::map<int, S35AmusStats> cache_stats;
    long long plays = 0, fails = 0;
    int last_page = 0, last_tempo = 0, last_peak = 0, last_clipped = 0, last_ms = 0, last_notes = 0;
    double last_rms = 0.0;
    std::string last_error;
    std::shared_ptr<Sys35Audio> audio;       // keeps the mixer alive while a worker runs
    std::shared_ptr<AmusLogBuf> log;         // pending log lines (flushed by Impl::logf)
};

struct Sys35S3 {
    Sys35Engine::Impl* I = nullptr;
    std::string root;
    S3Dri adisk, acg;
    std::vector<std::vector<uint8_t>> pages;
    std::vector<uint8_t> page_loaded;

    static constexpr int MAX_VAR = 768;
    static constexpr int MAX_STRVAR = 10;
    uint16_t var[MAX_VAR] = {};
    uint16_t var_stack[30][20] = {};
    std::string tvar[MAX_STRVAR];
    std::string tvar_stack[30][MAX_STRVAR];
    int tvar_index = 0;
    int tvar_maxlen = 0;

    // scenario state
    const std::vector<uint8_t>* cur = nullptr;
    int page = -1, addr = 0, cmd_addr = 0;
    struct Frame { bool is_page; uint8_t page; uint16_t addr; };
    std::vector<Frame> call_stack;

    // screens (indexed 8bpp)
    static constexpr int SW = 640, SH = 480;
    uint8_t vram[2][SH][SW];
    int screen_w = 640, screen_h = 400;
    int src_screen = 0, dest_screen = 0;
    int scroll = 0;
    uint8_t prog_r[256] = {}, prog_g[256] = {}, prog_b[256] = {};
    uint8_t scr_r[256] = {}, scr_g[256] = {}, scr_b[256] = {};
    int palette_bank = -1;
    bool cg_dest_valid = false;
    int cg_dest_x = 0, cg_dest_y = 0;
    std::vector<int> ignore_palette;

    // text
    struct TextStyle { int line_space = 2, font_size = 16, font_color = 15, frame_color = 15, back_color = 0; };
    TextStyle text_style, menu_style;
    int text_pos_x = 0, text_pos_y = 0, text_origin_x = 0, text_line_height = 0;
    bool draw_hankaku = false;
    int text_wait_time = 100;
    bool text_wait_enb = false;
    bool clear_text = true;
    bool menu_fix = false;
    struct Window { int sx = 0, sy = 0, ex = 0, ey = 0; bool frame = false, save = false; std::vector<uint8_t> screen, window; int sw = 0, sh = 0; };
    Window menu_w[10], text_w[10];
    int text_window = 1, menu_window = 1;
    struct Box { uint8_t color = 0; int sx = 0, sy = 0, ex = 639, ey = 399; };
    Box box[20];

    // menu
    struct MenuItem { uint16_t addr; uint8_t verb, obj; };
    std::vector<MenuItem> menu_items;
    std::vector<std::u16string> menu_lines;
    std::u16string pending_menu;
    bool defining_menu = false;
    bool verb_obj = false;
    std::vector<std::string> caption_verb, caption_obj;

    // input
    int mouse_x = 320, mouse_y = 200;
    uint8_t key_state = 0;      // actual held bits
    uint8_t key_latch = 0;      // released only by reading
    long long hold_until = 0;
    int wheel = 0;
    long long auto_tick = 0;
    int pcm_index = 0, pcm[256] = {};
    bool column = true;
    int mouse_sence = 16;
    int current_music = 0;
    bool wait_keydown = true;
    bool show_push = true;
    int cg_flags = 7;
    long long cmds = 0, texts = 0, cg_loads = 0, cg_fail = 0, unknown = 0, sel_count = 0;
    std::string last_text;
    int last_cg_page = 0, last_cg_w = 0, last_cg_h = 0;

    // ---- audio: BGM via bgm playlist (MP3/OGG/WAV), PCM via Y101..105 ----
    std::vector<std::string> playlist;
    int cd_track[100] = {};
    int next_loop = 0;
    std::string game_key;
    S3DriM awav, amse, amus;
    // AMUS.DAT = MAKO FM music: each page is decoded and rendered through YM2608 (sys35_fm).
    // Uncached pages are rendered on a detached worker thread (throttled) so the VM thread never
    // waits for synthesis; results are published under AmusShared::mu (generation-checked).
    bool amus_fm_enabled = true;
    int amus_pages = 0;
    std::shared_ptr<AmusShared> amus_sh = std::make_shared<AmusShared>();
    long long music_plays = 0, music_fails = 0, music_stops = 0, pcm_plays = 0, pcm_fails = 0;
    long long decode_ok = 0, decode_fail = 0;
    std::string last_music_file;
    bool last_music_ok = false;

    // ---- fade overlay (Y40..Y43), applied on capture ----
    int fade_level = 0, fade_color = 0;
    long long fade_outs = 0, fade_ins = 0, fade_frames = 0;

    // ---- software cursor (Y72/Y73): 10 patterns of 32x32 (0=transparent, 1=shape, 2=outline) ----
    uint8_t cursor_pat[10][34][34] = {};
    bool cursor_valid[10] = {};
    int cursor_index = 0;
    long long cursor_loads = 0, cursor_selects = 0, cursor_drawn = 0;

    // ---- Y27 text dialog ----
    std::string dialog_buf;
    bool dialog_active = false;
    long long dialogs = 0, type_chars = 0, type_waits = 0;

    // ---- verb-obj / menu stats + command usage histogram (patch coverage evidence) ----
    long long verb_menus = 0, obj_menus = 0, menus_shown = 0;
    std::map<int, int> y_used, z_used, s_used, cmd_used;
    // pause gate for deterministic self-tests (harness main thread)
    std::atomic<bool> pause_req{false};
    std::atomic<bool> pause_ack{false};

    Sys35S3(Sys35Engine::Impl* impl, const std::string& r) : I(impl), root(r) { memset(vram, 0, sizeof(vram)); }
    ~Sys35S3() {
        // Invalidate any in-flight detached AMUS worker and drop its references.
        std::lock_guard<std::mutex> lk(amus_sh->mu);
        amus_sh->gen++;
        amus_sh->audio.reset();
        amus_sh->log.reset();
    }
    Sys35S3(const Sys35S3&) = delete;
    Sys35S3& operator=(const Sys35S3&) = delete;

    // Detached worker body: decode + synth one AMUS page (pure local work on a copy of the
    // archive bytes), then publish the PCM to Sys35Audio::bgm_play if the request is still
    // current (generation unchanged since it was queued). Never touches S35S3 itself.
    static void amus_worker(std::shared_ptr<AmusShared> st, std::vector<uint8_t> file, int page, long long mygen, int cap_ms) {
#ifdef _WIN32
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_IDLE);
#endif
        S35Sound rendered;
        S35AmusStats ast;
        int throttle = 0;  // full speed by default (env VGEMU_SYS35_AMUS_THROTTLE>0 adds ms sleep per 0.25 s of audio)
        if (const char* ev = std::getenv("VGEMU_SYS35_AMUS_THROTTLE")) throttle = atoi(ev);
        bool rok = s35_amus_render_page(file.data(), file.size(), page, cap_ms, rendered, &ast, throttle);
        std::string nm = "AMUS.DAT#" + std::to_string(page) + " (YM2608 FM)";
        std::lock_guard<std::mutex> lk(st->mu);
        auto push_log = [&](const std::string& line) {
            if (st->log) { std::lock_guard<std::mutex> pl(st->log->mu); st->log->pending += line; }
        };
        char lb[640];
        if (!rok) {
            if (st->gen != mygen) return;  // superseded or session ended while rendering
            st->last_error = ast.error;
            st->fails++;
            if (st->audio) st->audio->note_decode(false, "amus page " + std::to_string(page) + ": " + ast.error);
            snprintf(lb, sizeof(lb), "[s3] AMUS FM render page=%d FAILED: %s\n", page, ast.error.c_str());
            push_log(lb);
            return;
        }
        auto snd = std::make_shared<S35Sound>(std::move(rendered));
        // Cache the finished page even if the request was superseded meanwhile (the next request
        // for this page then starts instantly); only fresh requests start playback / update stats.
        st->cache[page] = snd;
        st->cache_stats[page] = ast;
        if (st->gen != mygen) return;
        st->last_tempo = ast.tempo;
        st->last_peak = ast.peak;
        st->last_clipped = ast.clipped;
        st->last_ms = ast.rendered_ms;
        st->last_notes = ast.note_events;
        st->last_rms = ast.rms;
        st->last_error.clear();
        snprintf(lb, sizeof(lb),
                 "[s3] AMUS FM render page=%d ok tracks=%d/%d notes=%d ons=%d loop_ms=%d rendered_ms=%d tempo=%d tick_us=%d peak=%d rms=%.1f clipped=%d (async)\n",
                 page, ast.tracks_used, ast.tracks, ast.note_events, ast.note_ons, ast.loop_ms, ast.rendered_ms,
                 ast.tempo, ast.tick_us, ast.peak, ast.rms, ast.clipped);
        push_log(lb);
        bool bp = st->audio && st->audio->bgm_play(page, snd, 0, 100, 0, nm);
        if (bp) {
            st->plays++;
            st->last_page = page;
            if (st->audio) st->audio->note_decode(true);
            snprintf(lb, sizeof(lb), "[s3] S play_music page=%d -> [AMUS FM YM2608] file='%s' -> playing (async ready)\n", page, nm.c_str());
            push_log(lb);
        } else {
            st->fails++;
            if (st->audio) st->audio->note_decode(false, "AMUS bgm_play failed page " + std::to_string(page));
        }
    }

    long long now() const { return I ? I->now_ms() : 0; }
    bool auto_on() const { return I && I->auto_click_on(); }
    void s3sleep(int ms) {
        if (!I) return;
        if (auto_on()) { if (ms > 0) I->sleep_ms(std::min(ms, 2)); }
        else I->sleep_ms(ms);
    }
    void logf(const char* fmt, ...) {
        if (!I) return;
        char b[1024];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(b, sizeof(b), fmt, ap);
        va_end(ap);
        I->logf("%s", b);
    }

    // ---------------- init ----------------
    bool init() {
        std::string ad, ac;
        std::vector<DirEntry> ents;
        if (list_dir_utf8(root, ents)) {
            for (auto& e : ents) {
                if (e.is_dir) continue;
                std::string l = e.name;
                for (char& c : l) c = (char)tolower((unsigned char)c);
                if (l == "adisk.dat") ad = root + "/" + e.name;
                else if (l == "acg.dat") ac = root + "/" + e.name;
            }
        }
        if (ad.empty() || !adisk.open(ad)) { logf("[s3] cannot open ADISK.DAT\n"); return false; }
        if (!ac.empty()) acg.open(ac);
        palette_init();
        init_windows();
        init_text();
        load_captions();
        audio_init();
        if (!page_jump(0, 2)) { logf("[s3] cannot load scenario page 0\n"); return false; }
        logf("[s3] init: ADISK pages=%d ACG=%d page0=%d bytes\n", (int)(adisk.link.size() / 2), acg.loaded ? 1 : 0,
             cur ? (int)cur->size() : 0);
        return true;
    }

    void palette_init() {
        static const uint8_t base[16][3] = {
            {0x00,0x00,0x00},{0x00,0x00,0xaa},{0xaa,0x00,0x00},{0xaa,0x00,0xaa},{0x00,0x00,0x00},{0x00,0xaa,0xaa},
            {0xaa,0xaa,0x00},{0xdd,0xdd,0xdd},{0x77,0x77,0x77},{0x00,0x00,0xff},{0xff,0x00,0x00},{0xff,0x00,0xff},
            {0x00,0xff,0x00},{0x00,0xff,0xff},{0xff,0xff,0x00},{0xff,0xff,0xff}
        };
        for (int i = 0; i < 16; i++) { prog_r[i] = base[i][0]; prog_g[i] = base[i][1]; prog_b[i] = base[i][2]; }
        for (int i = 0x1f; i < 0xf0; i += 0x10) { prog_r[i] = prog_g[i] = prog_b[i] = 255; }
        for (int i = 1; i <= 7; i++)
            for (int j = 0; j <= 7; j++) {
                int n = 255 * j / 7;
                int idx = 0xc0 + i * 8 + j;
                prog_r[idx] = (i & 4) ? n : 0; prog_g[idx] = (i & 2) ? n : 0; prog_b[idx] = (i & 1) ? n : 0;
            }
        memcpy(scr_r, prog_r, 256); memcpy(scr_g, prog_g, 256); memcpy(scr_b, prog_b, 256);
    }
    void set_palette(int index, int r, int g, int b) {
        if (index < 0 || index > 255) return;
        r &= 255; g &= 255; b &= 255;
        if (index < 16) { r = (r & 0xf) * 0x11; g = (g & 0xf) * 0x11; b = (b & 0xf) * 0x11; }
        prog_r[index] = scr_r[index] = (uint8_t)r;
        prog_g[index] = scr_g[index] = (uint8_t)g;
        prog_b[index] = scr_b[index] = (uint8_t)b;
    }

    void init_windows() {
        for (int i = 0; i < 10; i++) {
            text_w[i] = Window();
            text_w[i].sx = 8; text_w[i].sy = 311; text_w[i].ex = 623; text_w[i].ey = 391;
            text_w[i].frame = true; text_w[i].save = false;
            menu_w[i] = Window();
            menu_w[i].sx = 464; menu_w[i].sy = 80; menu_w[i].ex = 623; menu_w[i].ey = 240;
            menu_w[i].frame = true; menu_w[i].save = true;
        }
    }
    void init_text() {
        text_pos_x = text_origin_x = text_w[0].sx;
        text_pos_y = text_w[0].sy + 2;
        text_line_height = 0;
        text_style = TextStyle(); menu_style = TextStyle();
        menu_style.line_space = 4;
    }
    void load_captions() {
        std::vector<uint8_t> raw;
        if (!read_file_utf8(root + "/AG00.DAT", raw) && !read_file_utf8(root + "/ag00.dat", raw)) return;
        std::string s((const char*)raw.data(), raw.size());
        // first line "d0,d1,d2,d3" then d1 verb captions then d2 obj captions
        size_t p = 0;
        auto getline = [&]() -> std::string {
            size_t e = s.find('\n', p);
            if (e == std::string::npos) e = s.size();
            std::string r = s.substr(p, e - p);
            if (!r.empty() && r.back() == '\r') r.pop_back();
            p = e + 1;
            return r;
        };
        std::string h = getline();
        int d0 = 0, d1 = 0, d2 = 0, d3 = 0;
        sscanf(h.c_str(), "%d,%d,%d,%d", &d0, &d1, &d2, &d3);
        caption_verb.clear(); caption_obj.clear();
        for (int i = 0; i < d1 && i < 128; i++) caption_verb.push_back(getline());
        for (int i = 0; i < d2 && i < 256; i++) caption_obj.push_back(getline());
    }

    // ---------------- audio init / music / pcm ----------------
    void audio_init() {
        {
            std::lock_guard<std::mutex> lk(amus_sh->mu);
            amus_sh->gen++;  // invalidate any worker from an earlier session
            amus_sh->cache.clear();
            amus_sh->cache_stats.clear();
            amus_sh->plays = amus_sh->fails = 0;
            amus_sh->last_page = amus_sh->last_tempo = amus_sh->last_peak = amus_sh->last_clipped = amus_sh->last_ms = amus_sh->last_notes = 0;
            amus_sh->last_rms = 0.0;
            amus_sh->last_error.clear();
        }
        playlist.clear();
        for (int i = 0; i < 100; i++) cd_track[i] = 0;
        game_key.clear();
        std::string pl_path;  // relative to root
        std::vector<uint8_t> raw;
        if (read_file_utf8(root + "/system3.ini", raw)) {
            std::string s((const char*)raw.data(), raw.size());
            auto getval = [&](const char* key) -> std::string {
                std::string k = key;
                size_t p = 0;
                while ((p = s.find(k, p)) != std::string::npos) {
                    bool at_line_start = (p == 0 || s[p - 1] == '\n' || s[p - 1] == '\r' || s[p - 1] == ' ' || s[p - 1] == '\t');
                    if (!at_line_start) { p += k.size(); continue; }
                    size_t eq = s.find('=', p + k.size());
                    if (eq == std::string::npos) break;
                    std::string v = s.substr(eq + 1, s.find_first_of("\r\n", eq) - eq - 1);
                    size_t a = v.find_first_not_of(" \t"), b = v.find_last_not_of(" \t");
                    return a == std::string::npos ? std::string() : v.substr(a, b - a + 1);
                }
                return std::string();
            };
            game_key = getval("game");
            pl_path = getval("playlist");
            for (char& c : pl_path) if (c == '\\') c = '/';
        }
        if (!pl_path.empty()) {
            std::vector<uint8_t> pdata;
            if (read_file_utf8(root + "/" + pl_path, pdata)) {
                std::string p((const char*)pdata.data(), pdata.size());
                size_t pos = 0;
                while (pos <= p.size()) {
                    size_t e = p.find('\n', pos);
                    if (e == std::string::npos) e = p.size();
                    std::string line = p.substr(pos, e - pos);
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    for (char& c : line) if (c == '\\') c = '/';
                    playlist.push_back(line);
                    if (e >= p.size()) break;
                    pos = e + 1;
                }
                while (!playlist.empty() && playlist.back().empty()) playlist.pop_back();
            }
        }
        // Sound-device CD playlist mapping (system3-sdl2 MAKO::select_sound(BGM_CD)): the CN builds
        // ship system3.ini with playlist=bgm\playlist.txt and the bundled system3.exe plays CD audio
        // through it, so enable the mapping at startup whenever a playlist is present.
        if (!playlist.empty()) select_sound_cd();
        awav.open(root + "/AWAV.DAT");
        amse.open(root + "/AMSE.DAT");
        amus.open(root + "/AMUS.DAT");
        amus_pages = amus.loaded ? s35_amus_page_count(amus.file.data(), amus.file.size()) : 0;
        {
            std::lock_guard<std::mutex> lk(amus_sh->mu);
            amus_sh->audio = I ? I->audio : nullptr;
            amus_sh->log = I ? I->log_pending : nullptr;
        }
        amus_fm_enabled = true;
        if (const char* ev = std::getenv("VGEMU_SYS35_AMUS")) {
            if (ev[0] == '0' || ev[0] == 'n' || ev[0] == 'N' || ev[0] == 'f' || ev[0] == 'F') amus_fm_enabled = false;
        }
        logf("[s3] audio_init: game=%s playlist entries=%d cd_track[1..4]=%d,%d,%d,%d AMUS=%d pages=%d fm=%s AMSE=%d AWAV=%d\n",
             game_key.c_str(), (int)playlist.size(), cd_track[1], cd_track[2], cd_track[3], cd_track[4],
             (int)amus.loaded, amus_pages, amus_fm_enabled ? "ym2608" : "off", (int)amse.loaded, (int)awav.loaded);
    }

    void select_sound_cd() {
        static const int tracks41[] = {2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 1};
        static const int tracks42[] = {2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 1};
        for (int i = 0; i < 100; i++) cd_track[i] = 0;
        if (game_key == "rance41") { for (size_t i = 0; i < sizeof(tracks41) / sizeof(tracks41[0]); i++) cd_track[i + 1] = tracks41[i]; }
        else if (game_key == "rance42") { for (size_t i = 0; i < sizeof(tracks42) / sizeof(tracks42[0]); i++) cd_track[i + 1] = tracks42[i]; }
        else { for (int i = 1; i < 100; i++) cd_track[i] = i; }
        logf("[s3] CD playlist mapping enabled for game '%s'\n", game_key.c_str());
    }

    bool cd_available() const { return !playlist.empty(); }

    void stop_music() {
        { std::lock_guard<std::mutex> lk(amus_sh->mu); amus_sh->gen++; }  // invalidate in-flight AMUS renders
        if (I->audio) I->audio->bgm_stop_all(0);
        current_music = 0;
        music_stops++;
    }

    // SACT/MAKO music entry: the System3.0 VM issues S <page> (play_music). The real song bytes
    // live in AMUS.DAT (17 pages in Rance 4.1, 19 in Rance 4.2); page N is decoded by sys35_fm and
    // rendered through YM2608 FM into a PCM buffer, then handed to Sys35Audio::bgm_play (id=page).
    // When AMUS.DAT is absent/disabled/failed the historical CD-playlist (MP3/OGG/WAV) path is kept.
    void play_music(int page) {
        if (current_music == page) return;
        stop_music();
        if (page <= 0) return;
        int track = page < 100 ? cd_track[page] : 0;
        bool ok = false;
        bool from_amus = false;
        const bool amus_path = amus_fm_enabled && amus.loaded && page <= amus_pages;
        if (amus_path) {
            std::shared_ptr<const S35Sound> snd;
            long long mygen = 0;
            {
                std::lock_guard<std::mutex> lk(amus_sh->mu);
                auto it = amus_sh->cache.find(page);
                if (it != amus_sh->cache.end()) snd = it->second;
                if (snd) {
                    auto sit = amus_sh->cache_stats.find(page);
                    if (sit != amus_sh->cache_stats.end()) {
                        const S35AmusStats& ast = sit->second;
                        amus_sh->last_tempo = ast.tempo; amus_sh->last_peak = ast.peak; amus_sh->last_clipped = ast.clipped;
                        amus_sh->last_ms = ast.rendered_ms; amus_sh->last_notes = ast.note_events; amus_sh->last_rms = ast.rms;
                    }
                } else {
                    mygen = amus_sh->gen;
                }
            }
            if (snd) {
                std::string nm = "AMUS.DAT#" + std::to_string(page) + " (YM2608 FM)";
                last_music_file = nm;
                ok = I->audio && I->audio->bgm_play(page, snd, 0, 100, 0, nm);
                if (ok) {
                    from_amus = true;
                    std::lock_guard<std::mutex> lk(amus_sh->mu);
                    amus_sh->plays++;
                    amus_sh->last_page = page;
                }
            } else {
                // First request for this page: render on a detached worker (VM keeps running).
                int cap_ms = 0;
                if (const char* ev = std::getenv("VGEMU_SYS35_AMUS_MS")) { int v = atoi(ev); if (v > 0) cap_ms = v; }
                std::string nm = "AMUS.DAT#" + std::to_string(page) + " (YM2608 FM)";
                last_music_file = nm;
                std::thread(amus_worker, amus_sh, amus.file, page, mygen, cap_ms).detach();
                current_music = page;
                next_loop = 0;
                music_plays++;
                last_music_ok = true;
                logf("[s3] S play_music page=%d -> track=%d [AMUS FM YM2608 async render] file='%s' -> queued\n", page, track, nm.c_str());
                return;
            }
        }
        if (!ok) {
            if (track > 0 && cd_available()) {
                if (track < (int)playlist.size() && !playlist[track].empty() && playlist[track][0] != '#') {
                    const std::string& rel = playlist[track];
                    last_music_file = rel;
                    int loop = next_loop;  // 0 = infinite
                    ok = I->audio && I->audio->bgm_play_file(page, root + "/" + rel, 0, 100, loop, rel);
                }
            }
        }
        last_music_ok = ok;
        current_music = page;
        next_loop = 0;
        if (ok) {
            music_plays++;
            decode_ok++;
            if (I->audio) I->audio->note_decode(true);
        } else {
            music_fails++;
            if (amus_path) { std::lock_guard<std::mutex> lk(amus_sh->mu); amus_sh->fails++; }
            if (I->audio) I->audio->note_decode(false, "music page " + std::to_string(page) + " track " + std::to_string(track));
        }
        if (music_plays <= 80 || !ok)
            logf("[s3] S play_music page=%d -> track=%d %s file='%s' -> %s\n", page, track,
                 from_amus ? "[AMUS FM YM2608]" : "[playlist]", last_music_file.c_str(),
                 ok ? "playing" : "FAILED(no AMUS page; playlist track missing)");
    }

    bool check_music() {
        return I->audio && I->audio->bgm_playing();
    }

    // Y101..105 PCM: AMUS.DAT (4-bit MML PCM, optional "MP" header), AMSE.DAT (4-bit 8 kHz), AWAV.DAT (WAV)
    static std::shared_ptr<S35Sound> s3_pcm_from_4bit(const std::vector<uint8_t>& data, size_t pos, bool zero_terminated, int freq, bool amse_style) {
        auto snd = std::make_shared<S35Sound>();
        snd->rate = freq > 0 ? freq : 8000;
        snd->channels = 1;
        snd->kind = "s3pcm4";
        for (size_t i = pos; i < data.size(); i++) {
            uint8_t b = data[i];
            if (zero_terminated && b == 0) break;
            int hi = b & 0xf0, lo = (b & 0x0f) << 4;
            snd->pcm.push_back((int16_t)(((int)hi - 128) << 8));
            snd->pcm.push_back((int16_t)(((int)lo - 128) << 8));
        }
        (void)amse_style;
        return snd;
    }

    std::shared_ptr<S35Sound> load_s3_pcm(int page) {
        std::string tag;
        if (awav.loaded) {
            auto data = awav.load(page);
            if (!data.empty()) {
                auto snd = std::make_shared<S35Sound>();
                std::string err;
                if (s35_decode_audio(data.data(), data.size(), *snd, &err)) { snd->kind = "s3awav"; return snd; }
            }
        }
        if (amse.loaded) {
            auto data = amse.load(page);
            if (data.size() > 12) {
                uint32_t size = (uint32_t)data[8] | ((uint32_t)data[9] << 8) | ((uint32_t)data[10] << 16) | ((uint32_t)data[11] << 24);
                if (size > data.size()) size = (uint32_t)data.size();
                if (size > 12) return s3_pcm_from_4bit(data, 12, false, 8000, true);
            }
        }
        if (amus.loaded) {
            auto data = amus.load(page);
            if (!data.empty()) {
                size_t pos = 0;
                int freq = 8000;
                if (data.size() >= 16 && data[0] == 'M' && data[1] == 'P' && data[2] == 100 && data[3] == 0) {
                    freq = (data[4] | (data[5] << 8)) * 100;
                    pos = 16;
                }
                if (freq > 0) return s3_pcm_from_4bit(data, pos, true, freq, false);
            }
        }
        return nullptr;
    }

    void play_pcm(int page, int loops) {
        if (!I->audio) return;
        const int key = 30000;
        auto snd = load_s3_pcm(page);
        if (!snd || snd->pcm.empty()) {
            pcm_fails++;
            logf("[s3] Y103 play_pcm page=%d loops=%d -> no PCM data (AMUS/AMSE/AWAV)\n", page, loops);
            return;
        }
        int loop_count = loops ? loops : 0;  // mako: loops ? loops : -1 (infinite)
        I->audio->se_play(key, snd, loop_count, 0, 100);
        pcm_plays++;
        decode_ok++;
        I->audio->note_decode(true);
        if (pcm_plays <= 40) logf("[s3] Y103 play_pcm page=%d loops=%d -> playing (%d ms, %d Hz)\n", page, loops, snd->ms(), snd->rate);
    }

    void stop_pcm() {
        if (I->audio) I->audio->se_stop(30000, 0);
    }

    bool check_pcm() {
        return I->audio && I->audio->se_is_playing(30000);
    }

    // ---------------- scenario ----------------
    bool load_page(int pg) {
        if (pg < 0) return false;
        if ((size_t)pg < pages.size() && page_loaded[pg]) return true;
        auto d = adisk.load(pg + 1);
        if (d.empty()) return false;
        if ((size_t)pg >= pages.size()) { pages.resize(pg + 1); page_loaded.resize(pg + 1, 0); }
        pages[pg] = std::move(d);
        page_loaded[pg] = 1;
        return true;
    }
    bool page_jump(int pg, int ad) {
        if (!load_page(pg)) { cur = nullptr; page = pg; addr = cmd_addr = ad; return false; }
        cur = &pages[pg];
        page = pg; cmd_addr = addr = ad;
        return true;
    }
    int default_addr() const { return cur && cur->size() >= 2 ? ((*cur)[0] | ((*cur)[1] << 8)) : 2; }
    bool more(int n = 1) const { return cur && addr >= 0 && (size_t)(addr + n) <= cur->size(); }
    uint8_t getd() { if (!more()) return 0; return (*cur)[addr++]; }
    uint16_t getw() { uint16_t w = getd(); w |= (uint16_t)getd() << 8; return w; }
    void ungetd() { if (addr > 0) addr--; }
    void jump_to(int a) { cmd_addr = addr = a; }
    uint8_t fetch_command() {
        if (!cur || addr < 2 || (size_t)addr >= cur->size()) {
            logf("[s3] scenario invalid address %d:%04x\n", page, addr);
            return 0;
        }
        if (page == 0 && addr == 2 && cur->size() > 5 && (*cur)[2] == 'R' && (*cur)[3] == 'E' && (*cur)[4] == 'V') addr = 5;
        cmd_addr = addr;
        return getd();
    }
    void label_call(int label) {
        if (label == 0) {
            int i = (int)call_stack.size() - 1;
            while (i >= 0 && call_stack[i].is_page) i--;
            if (i < 0) { logf("[s3] label stack underflow\n"); return; }
            int tgt = call_stack[i].addr;
            call_stack.erase(call_stack.begin() + i);
            jump_to(tgt);
        } else {
            call_stack.push_back(Frame{false, (uint8_t)page, (uint16_t)addr});
            jump_to(label);
        }
    }
    void page_call(int target) {
        if (target == 0) {
            int i = (int)call_stack.size() - 1;
            while (i >= 0 && !call_stack[i].is_page) i--;
            if (i < 0) { logf("[s3] page stack underflow\n"); return; }
            Frame fr = call_stack[i];
            call_stack.erase(call_stack.begin() + i);
            page_jump(fr.page, fr.addr);
        } else {
            call_stack.push_back(Frame{true, (uint8_t)page, (uint16_t)addr});
            page_jump(target, 2);
        }
    }
    size_t label_stack_size() const { size_t n = 0; for (auto& f : call_stack) if (!f.is_page) n++; return n; }
    size_t page_stack_size() const { size_t n = 0; for (auto& f : call_stack) if (f.is_page) n++; return n; }
    void label_stack_pop() { for (int i = (int)call_stack.size() - 1; i >= 0; i--) if (!call_stack[i].is_page) { call_stack.erase(call_stack.begin() + i); return; } }
    void page_stack_pop() { for (int i = (int)call_stack.size() - 1; i >= 0; i--) if (call_stack[i].is_page) { call_stack.erase(call_stack.begin() + i); return; } }
    void label_stack_clear() { call_stack.erase(std::remove_if(call_stack.begin(), call_stack.end(), [](const Frame& f) { return !f.is_page; }), call_stack.end()); }
    void page_stack_clear() { call_stack.erase(std::remove_if(call_stack.begin(), call_stack.end(), [](const Frame& f) { return f.is_page; }), call_stack.end()); }

    uint16_t cali() {
        uint32_t st[256];
        int p = 1;
        bool ok = false;
        while (p > 0) {
            int dat = getd();
            if (dat >= 0x80 && dat <= 0xbf) {
                if (p < 255) st[p++] = var[dat & 0x3f];
            } else if (dat >= 0xc0) {
                int idx = ((dat & 0x3f) << 8) | getd();
                if (p < 255) st[p++] = idx < MAX_VAR ? var[idx] : 0;
            } else if (dat <= 0x3f) {
                if (p < 255) st[p++] = (uint32_t)(((dat & 0x3f) << 8) | getd());
            } else if (dat <= 0x76) {
                if (p < 255) st[p++] = (uint32_t)(dat & 0x3f);
            } else if (dat == 0x77) {
                if (p >= 3) { st[p - 2] = st[p - 2] * st[p - 1]; if (st[p - 2] > 65535) st[p - 2] = 65535; p--; }
            } else if (dat == 0x78) {
                if (p >= 3) { if (st[p - 1]) st[p - 2] = st[p - 2] / st[p - 1]; else st[p - 2] = 65535; p--; }
            } else if (dat == 0x79) {
                if (p >= 3) { st[p - 2] = st[p - 2] + st[p - 1]; if (st[p - 2] > 65535) st[p - 2] = 65535; p--; }
            } else if (dat == 0x7a) {
                if (p >= 3) { st[p - 2] = st[p - 2] > st[p - 1] ? st[p - 2] - st[p - 1] : 0; p--; }
            } else if (dat == 0x7b) {
                if (p >= 3) { st[p - 2] = st[p - 2] == st[p - 1] ? 1 : 0; p--; }
            } else if (dat == 0x7c) {
                if (p >= 3) { st[p - 2] = st[p - 2] < st[p - 1] ? 1 : 0; p--; }
            } else if (dat == 0x7d) {
                if (p >= 3) { st[p - 2] = st[p - 2] > st[p - 1] ? 1 : 0; p--; }
            } else if (dat == 0x7e) {
                if (p >= 3) { st[p - 2] = st[p - 2] != st[p - 1] ? 1 : 0; p--; }
            } else if (dat == 0x7f) {
                if (p == 2) ok = true;
                p = 0;
            }
        }
        if (!ok) { unknown++; if (unknown < 40) logf("[s3] cali invalid at %d:%04x\n", page, cmd_addr); }
        return (uint16_t)(st[1] & 0xffff);
    }
    uint16_t cali2() {
        uint16_t val = 0;
        uint8_t dat = getd();
        if (dat >= 0x80 && dat <= 0xbf) val = dat & 0x3f;
        else if (dat >= 0xc0) val = (uint16_t)(((dat & 0x3f) << 8) | getd());
        else { unknown++; }
        if (getd() != 0x7f) unknown++;
        return val;
    }

    // ---------------- input ----------------
    uint8_t get_key(bool notify = true) {
        (void)notify;
        if (auto_on()) {
            uint8_t v = (auto_tick++ & 1) ? 0 : 0x10;
            return v;
        }
        uint8_t v = key_state;
        if (now() < hold_until) v |= key_latch;
        else key_latch = 0;
        return v;
    }
    void wait_key_release(uint8_t mask = 0xff) {
        int guard = 0;
        while (!I->quit && (get_key() & mask) && ++guard < 1000) s3sleep(16);
    }
    void get_cursor(int* x, int* y) { *x = mouse_x; *y = mouse_y; }
    void set_cursor(int x, int y) { mouse_x = x; mouse_y = y; }
    int get_wheel() { int v = wheel; wheel = 0; return v; }

    void on_input(int key, bool down) {
        long long t = now();
        if (key == 0) {
            if (down) { key_state |= 0x10; key_latch |= 0x10; hold_until = t + 80; }
            else { key_state &= ~0x10; }
        } else if (key == 1) {
            if (down) { key_state |= 0x40; key_latch |= 0x40; hold_until = std::max(hold_until, t + 80); }
            else key_state &= ~0x40;
        } else if (key == 2 || key == 3 || key == 4 || key == 5) {
            uint8_t bit = key == 2 ? 0x01 : key == 3 ? 0x02 : key == 4 ? 0x04 : 0x08;
            if (down) { key_state |= bit; key_latch |= bit; hold_until = std::max(hold_until, t + 80); }
            else key_state &= ~bit;
        }
    }

    // ---------------- drawing primitives ----------------
    uint8_t& pix(int screen, int x, int y) { return vram[screen][y][x]; }
    static uint8_t clampc(int v) { return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v)); }
    void box_fill(int screen, int sx, int sy, int ex, int ey, uint8_t color) {
        sx = std::max(0, sx); sy = std::max(0, sy); ex = std::min(SW - 1, ex); ey = std::min(SH - 1, ey);
        if (ex < sx || ey < sy) return;
        for (int y = sy; y <= ey; y++) memset(&vram[screen][y][sx], color, (size_t)(ex - sx + 1));
    }
    void box_line(int screen, int sx, int sy, int ex, int ey, uint8_t color) {
        if (ex < sx || ey < sy) return;
        for (int x = std::max(0, sx); x <= std::min(SW - 1, ex); x++) {
            if (sy >= 0 && sy < SH) vram[screen][sy][x] = color;
            if (ey >= 0 && ey < SH) vram[screen][ey][x] = color;
        }
        for (int y = std::max(0, sy); y <= std::min(SH - 1, ey); y++) {
            if (sx >= 0 && sx < SW) vram[screen][y][sx] = color;
            if (ex >= 0 && ex < SW) vram[screen][y][ex] = color;
        }
    }
    void draw_window(int sx, int sy, int ex, int ey, bool frame, uint8_t frame_color, uint8_t back_color) {
        box_fill(0, sx, sy, ex, ey, back_color);
        if (frame) {
            box_fill(0, sx + 1, sy + 1, ex - 1, sy + 2, frame_color);
            box_fill(0, sx + 1, ey - 2, ex - 1, ey - 1, frame_color);
            box_fill(0, sx + 1, sy + 1, sx + 2, ey - 1, frame_color);
            box_fill(0, ex - 2, sy + 1, ex - 1, ey - 1, frame_color);
            box_line(0, sx + 4, sy + 4, ex - 4, ey - 4, frame_color);
        }
    }
    void copy_screen(int src, int dest, int sx, int sy, int ex, int ey, int dx, int dy, int transparent = -1) {
        int w = ex - sx + 1, h = ey - sy + 1;
        if (w <= 0 || h <= 0) return;
        // copy via temporary to handle overlap
        std::vector<uint8_t> tmp((size_t)w * h);
        for (int y = 0; y < h; y++) {
            int syy = sy + y;
            for (int x = 0; x < w; x++) {
                int sxx = sx + x;
                tmp[(size_t)y * w + x] = (sxx >= 0 && sxx < SW && syy >= 0 && syy < SH) ? vram[src][syy][sxx] : 0;
            }
        }
        for (int y = 0; y < h; y++) {
            int dyy = dy + y;
            if (dyy < 0 || dyy >= SH) continue;
            for (int x = 0; x < w; x++) {
                int dxx = dx + x;
                if (dxx < 0 || dxx >= SW) continue;
                uint8_t c = tmp[(size_t)y * w + x];
                if (transparent >= 0 && c == (uint8_t)transparent) continue;
                vram[dest][dyy][dxx] = c;
            }
        }
    }
    void paint(int x, int y, uint8_t color) {
        if (x < 0 || y < 0 || x >= SW || y >= SH) return;
        uint8_t old = vram[0][y][x];
        if (old == color) return;
        std::vector<std::pair<int, int>> stk;
        stk.emplace_back(x, y);
        while (!stk.empty()) {
            auto pr = stk.back(); stk.pop_back();
            int px = pr.first, py = pr.second;
            if (px < 0 || py < 0 || px >= SW || py >= screen_h || vram[0][py][px] != old) continue;
            while (px > 0 && vram[0][py][px - 1] == old) px--;
            while (px < SW && vram[0][py][px] == old) {
                vram[0][py][px] = color;
                if (py > 0 && vram[0][py - 1][px] == old) stk.emplace_back(px, py - 1);
                if (py + 1 < screen_h && vram[0][py + 1][px] == old) stk.emplace_back(px, py + 1);
                px++;
            }
            if (stk.size() > 2000000) break;
        }
    }
    std::vector<uint8_t> save_rect(int x, int y, int w, int h) {
        std::vector<uint8_t> r;
        if (w <= 0 || h <= 0) return r;
        r.assign((size_t)w * h, 0);
        for (int yy = 0; yy < h; yy++) {
            int syy = y + yy;
            if (syy < 0 || syy >= SH) continue;
            for (int xx = 0; xx < w; xx++) {
                int sxx = x + xx;
                if (sxx >= 0 && sxx < SW) r[(size_t)yy * w + xx] = vram[0][syy][sxx];
            }
        }
        return r;
    }
    void restore_rect(int x, int y, int w, int h, const std::vector<uint8_t>& r) {
        if (w <= 0 || h <= 0 || r.size() < (size_t)w * h) return;
        for (int yy = 0; yy < h; yy++) {
            int dyy = y + yy;
            if (dyy < 0 || dyy >= SH) continue;
            for (int xx = 0; xx < w; xx++) {
                int dxx = x + xx;
                if (dxx >= 0 && dxx < SW) vram[0][dyy][dxx] = r[(size_t)yy * w + xx];
            }
        }
    }

    // ---------------- text ----------------
    static uint32_t zenkaku_cp(uint32_t cp) {
        if (cp == ' ') return 0x3000;
        if (cp >= '!' && cp <= '~') return 0xFF01 + (cp - '!');
        return cp;
    }
    static uint32_t hankaku_cp(uint32_t cp) {
        if (cp == 0x3000) return ' ';
        if (cp >= 0xFF01 && cp <= 0xFF5E) return '!' + (cp - 0xFF01);
        return cp;
    }
    static bool cp_is_wide(uint32_t cp) {
        if (cp < 0x80) return false;
        if (cp >= 0xFF61 && cp <= 0xFF9F) return false;
        if (cp >= 0x2000 && cp <= 0x206F) return false;
        return true;
    }
    // GAIJI.DAT (System3 external 16x16 bitmap glyphs): records of [cell, row, 32-byte 1bpp bitmap],
    // valid when cell in 0x21..0x7e and row in 0x76..0x77; index = (row-0x76)*94 + (cell-0x21)
    // -> Unicode PUA U+E000 + index (GAIJI_FIRST..GAIJI_LAST, 188 glyphs). The CN Rance 4.1/4.2 scripts
    // use these for the date/time digits in the load list (e.g. U+E001.. month), so rendering them is
    // required for the load-list metadata to be readable (reference: system3-sdl2 sys/ags.cpp + ags_text.cpp).
    uint8_t gaiji[188][32] = {};
    bool gaiji_loaded = false;
    int gaiji_count = 0;
    void load_gaiji() {
        if (gaiji_loaded) return;
        gaiji_loaded = true;
        std::vector<uint8_t> f;
        if (!read_file_utf8(root + "/GAIJI.DAT", f) || f.empty()) {
            logf("[s3] GAIJI.DAT not present; PUA gaiji glyphs render blank\n");
            return;
        }
        memset(gaiji, 0, sizeof(gaiji));
        int n = 0;
        size_t p = 0;
        while (p + 2 <= f.size()) {
            int cell = f[p], row = f[p + 1];
            p += 2;
            if (p + 32 > f.size()) break;
            if (row >= 0x76 && row <= 0x77 && cell >= 0x21 && cell <= 0x7e) {
                int idx = (row - 0x76) * 94 + (cell - 0x21);
                if (idx >= 0 && idx < 188) { memcpy(gaiji[idx], &f[p], 32); n++; }
            }
            p += 32;
        }
        gaiji_count = n;
        logf("[s3] GAIJI.DAT loaded: bytes=%d entries=%d\n", (int)f.size(), n);
    }
    void draw_gaiji_bitmap(uint32_t cp, int x, int y, int size, int screen, uint8_t color) {
        int idx = (int)cp - 0xE000;
        if (idx < 0 || idx >= 188) return;
        load_gaiji();
        const uint8_t* bmp = gaiji[idx];
        if (size <= 0) size = 16;
        for (int yy = 0; yy < size; yy++) {
            int py = y + yy;
            if (py < 0 || py >= SH) continue;
            int ry = (yy * 16) / size;
            uint8_t l = bmp[ry * 2], r = bmp[ry * 2 + 1];
            for (int xx = 0; xx < size; xx++) {
                int px = x + xx;
                if (px < 0 || px >= SW) continue;
                int rx = (xx * 16) / size;
                uint8_t bit = rx < 8 ? (l & (0x80 >> rx)) : (r & (0x80 >> (rx - 8)));
                if (bit) vram[screen][py][px] = color;
            }
        }
    }
    void draw_codes_span(const std::vector<uint32_t>& codes, size_t from, size_t to) {
        int size = text_style.font_size > 0 ? text_style.font_size : 16;
        int screen = dest_screen;
        if (text_line_height < size) text_line_height = size;
        uint8_t color = (uint8_t)text_style.font_color;
        if (to > codes.size()) to = codes.size();
        for (size_t i = from; i < to; i++) {
            uint32_t cp = codes[i];
            if (cp >= 0xE000 && cp <= 0xE0BB) {
                draw_gaiji_bitmap(cp, text_pos_x, text_pos_y, size, screen, color);
                text_pos_x += size;
                continue;
            }
            if (cp >= 0xE000 && cp <= 0xEFFF) { text_pos_x += cp_is_wide(cp) ? size : size / 2; continue; }
            SoftGlyph gl;
            bool have = I->sact_glyph((uint32_t)cp, size, gl);
            int gx = text_pos_x;
            if (have) {
                for (int yy = 0; yy < gl.height; yy++) {
                    int py = text_pos_y + yy;
                    if (py < 0 || py >= SH) continue;
                    for (int xx = 0; xx < gl.width; xx++) {
                        uint8_t a = gl.alpha[(size_t)yy * gl.width + xx];
                        if (a < 72) continue;
                        int px = gx + xx;
                        if (px >= 0 && px < SW) vram[screen][py][px] = color;
                    }
                }
            }
            int adv = cp_is_wide(cp) ? size : size / 2;
            text_pos_x += adv;
        }
    }
    void draw_text(const std::string& raw, bool wait = false) {
        if (raw.empty()) return;
        std::string utf = raw;
        if ((SactState::s_cfg && SactState::s_cfg->text.has_encoding) || !is_valid_utf8(utf)) utf = SactState::decode_best(raw);
        std::vector<uint32_t> codes;
        for (uint32_t cp : utf8_codepoints(utf)) {
            if (cp == '\n' || cp == '\r') continue;
            codes.push_back(draw_hankaku ? hankaku_cp(cp) : zenkaku_cp(cp));
        }
        if (defining_menu) {
            for (uint32_t cp : codes) pending_menu.push_back((char16_t)cp);
            return;
        }
        if (wait && !auto_on()) {
            // Typewriter effect (NACT::draw_text in system3-sdl2): draw one character, then text_wait().
            for (size_t i = 0; i < codes.size(); i++) {
                draw_codes_span(codes, i, i + 1);
                type_chars++;
                type_waits++;
                text_wait();
            }
        } else {
            draw_codes_span(codes, 0, codes.size());
            type_chars += (long long)codes.size();
        }
        texts++;
        last_text = utf;
        if (I && (texts <= 200 || (texts % 50) == 0))
            I->logf("[s3] msg %d:%04x %s\n", page, cmd_addr, utf.c_str());
    }
    void text_newline() {
        text_pos_x = text_origin_x;
        int size = text_style.font_size > 0 ? text_style.font_size : 16;
        text_pos_y += std::max(size, text_line_height) + text_style.line_space;
        text_line_height = 0;
    }
    void reset_text_pos(int x, int y) { text_pos_x = text_origin_x = x; text_pos_y = y; text_line_height = 0; }
    void text_wait() {
        if (!text_wait_enb) return;
        if (auto_on()) return;  // fast-forward in automated runs
        long long end = now() + text_wait_time;
        while (!I->quit) {
            if (get_key(false) && wait_keydown) break;
            if (now() >= end) break;
            s3sleep(16);
        }
    }

    // ---------------- fade overlay (Y40..Y43) ----------------
    void fade_out(int duration_ms, bool white) {
        if (fade_level != 0) return;  // already faded
        fade_color = white ? 255 : 0;
        fade_outs++;
        logf("[s3] fade_out dur=%dms color=%s\n", duration_ms, white ? "white" : "black");
        if (duration_ms <= 0) { fade_level = 255; return; }
        long long start = now();
        int level = 0;
        while (level < 255 && !I->quit) {
            s3sleep(16);
            long long t = now() - start;
            level = t >= duration_ms ? 255 : (int)(t * 255 / duration_ms);
            fade_level = level;
        }
        fade_level = 255;
        logf("[s3] fade_out complete (level=255)\n");
    }
    void fade_in(int duration_ms) {
        if (fade_level == 0) return;
        fade_ins++;
        logf("[s3] fade_in dur=%dms\n", duration_ms);
        if (duration_ms <= 0) { fade_level = 0; return; }
        long long start = now();
        int level = 255;
        while (level > 0 && !I->quit) {
            s3sleep(16);
            long long t = now() - start;
            level = t >= duration_ms ? 0 : (int)((duration_ms - t) * 255 / duration_ms);
            fade_level = level;
        }
        fade_level = 0;
        logf("[s3] fade_in complete (level=0)\n");
    }

    // ---------------- software cursor (Y72/Y73) ----------------
    void load_cursor(int page) {
        if (!I) return;
        bool sv_valid = cg_dest_valid;
        int sv_x = cg_dest_x, sv_y = cg_dest_y, sv_dest = dest_screen;
        cg_dest_x = 0; cg_dest_y = 0; cg_dest_valid = true;
        dest_screen = 1;  // SCREEN_BACK
        load_cg(page, -1);
        cg_dest_valid = sv_valid; cg_dest_x = sv_x; cg_dest_y = sv_y; dest_screen = sv_dest;
        for (int i = 0; i < 10; i++) {
            uint8_t pat[34][34];
            memset(pat, 0, sizeof(pat));
            for (int y = 0; y < 32; y++) {
                for (int x = 0; x < 32; x++) {
                    int px = (x >> 1) + 16 * i;
                    pat[y + 1][x + 1] = (vram[1][y >> 1][px] & 0x0f) ? 1 : 0;
                }
            }
            for (int y = 1; y <= 32; y++) {
                for (int x = 1; x <= 32; x++) {
                    if (pat[y][x] == 0 && (pat[y - 1][x] == 1 || pat[y + 1][x] == 1 || pat[y][x - 1] == 1 || pat[y][x + 1] == 1))
                        pat[y][x] = 2;
                }
            }
            memcpy(cursor_pat[i], pat, sizeof(pat));
            cursor_valid[i] = true;
        }
        cursor_loads++;
        logf("[s3] Y72 load_cursor page=%d -> 10 cursor patterns built\n", page);
    }
    void select_cursor(int idx) {
        cursor_index = idx;
        cursor_selects++;
        logf("[s3] Y73 select_cursor index=%d (%s)\n", idx, (idx >= 1 && idx <= 10 && cursor_valid[idx - 1]) ? "custom" : "default");
    }

    // ---------------- Y27 text input dialog ----------------
    void text_dialog() {
        dialogs++;
        if (!I) return;
        int idx = tvar_index - 1;
        if (idx < 0 || idx >= MAX_STRVAR) { logf("[s3] Y27 text_dialog: bad tvar_index=%d\n", tvar_index); return; }
        int maxlen = tvar_maxlen > 0 ? tvar_maxlen : 64;
        std::string ext;
        {
            std::lock_guard<std::mutex> lk(I->in_mu);
            if (I->text_input_ready) { ext = I->text_input; I->text_input_ready = false; I->text_input.clear(); }
        }
        if (auto_on()) {
            if (!ext.empty()) tvar[idx] = ext;
            logf("[s3] Y27 text_dialog(auto): tvar[%d] max=%d -> '%s'%s\n", idx + 1, maxlen, tvar[idx].c_str(),
                 ext.empty() ? " (kept existing)" : " (from --text input)");
            return;
        }
        dialog_active = true;
        bool have_ext = !ext.empty();
        std::string cur = have_ext ? ext : tvar[idx];
        auto draw_at = [&](int x, int y, const std::string& utf, int col, int size) {
            for (uint32_t cp : utf8_codepoints(utf)) {
                SoftGlyph gl;
                if (I->sact_glyph(cp, size, gl)) {
                    for (int yy = 0; yy < gl.height; yy++) {
                        int py = y + yy;
                        if (py < 0 || py >= SH) continue;
                        for (int xx = 0; xx < gl.width; xx++) {
                            if (gl.alpha[(size_t)yy * gl.width + xx] < 72) continue;
                            int px = x + xx;
                            if (px >= 0 && px < SW) vram[0][py][px] = (uint8_t)col;
                        }
                    }
                }
                x += cp_is_wide(cp) ? size : size / 2;
            }
        };
        auto redraw = [&]() {
            int bx = 120, by = 150, bw = 400, bh = 110;
            box_fill(0, bx, by, bx + bw - 1, by + bh - 1, 1);
            box_line(0, bx, by, bx + bw - 1, by + bh - 1, 15);
            box_line(0, bx + 2, by + 2, bx + bw - 3, by + bh - 3, 15);
            draw_at(bx + 12, by + 10, "Y27 请输入文字（最多" + std::to_string(maxlen) + "个字符）", 15, 16);
            draw_at(bx + 12, by + 50, cur, 15, 16);
        };
        redraw();
        while (!I->quit && !have_ext) {
            std::string s2;
            bool got = false;
            {
                std::lock_guard<std::mutex> lk(I->in_mu);
                if (I->text_input_ready) { s2 = I->text_input; I->text_input_ready = false; I->text_input.clear(); got = true; }
            }
            if (got) { cur = s2; redraw(); break; }
            uint8_t k = get_key();
            if (k & 0x10) { wait_key_release(); break; }
            I->sleep_ms(16);
        }
        // truncate to maxlen codepoints
        std::string t;
        int n = 0;
        for (size_t i = 0; i < cur.size() && n < maxlen;) {
            int l = utf8_mblen((uint8_t)cur[i]);
            if (l < 1) l = 1;
            t.append(cur, i, (size_t)l);
            i += (size_t)l;
            n++;
        }
        tvar[idx] = t;
        dialog_active = false;
        logf("[s3] Y27 text_dialog: tvar[%d] max=%d -> '%s'\n", idx + 1, maxlen, tvar[idx].c_str());
    }

    void clear_text_window(int index, bool erase) {
        Window& w = text_w[index - 1];
        if (erase) box_fill(0, w.sx, w.sy, w.ex, w.ey, (uint8_t)text_style.back_color);
        reset_text_pos(w.sx, w.sy + 2);
    }
    bool return_text_line(int index) {
        text_newline();
        return text_pos_y + text_style.font_size > text_w[index - 1].ey;
    }
    void open_text_window(int index, bool erase) {
        Window& w = text_w[index - 1];
        int sx = w.sx - (w.frame ? 8 : 0), sy = w.sy - (w.frame ? 8 : 0);
        int ex = w.ex + (w.frame ? 8 : 0), ey = w.ey + (w.frame ? 8 : 0);
        int ww = ex - sx + 1, hh = ey - sy + 1;
        if (w.save) { w.screen = save_rect(sx, sy, ww, hh); w.sw = ww; w.sh = hh; }
        if (erase) draw_window(sx, sy, ex, ey, w.frame, (uint8_t)text_style.frame_color, (uint8_t)text_style.back_color);
        else if (w.save && !w.window.empty()) restore_rect(sx, sy, ww, hh, w.window);
        reset_text_pos(w.sx, w.sy + text_style.line_space);
    }
    void close_text_window(int index, bool update) {
        Window& w = text_w[index - 1];
        int sx = w.sx - (w.frame ? 8 : 0), sy = w.sy - (w.frame ? 8 : 0);
        int ex = w.ex + (w.frame ? 8 : 0), ey = w.ey + (w.frame ? 8 : 0);
        int ww = ex - sx + 1, hh = ey - sy + 1;
        if (w.save) {
            w.window = save_rect(sx, sy, ww, hh); w.sw = ww; w.sh = hh;
            if (!w.screen.empty()) restore_rect(sx, sy, ww, hh, w.screen);
        }
        if (update) reset_text_pos(w.sx, w.sy + text_style.line_space);
    }
    void draw_box(int index) {
        if (index == 0) { box_fill(dest_screen, 0, 0, 639, 479, 0); return; }
        if (index < 1 || index > 20) return;
        Box& b = box[index - 1];
        if (index <= 10) box_fill(dest_screen, b.sx, b.sy, b.ex, b.ey, b.color);
        else box_line(dest_screen, b.sx, b.sy, b.ex, b.ey, b.color);
    }

    // ---------------- menu ----------------
    void clear_menu_lines() { menu_lines.clear(); pending_menu.clear(); defining_menu = false; }
    void add_menu_line(const std::string& s) {
        std::string utf = s;
        if ((SactState::s_cfg && SactState::s_cfg->text.has_encoding) || !is_valid_utf8(utf)) utf = SactState::decode_best(utf);
        std::u16string u;
        for (uint32_t cp : utf8_codepoints(utf)) u.push_back((char16_t)(draw_hankaku ? hankaku_cp(cp) : zenkaku_cp(cp)));
        menu_lines.push_back(std::move(u));
    }
    void draw_menu_lines(int index) {
        Window& w = menu_w[index - 1];
        int y = w.sy + 2;
        for (auto& line : menu_lines) {
            std::string utf;
            for (char16_t c : line) {
                uint32_t cp = c;
                if (cp < 0x80) utf.push_back((char)cp);
                else if (cp < 0x800) { utf.push_back((char)(0xC0 | (cp >> 6))); utf.push_back((char)(0x80 | (cp & 0x3F))); }
                else { utf.push_back((char)(0xE0 | (cp >> 12))); utf.push_back((char)(0x80 | ((cp >> 6) & 0x3F))); utf.push_back((char)(0x80 | (cp & 0x3F))); }
            }
            int saved_x = text_pos_x, saved_y = text_pos_y;
            int saved_size = text_style.font_size, saved_color = text_style.font_color;
            text_pos_x = w.sx + 2; text_pos_y = y;
            // Menu lines use the menu style's font size/color (system3-sdl2 nact_window.cpp
            // draw_menu_lines: ags->draw_text(..., menu_style.font_size, menu_style.font_color)),
            // not the message text style. Required for the load list: text size is 24 there while
            // menu size is 16, so drawing the date with the text size overflowed the 143 px panel.
            text_style.font_size = menu_style.font_size;
            text_style.font_color = menu_style.font_color;
            draw_text(utf);
            text_style.font_size = saved_size; text_style.font_color = saved_color;
            text_pos_x = saved_x; text_pos_y = saved_y;
            y += menu_style.font_size + menu_style.line_space;
        }
    }
    int menu_window_bottom(int index) {
        Window& w = menu_w[index - 1];
        if (menu_fix) return w.ey;
        return w.sy + (int)menu_lines.size() * (menu_style.font_size + menu_style.line_space) - 1;
    }
    void open_menu_window(int index) {
        Window& w = menu_w[index - 1];
        int sx = w.sx, sy = w.sy, ex = w.ex, ey = menu_window_bottom(index);
        int wsx = sx - (w.frame ? 8 : 0), wsy = sy - (w.frame ? 8 : 0);
        int wex = ex + (w.frame ? 8 : 0), wey = ey + (w.frame ? 8 : 0);
        int ww = wex - wsx + 1, wh = wey - wsy + 1;
        if (w.save) { w.screen = save_rect(wsx, wsy, ww, wh); w.sw = ww; w.sh = wh; }
        draw_window(wsx, wsy, wex, wey, w.frame, (uint8_t)menu_style.frame_color, (uint8_t)menu_style.back_color);
        draw_menu_lines(index);
        box_line(0, sx, sy, ex, sy + menu_style.font_size + 3, (uint8_t)menu_style.frame_color);
    }
    void redraw_menu_window(int index, int selected) {
        Window& w = menu_w[index - 1];
        int sx = w.sx, sy = w.sy, ex = w.ex, ey = menu_window_bottom(index);
        box_fill(0, sx, sy, ex, ey, (uint8_t)menu_style.back_color);
        draw_menu_lines(index);
        if (selected >= 0)
            box_line(0, sx, sy + (menu_style.font_size + 4) * selected, ex, sy + (menu_style.font_size + 4) * (selected + 1) - 1, (uint8_t)menu_style.frame_color);
    }
    void close_menu_window(int index) {
        Window& w = menu_w[index - 1];
        if (w.save && !w.screen.empty()) restore_rect(w.sx - (w.frame ? 8 : 0), w.sy - (w.frame ? 8 : 0), w.sw, w.sh, w.screen);
    }
    int menu_select() {
        int num = (int)menu_lines.size();
        if (num <= 0) return -1;
        open_menu_window(menu_window);
        sel_count++;
        menus_shown++;
        if (menus_shown <= 60) logf("[s3] menu shown items=%d at %d:%04x (auto=%d)\n", num, page, cmd_addr, auto_on() ? 1 : 0);
        if (auto_on()) {
            s3sleep(2);
            close_menu_window(menu_window);
            if (clear_text) clear_text_window(text_window, true);
            logf("[s3] menu auto select -> 0 (%d items)\n", num);
            return 0;
        }
        Window& w = menu_w[menu_window - 1];
        int sx = w.sx, sy = w.sy, ex = w.ex;
        int height = menu_style.font_size + 4;
        int current_index = 0;
        redraw_menu_window(menu_window, current_index);
        long long end = now() + 60000;
        while (!I->quit && now() < end) {
            int mx = mouse_x, my = mouse_y;
            int idx = (my - sy) / (height > 0 ? height : 1);
            uint8_t k = get_key();
            if (k & 0x10) {
                if (sx <= mx && mx <= ex && idx >= 0 && idx < num) current_index = idx;
                logf("[s3] menu click at (%d,%d) rect=%d,%d-%d h=%d idx=%d -> selected=%d num=%d\n", mx, my, sx, sy, ex, height, idx, current_index, num);
                wait_key_release();
                break;
            } else if (k & 0x01) { current_index = current_index ? current_index - 1 : num - 1; wait_key_release(); redraw_menu_window(menu_window, current_index); }
            else if (k & 0x02) { current_index = current_index < num - 1 ? current_index + 1 : 0; wait_key_release(); redraw_menu_window(menu_window, current_index); }
            else if (k & 0x20) { current_index = -1; wait_key_release(); break; }
            else if (sx <= mx && mx <= ex && idx >= 0 && idx < num && idx != current_index) { current_index = idx; redraw_menu_window(menu_window, current_index); }
            s3sleep(16);
        }
        close_menu_window(menu_window);
        if (clear_text) clear_text_window(text_window, true);
        return current_index;
    }

    // ---------------- CGs ----------------
    struct S3CG {
        int x = 0, y = 0, w = 0, h = 0;
        std::vector<uint8_t> pix;
        bool has_key = false;
        uint8_t key = 0;
    };
    static bool decode_vsp(const std::vector<uint8_t>& d, int palette_bank, bool getp, bool setp, int transparent, S3CG& out,
                           uint8_t pr[256], uint8_t pg[256], uint8_t pb[256], uint8_t sr[256], uint8_t sg[256], uint8_t sb[256]) {
        if (d.size() < 0x3a + 16) return false;
        int sx = d[0] | (d[1] << 8), sy = d[2] | (d[3] << 8), ex = d[4] | (d[5] << 8), ey = d[6] | (d[7] << 8);
        int width = ex - sx, height = ey - sy;
        if (width <= 0 || height <= 0 || width > 80 || height > 480) return false;
        int base = (d[9] & 0x0f) << 4;
        if (palette_bank != -1) base = (palette_bank & 0x0f) << 4;
        if (getp && transparent != 101) {
            int p = 0x0a;
            for (int i = 0; i < 16; i++) {
                uint8_t b = (d[p++] & 0xf) * 0x11, r = (d[p++] & 0xf) * 0x11, g = (d[p++] & 0xf) * 0x11;
                if (base + i < 256) { pr[base + i] = r; pg[base + i] = g; pb[base + i] = b; }
            }
        }
        if (setp) {
            for (int i = 0; i < 16 && base + i < 256; i++) { sr[base + i] = pr[base + i]; sg[base + i] = pg[base + i]; sb[base + i] = pb[base + i]; }
        }
        out.x = sx * 8; out.y = sy; out.w = width * 8; out.h = height;
        out.pix.assign((size_t)out.w * out.h, 0);
        if (transparent >= 0) { out.has_key = true; out.key = (uint8_t)(transparent | base); }
        uint8_t cg[4][2][480];
        memset(cg, 0, sizeof(cg));
        size_t p = 0x3a;
        auto rd = [&]() -> uint8_t { return p < d.size() ? d[p++] : 0; };
        uint8_t mask = 0;
        for (int x = 0; x < width; x++) {
            for (int pl = 0; pl < 4; pl++) {
                int y = 0;
                while (y < height) {
                    uint8_t d1 = rd();
                    if (d1 == 0) { int len = rd() + 1; for (int i = 0; i < len && y < height; i++, y++) cg[pl][0][y] = cg[pl][1][y]; }
                    else if (d1 == 1) { int len = rd() + 1; uint8_t d2 = rd(); for (int i = 0; i < len && y < height; i++) cg[pl][0][y++] = d2; }
                    else if (d1 == 2) { int len = rd() + 1; uint8_t d2 = rd(), d3 = rd(); for (int i = 0; i < len && y + 1 < height; i++) { cg[pl][0][y++] = d2; cg[pl][0][y++] = d3; } if (y < height) y++; }
                    else if (d1 >= 3 && d1 <= 5) { int len = rd() + 1; int src = d1 - 3; for (int i = 0; i < len && y < height; i++, y++) cg[pl][0][y] = cg[src][0][y] ^ mask; mask = 0; }
                    else if (d1 == 6) mask = 0xff;
                    else if (d1 == 7) { cg[pl][0][y++] = rd(); }
                    else cg[pl][0][y++] = d1;
                }
            }
            for (int y = 0; y < height; y++) {
                uint8_t b0 = cg[0][1][y] = cg[0][0][y], b1 = cg[1][1][y] = cg[1][0][y], b2 = cg[2][1][y] = cg[2][0][y], b3 = cg[3][1][y] = cg[3][0][y];
                uint8_t* dst = out.pix.data() + (size_t)y * out.w + x * 8;
                dst[0] = ((b0 >> 7) & 1) | ((b1 >> 6) & 2) | ((b2 >> 5) & 4) | ((b3 >> 4) & 8) | base;
                dst[1] = ((b0 >> 6) & 1) | ((b1 >> 5) & 2) | ((b2 >> 4) & 4) | ((b3 >> 3) & 8) | base;
                dst[2] = ((b0 >> 5) & 1) | ((b1 >> 4) & 2) | ((b2 >> 3) & 4) | ((b3 >> 2) & 8) | base;
                dst[3] = ((b0 >> 4) & 1) | ((b1 >> 3) & 2) | ((b2 >> 2) & 4) | ((b3 >> 1) & 8) | base;
                dst[4] = ((b0 >> 3) & 1) | ((b1 >> 2) & 2) | ((b2 >> 1) & 4) | ((b3) & 8) | base;
                dst[5] = ((b0 >> 2) & 1) | ((b1 >> 1) & 2) | ((b2) & 4) | ((b3 << 1) & 8) | base;
                dst[6] = ((b0 >> 1) & 1) | ((b1) & 2) | ((b2 << 1) & 4) | ((b3 << 2) & 8) | base;
                dst[7] = ((b0) & 1) | ((b1 << 1) & 2) | ((b2 << 2) & 4) | ((b3 << 3) & 8) | base;
            }
        }
        return true;
    }
    static bool decode_pms(const std::vector<uint8_t>& d, bool getp, bool setp, int transparent, S3CG& out,
                           uint8_t pr[256], uint8_t pg[256], uint8_t pb[256], uint8_t sr[256], uint8_t sg[256], uint8_t sb[256], bool rance4x) {
        if (d.size() < 0x320 + 4) return false;
        int sx = d[0x0] | (d[0x1] << 8), sy = d[0x2] | (d[0x3] << 8), ex = d[0x4] | (d[0x5] << 8), ey = d[0x6] | (d[0x7] << 8);
        int width = ex - sx + 1, height = ey - sy + 1;
        if (width <= 0 || height <= 0 || width > 1024 || height > 1024) return false;
        uint16_t mask = (uint16_t)(d[0xa] | (d[0xb] << 8));
        if (getp) {
            int p = 0x20;
            for (int i = 0; i < 16; i++) {
                for (int j = 0; j < 16; j++) {
                    if (p + 2 >= (int)d.size()) break;
                    uint8_t r = d[p++], g = d[p++], b = d[p++];
                    int idx = i * 16 + j;
                    bool skip = rance4x ? (i < 1 || i > 14 || (mask & (1 << i))) : (mask & (1 << i));
                    if (!skip) { pr[idx] = r; pg[idx] = g; pb[idx] = b; }
                }
            }
        }
        if (setp) {
            for (int i = 0; i < 16; i++) {
                bool skip = rance4x ? (i < 1 || i > 14 || (mask & (1 << i))) : (mask & (1 << i));
                if (skip) continue;
                for (int j = 0; j < 16; j++) {
                    int idx = i * 16 + j;
                    sr[idx] = pr[idx]; sg[idx] = pg[idx]; sb[idx] = pb[idx];
                }
            }
        }
        out.x = sx; out.y = sy; out.w = width; out.h = height;
        out.pix.assign((size_t)width * height, 0);
        if (transparent >= 0) { out.has_key = true; out.key = (uint8_t)transparent; }
        std::vector<uint8_t> buf0((size_t)width), buf1((size_t)width), buf2((size_t)width);
        size_t p = 0x320;
        for (int y = 0; y < height; y++) {
            int x = 0;
            while (x < width) {
                if (p >= d.size()) break;
                uint8_t d1 = d[p++];
                if (d1 == 0xff) { int len = (p < d.size() ? d[p++] : 0) + 3; for (int i = 0; i < len && x < width; i++, x++) buf0[x] = buf1[x]; }
                else if (d1 == 0xfe) { int len = (p < d.size() ? d[p++] : 0) + 3; for (int i = 0; i < len && x < width; i++, x++) buf0[x] = buf2[x]; }
                else if (d1 == 0xfd) { int len = (p < d.size() ? d[p++] : 0) + 4; uint8_t v = p < d.size() ? d[p++] : 0; for (int i = 0; i < len && x < width; i++, x++) buf0[x] = v; }
                else if (d1 == 0xfc) { int len = (p < d.size() ? d[p++] : 0) + 3; uint8_t v1 = p < d.size() ? d[p++] : 0, v2 = p < d.size() ? d[p++] : 0;
                    for (int i = 0; i < len && x < width; i++) { buf0[x++] = v1; if (x < width) buf0[x++] = v2; } }
                else if (d1 >= 0xf8) { if (p < d.size()) buf0[x++] = d[p++]; }
                else buf0[x++] = d1;
            }
            memcpy(out.pix.data() + (size_t)y * width, buf0.data(), (size_t)width);
            if (width > 0) { buf2.swap(buf1); buf1.swap(buf0); }
        }
        return true;
    }
    void load_cg(int pg, int transparent) {
        if (transparent == 0xff) transparent = -1;  // 255 sentinel? (not used)
        std::vector<uint8_t> data = acg.load(pg);
        if (data.empty()) { cg_fail++; return; }
        cg_loads++;
        last_cg_page = pg;
        bool setp = (cg_flags & 2) != 0;
        bool ignorep = std::find(ignore_palette.begin(), ignore_palette.end(), pg) != ignore_palette.end();
        if (ignorep) setp = false;
        bool getp = (cg_flags & 4) != 0;
        S3CG cg;
        bool ok = false;
        if (data.size() > 8 && data[8] == 0) {
            ok = decode_vsp(data, palette_bank, getp, setp, transparent, cg, prog_r, prog_g, prog_b, scr_r, scr_g, scr_b);
        } else {
            ok = decode_pms(data, getp, setp, transparent, cg, prog_r, prog_g, prog_b, scr_r, scr_g, scr_b, true);
        }
        if (!ok) { cg_fail++; logf("[s3] cg decode failed page=%d\n", pg); return; }
        last_cg_w = cg.w; last_cg_h = cg.h;
        if (cg_dest_valid) { cg.x = cg_dest_x; cg.y = cg_dest_y; cg_dest_valid = false; }
        if (!(cg_flags & 1)) return;  // EXTRACT_CG
        int dest = dest_screen;
        for (int y = 0; y < cg.h; y++) {
            int dy = cg.y + y;
            if (dy < 0 || dy >= SH) continue;
            for (int x = 0; x < cg.w; x++) {
                int dx = cg.x + x;
                if (dx < 0 || dx >= SW) continue;
                uint8_t c = cg.pix[(size_t)y * cg.w + x];
                if (cg.has_key && c == cg.key) continue;
                vram[dest][dy][dx] = c;
            }
        }
    }

    // ---------------- save / load (in memory + temp dir) ----------------
    std::vector<uint8_t> make_save_blob() {
        std::vector<uint8_t> b(112, 0);
        const char* hdr = "This is save data for System3 VGEmu";
        memcpy(b.data(), hdr, strlen(hdr));
        auto putw = [&](int v) { b.push_back((uint8_t)(v & 0xff)); b.push_back((uint8_t)((v >> 8) & 0xff)); };
        putw(page + 1); putw(0); putw(0); putw(0); putw(current_music); putw(0); putw(addr); putw(0);
        for (int i = 0; i < 512; i++) putw(i < MAX_VAR ? var[i] : 0);
        // minimal display state
        putw(menu_style.font_size); putw(text_style.font_size); putw(palette_bank == -1 ? 0 : palette_bank);
        putw(text_style.font_color); putw(menu_style.font_color); putw(menu_style.frame_color); putw(menu_style.back_color);
        putw(text_style.frame_color); putw(text_style.back_color);
        for (int i = 0; i < 10; i++) { putw(menu_w[i].sx); putw(menu_w[i].sy); putw(menu_w[i].ex); putw(menu_w[i].ey); putw(menu_w[i].save ? 1 : 0); putw(menu_w[i].frame ? 1 : 0); putw(0); putw(0); }
        for (int i = 0; i < 10; i++) { putw(text_w[i].sx); putw(text_w[i].sy); putw(text_w[i].ex); putw(text_w[i].ey); putw(text_w[i].save ? 1 : 0); putw(text_w[i].frame ? 1 : 0); putw(0); putw(0); }
        for (int i = 0; i < 10; i++) { std::string s = tvar[i]; s.resize(22, '\0'); b.insert(b.end(), s.begin(), s.begin() + 22); }
        for (int i = 0; i < 30; i++) for (int j = 0; j < 10; j++) { std::string s = tvar_stack[i][j]; s.resize(22, '\0'); b.insert(b.end(), s.begin(), s.begin() + 22); }
        for (int i = 0; i < 30; i++) for (int j = 0; j < 20; j++) putw(var_stack[i][j]);
        return b;
    }
    std::string save_dir() {
        const char* tmp = getenv("TEMP");
        if (!tmp || !*tmp) tmp = getenv("TMP");
        std::string dir = std::string(tmp && *tmp ? tmp : ".") + "/VGEmu_sys3_saves/";
        // differentiate by a hash of the root path
        unsigned h = 2166136261u;
        for (char c : root) { h = (h ^ (unsigned char)tolower((unsigned char)c)) * 16777619u; }
        char hb[16];
        snprintf(hb, sizeof(hb), "%08x_", h);
        dir += hb;
        return dir;
    }
    // Last-write time of a save slot file (ASLEEP_A..Z.DAT in save_dir()). Used by Y239 (system3-sdl2
    // nact_sys3.cpp case 239: stat_save -> D01..D06), which the CN Rance 4.1/4.2 load list calls per slot
    // to decide between "无记录" (month == 0) and the saved date/time.
    bool save_mtime(int index, time_t* out) {
        if (index < 1 || index > 26) return false;
        std::string path = save_dir() + "ASLEEP_" + (char)('A' + (index - 1) % 26) + ".DAT";
#ifdef _WIN32
        int wn = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
        if (wn <= 0) return false;
        std::wstring w((size_t)wn, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &w[0], wn);
        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (!GetFileAttributesExW(w.c_str(), GetFileExInfoStandard, &fad)) return false;
        ULARGE_INTEGER ull;
        ull.LowPart = fad.ftLastWriteTime.dwLowDateTime;
        ull.HighPart = fad.ftLastWriteTime.dwHighDateTime;
        // FILETIME: 100 ns ticks since 1601-01-01 UTC -> Unix seconds since 1970-01-01
        *out = (time_t)((ull.QuadPart - 116444736000000000ULL) / 10000000ULL);
        return true;
#else
        struct stat st;
        if (stat(path.c_str(), &st) == 0) { *out = st.st_mtime; return true; }
        return false;
#endif
    }
    bool save_slot(int index) {
        std::string dir = save_dir();
        // create directory (Windows)
#ifdef _WIN32
        std::string cmd1 = "mkdir \"" + dir.substr(0, dir.size() - 9) + "\" >nul 2>nul";
        (void)cmd1;
#endif
        // write via fopen (directory must exist: createUtil using std::filesystem is unavailable in C++17? it is available)
        std::string path = dir + "ASLEEP_" + (char)('A' + (index - 1) % 26) + ".DAT";
        {
            // ensure directories exist
            for (size_t p = 0; p < path.size();) {
                size_t q = path.find_first_of("/\\", p + 1);
                if (q == std::string::npos) break;
                std::string sub = path.substr(0, q);
                if (sub.back() != ':') {
#ifdef _WIN32
                    CreateDirectoryA(sub.c_str(), nullptr);
#endif
                }
                p = q;
            }
        }
        auto blob = make_save_blob();
        FILE* fp = open_file_utf8(path, "wb");
        if (!fp) return false;
        bool ok = fwrite(blob.data(), 1, blob.size(), fp) == blob.size();
        fclose(fp);
        if (ok) logf("[s3] Q save slot=%d bytes=%d page=%d addr=0x%x -> %s\n", index, (int)blob.size(), page, (unsigned)addr, path.c_str());
        return ok;
    }
    bool load_slot(int index, bool meta_only, uint16_t* outval) {
        std::string dir = save_dir();
        std::string path = dir + "ASLEEP_" + (char)('A' + (index - 1) % 26) + ".DAT";
        std::vector<uint8_t> b;
        if (!read_file_utf8(path, b) || b.size() < 112 + 16 + 2) { if (outval) *outval = 255; return false; }
        if (meta_only) { if (outval) *outval = (uint16_t)(b[112 + 16] | (b[113 + 16] << 8)); return true; }
        size_t p = 112;
        auto getw = [&]() -> int { if (p + 1 >= b.size()) return 0; int v = b[p] | (b[p + 1] << 8); p += 2; return v; };
        int npage = getw() - 1; getw(); getw(); getw(); int nmusic = getw(); getw(); int naddr = getw(); getw();
        for (int i = 0; i < 512; i++) { int v = getw(); if (i < MAX_VAR) var[i] = (uint16_t)v; }
        // display state
        menu_style.font_size = getw(); text_style.font_size = getw(); int pb = getw(); palette_bank = pb ? pb : -1;
        text_style.font_color = getw(); menu_style.font_color = getw(); menu_style.frame_color = getw(); menu_style.back_color = getw();
        text_style.frame_color = getw(); text_style.back_color = getw();
        for (int i = 0; i < 10; i++) { int sx = getw(), sy = getw(), ex = getw(), ey = getw(); bool sv = getw() != 0, fr = getw() != 0; getw(); getw(); menu_w[i] = Window(); menu_w[i].sx = sx; menu_w[i].sy = sy; menu_w[i].ex = ex; menu_w[i].ey = ey; menu_w[i].save = sv; menu_w[i].frame = fr; }
        for (int i = 0; i < 10; i++) { int sx = getw(), sy = getw(), ex = getw(), ey = getw(); bool sv = getw() != 0, fr = getw() != 0; getw(); getw(); text_w[i] = Window(); text_w[i].sx = sx; text_w[i].sy = sy; text_w[i].ex = ex; text_w[i].ey = ey; text_w[i].save = sv; text_w[i].frame = fr; }
        for (int i = 0; i < 10; i++) { std::string s; for (int k = 0; k < 22 && p < b.size(); k++) { char c = (char)b[p++]; if (c) s.push_back(c); } tvar[i] = s; }
        for (int i = 0; i < 30; i++) for (int j = 0; j < 10; j++) { std::string s; for (int k = 0; k < 22 && p < b.size(); k++) { char c = (char)b[p++]; if (c) s.push_back(c); } tvar_stack[i][j] = s; }
        for (int i = 0; i < 30; i++) for (int j = 0; j < 20; j++) var_stack[i][j] = (uint16_t)getw();
        page_jump(npage, naddr);
        play_music(nmusic);  // reference NACT::load restarts the saved BGM
        logf("[s3] L load slot=%d page=%d addr=0x%x music=%d -> %s\n", index, page, (unsigned)addr, nmusic, path.c_str());
        if (outval) *outval = 0;
        return true;
    }

    // ---------------- commands ----------------
    void cmd_calc() {
        int index = getd();
        if (index >= 0x80 && index <= 0xbf) index &= 0x3f;
        else index = ((index & 0x3f) << 8) | getd();
        uint16_t v = cali();
        if (index >= 0 && index < MAX_VAR) var[index] = v;
    }
    void message(uint8_t first) {
        std::string buf;
        if (first == '\'' || first == '"') {
            for (uint8_t c = getd(); c != first; c = getd()) {
                if (c == '\\') c = getd();
                int len = utf8_mblen(c);
                buf.push_back((char)c);
                for (int j = 1; j < len; j++) buf.push_back((char)getd());
            }
        } else {
            uint8_t c = first;
            while (c == ' ' || (c & 0x80)) {
                int len = utf8_mblen(c);
                buf.push_back((char)c);
                for (int j = 1; j < len; j++) buf.push_back((char)getd());
                c = getd();
            }
            ungetd();
        }
        draw_text(buf, text_wait_enb);
    }
    static int utf8_mblen(uint8_t c) { if (c <= 0xbf) return 1; if (c <= 0xdf) return 2; if (c <= 0xef) return 3; return 4; }
    uint16_t rnd(uint16_t range) {
        static uint32_t seed = 0x12345678u;
        seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 15;
        return (uint16_t)(((uint32_t)range * (seed & 0xffff)) >> 16) + 1;
    }
    void cmd_a() {
        if (show_push) { /* push glyph omitted */ }
        get_wheel();
        while (!I->quit) {
            if (get_key() || get_wheel() < 0) break;
            s3sleep(16);
        }
        if (!auto_on()) { s3sleep(30); wait_key_release(0x1f); }
        clear_text_window(text_window, true);
    }
    void cmd_k() {
        int cmd = getd();
        if (cmd == 6) { var[0] = get_key(); return; }
        int mx, my;
        get_cursor(&mx, &my);
        uint16_t val = 0;
        for (;;) {
            if (I->quit) return;
            if ((val = get_key()) != 0) break;
            if (cmd >= 1 && cmd <= 3) {
                int x, y; get_cursor(&x, &y);
                int dx = abs(x - mx), dy = abs(y - my);
                if (dy > dx && my - y >= mouse_sence) val = 1;
                if (dy > dx && y - my >= mouse_sence) val = 2;
                if (dx > dy && mx - x >= mouse_sence) val = 4;
                if (dx > dy && x - mx >= mouse_sence) val = 8;
                if (val) { var[0] = val; return; }
            }
            s3sleep(16);
        }
        // eat the key press so wait_key_release can work in manual mode
        if (!auto_on()) { key_state &= ~(uint8_t)val; }
        if (cmd != 0 && cmd != 4) var[0] = val;
        if (cmd != 1) { if (!auto_on()) s3sleep(60); wait_key_release(); }
        if (cmd == 0) { text_newline(); if (return_text_line(text_window)) cmd_a(); }
    }
    void cmd_m() {
        std::string s;
        int d = getd();
        if (d == '\'' || d == '"') {
            for (uint8_t c = getd(); c != d; c = getd()) {
                if (c == '\\') c = getd();
                int len = utf8_mblen(c);
                s.push_back((char)c);
                for (int j = 1; j < len; j++) s.push_back((char)getd());
            }
        } else {
            while (d != ':') { if (d == 0) break; s.push_back((char)d); d = getd(); }
        }
        if (tvar_index >= 1 && tvar_index <= 10) tvar[tvar_index - 1] = s;
    }
    void cmd_o() {
        int cmd = cali();
        if (cmd == 0) {
            uint16_t val = cali();
            for (int i = 0; i < 16; i++) var[41 + i] = (val & (1 << i)) ? 1 : 0;
        } else {
            uint16_t val = 0;
            for (int i = 0; i < 16; i++) if (var[41 + i]) val |= (1 << i);
            int index = cali2();
            if (index < MAX_VAR) var[index] = val;
        }
    }
    void cmd_h(int length) {
        int val = cali();
        if (length >= 9) return;
        char tmp[8];
        tmp[0] = '0'; tmp[1] = '0'; tmp[2] = '0';
        for (int i = 3, ref = 10000; i < 8; i++) { tmp[i] = (char)('0' + (int)(val / ref)); val %= ref; ref /= 10; }
        for (int i = 0; i < 7; i++) { if (tmp[i] != '0') break; tmp[i] = ' '; }
        std::string out;
        if (length == 0) { for (int i = 0; i < 8; i++) if (tmp[i] != ' ') out.push_back(tmp[i]); }
        else for (int i = 8 - length; i < 8; i++) out.push_back(tmp[i]);
        draw_text(out);
    }
    void cmd_b(int cmd) {
        int index = cali(), p1 = cali(), p2 = cali(), p3 = cali(), p4 = cali(), p5 = cali();
        if (index < 1 || index > 10) return;
        switch (cmd) {
        case 1: {
            Window& w = menu_w[index - 1];
            w.sx = column ? p1 * 8 : p1 & ~7; w.sy = p2;
            w.ex = column ? p3 * 8 - 1 : (p3 & ~7) - 1; w.ey = p4;
            w.save = p5 != 0;  // reference keeps the existing frame flag, p5 sets save
            w.screen.clear(); w.window.clear();
            break;
        }
        case 2: menu_w[index - 1].frame = p1 != 0; menu_window = index; break;
        case 3: {
            Window& w = text_w[index - 1];
            w.sx = column ? p1 * 8 : p1 & ~7; w.sy = p2;
            w.ex = column ? p3 * 8 - 1 : (p3 & ~7) - 1; w.ey = p4;
            w.save = p5 != 0;
            w.screen.clear(); w.window.clear();
            break;
        }
        case 4:
            if (p5 == 0) { text_w[index - 1].frame = p1 != 0; open_text_window(index, p4 ? false : true); text_window = index; }
            else close_text_window(index, text_window == index);
            break;
        default: break;
        }
    }
    void exec_y(int cmd, int param) {
        y_used[cmd]++;
        switch (cmd) {
        case 1: clear_text_window(text_window, param == 0); break;
        case 2:
            if (param == 0) for (int i = 1; i <= 20; i++) var[i] = 0;
            else if (param == 1) for (int i = 21; i <= 40; i++) var[i] = 0;
            else if (param == 2) for (int i = 41; i <= 56; i++) var[i] = 0;
            break;
        case 3:
            if (param == 10000) wait_keydown = false;
            else if (param == 10001) wait_keydown = true;
            else {
                long long end = now() + (long long)param * 1000 / 60;
                if (auto_on()) { var[0] = get_key(); break; }
                for (;;) {
                    if (I->quit) return;
                    var[0] = get_key();
                    if (var[0] && wait_keydown) break;
                    if (end <= now()) break;
                    s3sleep(16);
                }
            }
            break;
        case 4: var[0] = param == 0 ? 0 : rnd((uint16_t)param); break;
        case 5: case 6: break;  // reserved / no-op in system3-sdl2
        case 7: draw_box(param); break;
        case 8: tvar_index = param; break;
        case 10: ignore_palette.push_back(param); break;
        case 15: break;
        case 13: text_wait_time = (param == 0 || param == 1) ? 0 : (param - 1) * 1000 / 60; break;
        case 14: var[0] = (param == 2) ? (cd_available() ? 1 : 0) : 1; break;  // audio device check
        case 16: stop_music(); break;
        case 17: var[0] = (param == 0 && check_music()) ? 1 : 0; break;
        case 18: var[1] = 0; var[2] = 0; break;  // get_mark: mark=0, loop=0
        case 19: next_loop = param; break;
        case 21: case 22: case 23: case 24: break;
        case 25: menu_style.font_size = param == 1 ? 16 : param == 2 ? 24 : param == 3 ? 32 : param == 4 ? 48 : param == 5 ? 64 : 16; break;
        case 26: text_style.font_size = param == 1 ? 16 : param == 2 ? 24 : param == 3 ? 32 : param == 4 ? 48 : param == 5 ? 64 : 16; break;
        case 27: tvar_maxlen = param; text_dialog(); break;
        case 28: text_style.line_space = param == 0 ? 2 : 0; break;
        case 30: src_screen = param ? 1 : 0; break;
        case 31: dest_screen = param ? 1 : 0; break;
        case 32: var[0] = (uint16_t)(param <= 480 ? param : 480); break;
        case 33: break;
        case 40: case 42: fade_in(param * 16 * 1000 / 60); break;
        case 41: case 43: fade_out(param * 16 * 1000 / 60, cmd == 43); break;
        case 45: cg_flags = param ? (cg_flags | 2) : (cg_flags & ~2); break;
        case 46: cg_flags = param & 7; break;
        case 60: scroll = param - 400; break;
        case 61: {
            int screen = var[3] ? 1 : 0;
            int x = var[1], y = var[2];
            if (x < 0 || x >= SW || y < 0 || y >= SH) break;
            if (param) vram[screen][y][x] = (uint8_t)var[0];
            else var[0] = vram[screen][y][x];
            break;
        }
        case 70:
            if (param == 2) {
                int x, y; get_cursor(&x, &y);
                var[57] = (uint16_t)(x < 0 ? x : x > 639 ? 639 : x);
                var[58] = (uint16_t)(y < 0 ? 0 : y > 479 ? 479 : y);
                if (auto_on()) { var[0] = get_key(); if (var[0]) wait_key_release(); }
                else if ((var[0] = get_key())) wait_key_release();
            } else if (param == 3) set_cursor(var[57], var[58]);
            break;
        case 71: mouse_sence = param; break;
        case 72: load_cursor(param); break;
        case 73: select_cursor(param); break;
        case 80: var[0] = (uint16_t)(param == 0 ? label_stack_size() : page_stack_size()); break;
        case 81: if (param == 0) label_stack_pop(); else page_stack_pop(); break;
        case 82: if (param == 0) label_stack_clear(); else page_stack_clear(); break;
        case 100: var[0] = (uint16_t)param; break;
        case 101: pcm_index = param; break;
        case 102: if (pcm_index >= 0 && pcm_index < 256) pcm[pcm_index] = param; break;
        case 103: {
            int pg = (pcm_index >= 0 && pcm_index < 256) ? pcm[pcm_index] : 0;
            play_pcm(pg, param);
            break;
        }
        case 104: stop_pcm(); break;
        case 105: var[0] = check_pcm() ? 1 : 0; break;
        case 106: break;  // unrelated reserved PCM command (Otome Senki)
        case 221: case 222: case 223: case 224: case 225: case 226: case 227: case 228: case 229: {
            int idx = param - 1;
            if (idx >= 0 && idx < MAX_STRVAR) {
                draw_text(tvar[idx]);
                int padlen = cmd - 220 - s3_mbslen(tvar[idx]);
                for (int i = 0; i < padlen; i++) draw_text(" ");
            }
            break;
        }
        case 230: clear_text = param != 0; break;
        case 231: var[1] = 640; var[2] = param == 1 ? (uint16_t)screen_h : 480; var[3] = 256; break;
        case 232: screen_h = param ? 480 : 400; break;
        case 233: break;
        case 234: menu_fix = param != 0; break;
        case 235: break;
        case 236: var[0] = 1024; break;
        case 237: break;
        case 238: {
            time_t t = time(nullptr);
            struct tm* lt = localtime(&t);
            if (lt) { var[1] = lt->tm_year + 1900; var[2] = lt->tm_mon + 1; var[3] = lt->tm_mday; var[4] = lt->tm_hour; var[5] = lt->tm_min; var[6] = lt->tm_sec; var[7] = lt->tm_wday + 1; }
            break;
        }
        case 239: {
            // Query the save file's mtime for slot `param` (1..26) into D01..D06 (var[1..6]).
            // Missing/invalid slot -> all zero (the game's load list prints "无记录" when month var[2] == 0).
            time_t mt = 0;
            struct tm* lt = nullptr;
            if (param >= 1 && param <= 26 && save_mtime(param, &mt)) {
                static std::mutex mt_mu;
                static struct tm mt_buf;
                std::lock_guard<std::mutex> lk(mt_mu);
#ifdef _WIN32
                if (localtime_s(&mt_buf, &mt) == 0) lt = &mt_buf;
#else
                lt = localtime_r(&mt, &mt_buf);
#endif
            }
            if (lt) {
                var[1] = (uint16_t)(lt->tm_year + 1900); var[2] = (uint16_t)(lt->tm_mon + 1);
                var[3] = (uint16_t)lt->tm_mday; var[4] = (uint16_t)lt->tm_hour;
                var[5] = (uint16_t)lt->tm_min; var[6] = (uint16_t)lt->tm_sec;
            } else {
                var[1] = var[2] = var[3] = var[4] = var[5] = var[6] = 0;
            }
            break;
        }
        case 240: draw_hankaku = param == 1; break;
        case 241: break;
        case 250: var[0] = 1; break;
        case 251: column = param ? false : true; break;
        case 252: var[0] = 8; break;
        case 253: show_push = param == 0; break;
        case 254: var[0] = 0; break;
        case 255: if (param == 1) I->quit = true; break;
        default:
            unknown++;
            if (unknown < 40) logf("[s3] Y %d,%d unimplemented at %d:%04x\n", cmd, param, page, cmd_addr);
            break;
        }
    }
    static int s3_mbslen(const std::string& s) {
        int n = 0;
        for (size_t i = 0; i < s.size();) { int l = utf8_mblen((uint8_t)s[i]); if (l < 1) l = 1; i += l; n++; }
        return n;
    }
    void cmd_v() {
        int cmd = cali(), index = cali();
        if (index < 1 || index > 30) return;
        if (cmd == 0) {
            for (int i = 0; i < 20; i++) var[21 + i] = var_stack[index - 1][i];
            for (int i = 0; i < 10; i++) tvar[i] = tvar_stack[index - 1][i];
        } else {
            for (int i = 0; i < 20; i++) var_stack[index - 1][i] = var[21 + i];
            for (int i = 0; i < 10; i++) tvar_stack[index - 1][i] = tvar[i];
        }
    }
    static std::string cap_get(const std::vector<std::string>& v, int i) {
        if (i >= 0 && i < (int)v.size() && !v[i].empty()) return v[i];
        return "?" + std::to_string(i);
    }
    std::string back_label() const {
        // Config::STRING default: "戻る" / "Back" (the CN data may override via system3.ini [string] back=...)
        if (!caption_verb.empty() && caption_verb[0].empty()) return caption_verb[0];
        return "返回";
    }
    // Verb menu: the set of verbs used by the [ / : definitions since the last menu, selected via menu_select().
    void cmd_open_verb() {
        verb_obj = false;
        verb_menus++;
        bool chk[128] = {};
        for (const MenuItem& item : menu_items) if (item.verb < 128) chk[item.verb] = true;
        int id[32], index = 0;
        clear_menu_lines();
        for (int i = 0; i < 128 && index < 32; i++) {
            if (chk[i]) {
                add_menu_line(cap_get(caption_verb, i));
                id[index++] = i;
            }
        }
        logf("[s3] verb menu open items=%d at %d:%04x\n", index, page, cmd_addr);
        int selection = menu_select();
        if (I->quit) return;
        if (selection == -1 || selection >= index) jump_to(default_addr());
        else cmd_open_obj(id[selection]);
        menu_items.clear();
    }
    // Object menu for the chosen verb; obj 0 means "immediate jump"; a trailing back entry returns to default.
    void cmd_open_obj(int verb) {
        verb_obj = false;
        obj_menus++;
        bool chk[256] = {};
        int addr[256];
        memset(addr, 0, sizeof(addr));
        for (const MenuItem& item : menu_items) {
            if (item.verb == verb) {
                chk[item.obj] = true;
                addr[item.obj] = item.addr;
            }
        }
        if (chk[0]) { jump_to(addr[0]); return; }
        chk[0] = false;
        int32_t def = default_addr();
        addr[0] = def;
        int id[32], index = 0;
        clear_menu_lines();
        for (int i = 1; i < 256 && index < 31; i++) {
            if (chk[i]) {
                add_menu_line(cap_get(caption_obj, i));
                id[index++] = i;
            }
        }
        add_menu_line(back_label());
        id[index++] = 0;
        logf("[s3] obj menu open verb=%d items=%d at %d:%04x\n", verb, index, page, cmd_addr);
        int selection = menu_select();
        if (I->quit) return;
        if (selection == -1 || selection >= index) jump_to(default_addr());
        else jump_to(addr[id[selection]]);
    }

    void execute() {
        if (!cur) { I->quit = true; return; }
        uint8_t cmd = fetch_command();
        if (verb_obj && cmd != '[' && cmd != ':') { ungetd(); cmd_open_verb(); return; }
        cmd_used[(int)cmd]++;
        switch (cmd) {
        case '!': cmd_calc(); break;
        case '{': {
            int cond = cali();
            int t_addr = addr + 2;
            int f_addr = getw();
            jump_to(cond ? t_addr : f_addr);
            break;
        }
        case '}': break;
        case '@': jump_to(getw()); break;
        case '\\': label_call(getw()); break;
        case '&': { int p = cali(); page_jump(p, 2); break; }
        case '%': { int p = cali(); page_call(p); break; }
        case '$': {
            if (defining_menu) { menu_lines.push_back(pending_menu); pending_menu.clear(); defining_menu = false; }
            else {
                if (menu_items.empty()) clear_menu_lines();
                menu_items.push_back(MenuItem{(uint16_t)getw(), 0, 0});
                pending_menu.clear();
                defining_menu = true;
            }
            break;
        }
        case '[': {
            int verb = getd(), obj = getd(), ad = getw();
            menu_items.push_back(MenuItem{(uint16_t)ad, (uint8_t)verb, (uint8_t)obj});
            verb_obj = true;
            break;
        }
        case ':': {
            int cond = cali(), verb = getd(), obj = getd(), ad = getw();
            if (cond) menu_items.push_back(MenuItem{(uint16_t)ad, (uint8_t)verb, (uint8_t)obj});
            verb_obj = true;
            break;
        }
        case ']': {
            if (menu_items.empty()) { jump_to(default_addr()); break; }
            int sel = menu_select();
            if (I->quit) break;
            if (sel >= 0 && sel < (int)menu_items.size()) jump_to(menu_items[sel].addr);
            menu_items.clear();
            break;
        }
        case 'A': cmd_a(); break;
        case 'B': cmd_b(getd()); break;
        case 'D': unknown++; break;
        case 'E': {
            int index = cali(); int color = cali(); int sx = cali(), sy = cali(), ex = cali(), ey = cali();
            if (column) { sx = sx * 8; ex = ex * 8 - 1; }
            if (index >= 1 && index <= 20) box[index - 1] = Box{(uint8_t)color, sx, sy, ex, ey};
            break;
        }
        case 'F': jump_to(2); break;
        case 'G': { int pg = cali(); load_cg(pg, -1); break; }
        case 'H': { int len = getd(); cmd_h(len); break; }
        case 'I': {
            int sx = cali(), sy = cali(), ex = cali(), ey = cali(), dx = cali(), dy = cali();
            sx = column ? sx * 8 : sx & ~7;
            ex = column ? ex * 8 - 1 : (ex & ~7) - 1;
            dx = column ? dx * 8 : dx & ~7;
            copy_screen(src_screen, dest_screen, sx, sy, ex, ey, dx, dy);
            break;
        }
        case 'J': { int x = cali(), y = cali(); cg_dest_x = column ? x * 8 : x & ~7; cg_dest_y = y; cg_dest_valid = true; break; }
        case 'K': cmd_k(); break;
        case 'L': {
            int index = cali();
            if (index == 0) {
                std::vector<uint8_t> raw;
                if (read_file_utf8(root + "/ASLEEP.DAT", raw)) {
                    size_t p = 0;
                    for (int i = 21; i <= 40 && p + 1 < raw.size(); i++) { var[i] = (uint16_t)(raw[p] | (raw[p + 1] << 8)); p += 2; }
                    for (int i = 0; i < 10 && p + 22 <= raw.size(); i++) { std::string s((const char*)raw.data() + p, 22); size_t z = s.find('\0'); if (z != std::string::npos) s.resize(z); tvar[i] = s; p += 22; }
                }
            } else if (index >= 1 && index <= 26) {
                uint16_t r = 1; if (load_slot(index, false, &r)) var[0] = 0;
            } else if (index >= 101 && index <= 126) {
                uint16_t r = 255; load_slot(index - 100, true, &r); var[0] = r;
            }
            break;
        }
        case 'M': cmd_m(); break;
        case 'N': { getd(); cali(); cali(); break; }
        case 'O': cmd_o(); break;
        case 'P': { int idx = cali(), r = cali(), g = cali(), b = cali(); set_palette(idx, r, g, b); break; }
        case 'Q': {
            int index = cali();
            if (index == 0) {
                std::vector<uint8_t> raw;
                for (int i = 21; i <= 40; i++) { raw.push_back(var[i] & 0xff); raw.push_back(var[i] >> 8); }
                for (int i = 0; i < 10; i++) { std::string s = tvar[i]; s.resize(22, '\0'); raw.insert(raw.end(), s.begin(), s.begin() + 22); }
                std::string path = save_dir() + "ASLEEP.DAT";
                for (size_t q = path.find_first_of("/\\", 1); q != std::string::npos; q = path.find_first_of("/\\", q + 1)) {
                    std::string sub = path.substr(0, q);
                    if (!sub.empty() && sub.back() != ':') {
#ifdef _WIN32
                        CreateDirectoryA(sub.c_str(), nullptr);
#endif
                    }
                }
                FILE* fp = open_file_utf8(path, "wb");
                if (fp) { fwrite(raw.data(), 1, raw.size(), fp); fclose(fp); }
            } else if (index >= 1 && index <= 26) {
                save_slot(index);
                var[0] = 1;
            }
            break;
        }
        case 'R': { text_newline(); if (return_text_line(text_window)) cmd_a(); break; }
        case 'S': { int pg = getd(); s_used[pg]++; play_music(pg); break; }
        case 'T': { int x = cali(), y = cali(); text_pos_x = column ? x * 8 : x & ~7; text_pos_y = y; break; }
        case 'U': { int pg = cali(), transparent = cali(); if (transparent == 28) transparent = 12; load_cg(pg, transparent); break; }
        case 'V': cmd_v(); break;
        case 'W': { int x = cali(), y = cali(), color = cali(); paint(x, y, (uint8_t)color); break; }
        case 'X': { int idx = getd(); if (idx >= 1 && idx <= 10) draw_text(tvar[idx - 1]); break; }
        case 'Y': { int ycmd = cali(), param = cali(); exec_y(ycmd, param); break; }
        case 'Z': {
            int zcmd = cali(), param = cali();
            z_used[zcmd]++;
            if (zcmd == 0) palette_bank = param & 0xff;
            else if (zcmd == 1) text_style.font_color = param & 0xff;
            else if (zcmd == 2) menu_style.font_color = param & 0xff;
            else if (zcmd == 3) menu_style.frame_color = param & 0xff;
            else if (zcmd == 4) menu_style.back_color = param & 0xff;
            else if (zcmd == 5) text_style.frame_color = param & 0xff;
            else if (zcmd == 6) text_style.back_color = param & 0xff;
            else if (zcmd >= 101 && zcmd <= 199) {
                cd_track[zcmd - 100] = param;
                logf("[s3] Z %d,%d -> cd_track[%d]=%d\n", zcmd, param, zcmd - 100, param);
            }
            break;
        }
        default:
            if (cmd == ' ' || (cmd & 0x80)) message(cmd);
            else if (cmd == 0 || cmd == '\'') { if (cmd == '\'') message(cmd); }
            else { unknown++; if (unknown < 60) logf("[s3] unknown command %02x at %d:%04x\n", cmd, page, cmd_addr); }
            break;
        }
    }

    void vm_main() {
        logf("[s3] VM start page=%d addr=%x\n", page, addr);
        int sleep_cnt = 0;
        while (!I->quit) {
            if (pause_req) {
                pause_ack = true;
                while (pause_req && !I->quit) I->sleep_ms(2);
                pause_ack = false;
            }
            execute();
            cmds++;
            if (!((sleep_cnt = (sleep_cnt + 1) & 0x1ff))) {
                if (auto_on()) I->sleep_ms(1);
                else I->sleep_ms(10);
            }
            if (cmds > 600000000LL) { logf("[s3] command budget exhausted\n"); break; }
        }
    }

    bool capture(std::vector<uint8_t>& rgba, int* w, int* h, int* out_w, int* out_h) {
        int vw = screen_w, vh = screen_h;
        rgba.assign((size_t)vw * vh * 4, 0);
        const int fl = fade_level;
        const int fc = fade_color;
        for (int y = 0; y < vh && y < SH; y++) {
            uint8_t* dst = rgba.data() + (size_t)y * vw * 4;
            for (int x = 0; x < vw && x < SW; x++) {
                uint8_t c = vram[0][y][x];
                int r = scr_r[c], g = scr_g[c], b = scr_b[c];
                if (fl > 0) {
                    int inv = 255 - fl;
                    r = (r * inv + fc * fl) / 255;
                    g = (g * inv + fc * fl) / 255;
                    b = (b * inv + fc * fl) / 255;
                }
                dst[x * 4 + 0] = (uint8_t)r;
                dst[x * 4 + 1] = (uint8_t)g;
                dst[x * 4 + 2] = (uint8_t)b;
                dst[x * 4 + 3] = 255;
            }
        }
        if (fl > 0) fade_frames++;
        // Software cursor overlay (Y72 loaded patterns, Y73 selected index; hotspot (2,2) as in the reference)
        if (cursor_index >= 1 && cursor_index <= 10 && cursor_valid[cursor_index - 1]) {
            const int idx = cursor_index - 1;
            for (int y = 0; y < 32; y++) {
                int py = mouse_y - 2 + y;
                if (py < 0 || py >= vh) continue;
                for (int x = 0; x < 32; x++) {
                    int px = mouse_x - 2 + x;
                    if (px < 0 || px >= vw) continue;
                    uint8_t pat = cursor_pat[idx][y + 1][x + 1];
                    if (!pat) continue;
                    uint8_t* d = rgba.data() + ((size_t)py * vw + px) * 4;
                    if (pat == 1) { d[0] = d[1] = d[2] = 255; } else if (pat == 2) { d[0] = d[1] = d[2] = 0; }
                }
            }
            cursor_drawn++;
        }
        if (w) *w = vw;
        if (h) *h = vh;
        (void)out_w; (void)out_h;
        return true;
    }
};

}  // namespace vgemu
