// VGEmu core — SACT (System 3.9 sprite/CG/message DLL, used by Rance5D etc.)
// Reimplemented in C++ from the API documented by the xsystem35 project
// (modules/SACT) — subset sufficient for Rance5D: sprites, CGs, text sprites,
// messages, menus, key waits, timers, string stack.
#pragma once

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "vgemu/sys35.h"
#include "vgemu/sys35_impl.h"

namespace vgemu {

struct SactCG {
    int w = 0, h = 0;
    bool alpha = false;  // true: ARGB (per-pixel alpha used when drawing); false: XRGB opaque
    std::vector<uint32_t> px;  // 0xAARRGGBB
};

struct SactCGEntry {
    int type = 0;  // 1 linked, 2 set, 3 reverse, 4 stretch
    int no = 0;
    std::shared_ptr<SactCG> cg;
};

struct SactSprite {
    enum { NONE = -1, NORMAL = 0, SWITCH = 1, GETA = 2, GETB = 3, PUT = 4, ANIME = 5, SWPUT = 6, MSG = 100, WP = 101 };
    int type = NONE, no = 0;
    std::shared_ptr<SactCGEntry> cg1, cg2, cg3, cur;
    int cg1no = 0, cg2no = 0, cg3no = 0;
    bool show = false, focused = false, pressed = false;
    int blendrate = 255;
    int freezed_state = 0;
    int locx = 0, locy = 0, curx = 0, cury = 0;
    int width = 0, height = 0;
    // move
    int move_tox = 0, move_toy = 0, move_time = 0, move_speed = 0, move_start = 0, move_end = 0;
    bool moving = false;
    // anime
    int anime_interval = 500, anime_start = 0, anime_npat = 0;
    unsigned anime_tick = 0;
    // message sprite canvas
    int dspx = 0, dspy = 0;
    std::vector<uint32_t> canvas;
    // numeral
    int num_cg[10] = {0};
    int num_x = 0, num_y = 0, num_span = 0;
    // sound
    int snd1 = 0, snd2 = 0, snd3 = 0;
    std::vector<int> expsp;
    // drag
    bool dragging = false;
    int dragstartx = 0, dragstarty = 0;
};

struct SactEvent {
    enum Type { KEYDOWN, KEYUP, MOTION, PRESS, RELEASE } type;
    int code = 0, x = 0, y = 0;
};

inline std::shared_ptr<SactCG> sact_convert_cg(const Sys35Cg& c) {
    auto r = std::make_shared<SactCG>();
    r->w = c.w;
    r->h = c.h;
    r->alpha = c.has_alpha();
    r->px.assign((size_t)c.w * c.h, 0xFF000000u);
    size_t n = (size_t)c.w * c.h;
    if (c.kind == Sys35Cg::RGB24 && c.pic.size() >= n * 3) {
        for (size_t i = 0; i < n; i++) {
            uint32_t rgb = ((uint32_t)c.pic[i * 3] << 16) | ((uint32_t)c.pic[i * 3 + 1] << 8) | (uint32_t)c.pic[i * 3 + 2];
            uint32_t a = r->alpha ? ((uint32_t)c.alpha[i] << 24) : 0xFF000000u;
            r->px[i] = a | rgb;
        }
    } else if (c.kind == Sys35Cg::Indexed && c.pic.size() >= n) {
        for (size_t i = 0; i < n; i++) {
            uint32_t rgb = c.pal.size() > c.pic[i] ? (c.pal[c.pic[i]] & 0xFFFFFFu) : 0;
            uint32_t a = r->alpha ? ((uint32_t)c.alpha[i] << 24) : 0xFF000000u;
            r->px[i] = a | rgb;
        }
    } else if (c.kind == Sys35Cg::RGB565 && c.pic.size() >= n * 2) {
        for (size_t i = 0; i < n; i++) {
            uint32_t v = (uint32_t)c.pic[i * 2] | ((uint32_t)c.pic[i * 2 + 1] << 8);
            uint32_t r8 = ((v >> 11) & 31) * 255 / 31;
            uint32_t g8 = ((v >> 5) & 63) * 255 / 63;
            uint32_t b8 = (v & 31) * 255 / 31;
            uint32_t rgb = (r8 << 16) | (g8 << 8) | b8;
            uint32_t a = r->alpha ? ((uint32_t)c.alpha[i] << 24) : 0xFF000000u;
            r->px[i] = a | rgb;
        }
    }
    return r;
}

struct SactState {
    Sys35Engine::Impl* I = nullptr;
    int version = 110;
    bool active = false;
    int origin_x = 0, origin_y = 0;

    std::shared_ptr<SactCGEntry> cgstore[65536];

    std::unordered_map<int, std::shared_ptr<SactSprite>> sprites;
    int max_sprite_no = -1;

    // screen (0xAARRGGBB, opaque) guarded by I->gfx_mu
    int sw = 640, sh = 480;
    std::vector<uint32_t> screen;

    // message buffer
    std::string msgbuf;
    std::vector<std::pair<std::string, std::string>> strreplace;
    std::vector<std::string> strstack;
    uint32_t timer_base[128] = {0};

    // menu / selection
    std::vector<std::string> sel_elem;  // indices 1..20
    int sel_spno = 0, sel_font_size = 16, sel_font_type = 0, sel_frame_dot = 0, sel_linespace = 0;
    int sel_movecursor = 0, sel_align = 0;
    bool menu_active = false;
    int sel_hover = 0;
    int sel_result = -1;

    // wait state
    int wait_type = 0;  // 0 none, 1 simple, 2 message, 3 sprite, 4 select
    int wait_key = -1;
    int sp_result_sw = 0, sp_result_get = 0, sp_result_put = 0;
    std::shared_ptr<SactSprite> draggedsp;
    bool dropped = false;
    int numsoundob = 0;
    int cur_mouse_x = 0, cur_mouse_y = 0;
    std::mutex ev_mu;
    std::deque<SactEvent> events;
    std::vector<int> movelist;
    int movestarttime = 0;

    // xmenu
    struct XItem { int id = 0; std::string text; };
    std::unordered_map<int, XItem> xmenu;
    std::string xmenu_title;

    // stats
    long long draws = 0, msgs = 0, selections = 0, wait_loops = 0;
    int auto_wait_ticks = 0;

    SactState() { sel_elem.assign(20, std::string()); }

    long long now() const { return I ? I->now_ms() : 0; }

    // ---------------- SACT sound / music (WAV from *WA.ALD, BGM from *BA.ALD) ----------------
    std::unordered_map<int, std::shared_ptr<const S35Sound>> wave_cache;  // DR_WAVE entry (1-based) -> decoded PCM
    std::unordered_map<int, int> bgi_len;                                 // BGI table: music no -> length in 1/100 s
    long long wave_decodes = 0, wave_fails = 0, music_plays = 0;
    int wave_plays_logged = 0;

    std::shared_ptr<const S35Sound> wave_get(int no) {
        if (no <= 0 || !I) return nullptr;
        auto it = wave_cache.find(no);
        if (it != wave_cache.end()) return it->second;
        int idx = no - 1;
        if (!I->ald_open[s35::DR_WAVE] || !I->ald[s35::DR_WAVE].exists(idx)) return nullptr;
        uint32_t sz = 0;
        const uint8_t* p = I->ald[s35::DR_WAVE].data(idx, &sz);
        if (!p || sz < 12) { wave_fails++; return nullptr; }
        auto snd = std::make_shared<S35Sound>();
        std::string err;
        if (!s35_decode_audio(p, sz, *snd, &err)) {
            wave_fails++; wave_cache[no] = nullptr;
            if (I->audio) I->audio->note_decode(false, "wave " + std::to_string(no) + ": " + err);
            I->logf("[sys35] SACT wave decode failed no=%d: %s\n", no, err.c_str());
            return nullptr;
        }
        wave_decodes++;
        if (I->audio) I->audio->note_decode(true);
        wave_cache[no] = snd;
        return snd;
    }
    void snd_play_no(int no) {
        if (!I || !I->audio || no <= 0) return;
        auto s = wave_get(no);
        if (s) I->audio->se_play(no, s, 1, 0, 100);
        if (wave_plays_logged < 80) {
            wave_plays_logged++;
            I->logf("[sys35] SACT SoundPlay no=%d %s (%d ms, %d Hz %dch)\n", no, s ? "ok" : "missing", s ? s->ms() : 0,
                    s ? s->rate : 0, s ? s->channels : 0);
        }
    }

    void load_bgi() {
        bgi_len.clear();
        if (!I) return;
        std::vector<DirEntry> ents;
        if (!list_dir_utf8(I->root, ents)) return;
        for (auto& e : ents) {
            if (e.is_dir) continue;
            std::string l = e.name;
            for (char& c : l) c = (char)tolower((unsigned char)c);
            if (l.size() < 4 || l.compare(l.size() - 4, 4, ".bgi") != 0) continue;
            std::vector<uint8_t> raw;
            if (!read_file_utf8(I->root + "/" + e.name, raw)) continue;
            std::string txt;
            txt.reserve(raw.size());
            for (uint8_t b : raw) { char c = (char)((b >> 4) | ((b & 15) << 4)); txt.push_back(c); }
            size_t p = 0;
            while (p < txt.size()) {
                size_t q = txt.find('\n', p);
                if (q == std::string::npos) q = txt.size();
                std::string line = txt.substr(p, q - p);
                p = q + 1;
                if (line.find("DWORD") != std::string::npos || line.find('=') != std::string::npos) continue;
                int no = 0, loopno = 0, looptop = 0, len = 0, term = 0;
                if (sscanf(line.c_str(), " %d , %d , %d , %d , %d", &no, &loopno, &looptop, &len, &term) == 5 && term == -1 && no > 0) {
                    bgi_len[no] = len / 441;
                }
            }
            I->logf("[sys35] BGI metadata %s: %d music entries\n", e.name.c_str(), (int)bgi_len.size());
        }
    }

    // ---------------- CG store ----------------
    std::shared_ptr<SactCG> load_linked(int no) {
        int idx = no - 1;
        if (idx < 0 || !I->ald_open[s35::DR_CG] || !I->ald[s35::DR_CG].exists(idx)) return nullptr;
        uint32_t sz = 0;
        const uint8_t* p = I->ald[s35::DR_CG].data(idx, &sz);
        if (!p || sz < 8) return nullptr;
        Sys35Cg c;
        if (!sys35_decode_cg(p, sz, c)) return nullptr;
        last_cg_no = no;
        I->cg_loads++;
        last_cg_w = c.w; last_cg_h = c.h;
        return sact_convert_cg(c);
    }
    int last_cg_no = 0, last_cg_w = 0, last_cg_h = 0;

    void evict_if_needed() {
        static int loaded = 0;
        if (++loaded < 200) return;
        loaded = 0;
        for (int i = 1; i < 65536; i++) {
            auto& e = cgstore[i];
            if (e && e->type == 1 && e.use_count() == 1) e.reset();
        }
    }

    std::shared_ptr<SactCGEntry> cg_get(int no) {
        if (no < 1 || no >= 65536) return nullptr;
        auto& slot = cgstore[no];
        if (slot) return slot;
        auto cg = load_linked(no);
        if (!cg) return nullptr;
        auto e = std::make_shared<SactCGEntry>();
        e->type = 1; e->no = no; e->cg = cg;
        slot = e;
        evict_if_needed();
        return e;
    }
    std::shared_ptr<SactCGEntry> cg_addref(int no) { return no ? cg_get(no) : nullptr; }
    void cg_new(int type, int no, std::shared_ptr<SactCG> cg) {
        if (no < 1 || no >= 65536) return;
        auto e = std::make_shared<SactCGEntry>();
        e->type = type; e->no = no; e->cg = std::move(cg);
        cgstore[no] = e;
    }
    void cg_free(int no) {
        if (no < 1 || no >= 65536) return;
        cgstore[no].reset();
    }
    void cg_freeall() {
        for (int i = 1; i < 65536; i++) cgstore[i].reset();
    }
    int cg_query_type(int no) {
        if (no < 1 || no >= 65536) return 0;
        if (cgstore[no]) return cgstore[no]->type;
        if (I->ald_open[s35::DR_CG] && I->ald[s35::DR_CG].exists(no - 1)) return 1;
        return 0;
    }
    std::shared_ptr<SactCGEntry> cg_ensure(int no) {
        if (no < 1 || no >= 65536) return nullptr;
        if (cgstore[no]) return cgstore[no];
        return cg_get(no);
    }

    // ---------------- sprite store ----------------
    std::shared_ptr<SactSprite> sp_get(int no) {
        auto it = sprites.find(no);
        return it == sprites.end() ? nullptr : it->second;
    }
    std::shared_ptr<SactSprite> sp_make(int no) {
        auto sp = std::make_shared<SactSprite>();
        sp->no = no;
        sprites[no] = sp;
        if (no > max_sprite_no) max_sprite_no = no;
        return sp;
    }
    void sp_init() {
        sprites.clear();
        max_sprite_no = -1;
        auto sp0 = sp_make(0);
        sp0->type = SactSprite::WP;
        sp0->show = true;
        sp0->blendrate = 255;
        sp0->height = I->world_h;
    }
    void sp_free(int no) {
        auto it = sprites.find(no);
        if (it == sprites.end()) return;
        auto sp = it->second;
        sp->cg1.reset(); sp->cg2.reset(); sp->cg3.reset(); sp->cur.reset();
        sp->expsp.clear();
        sp->canvas.clear();
        sp->show = false;
        sp->type = SactSprite::NONE;
        sp->moving = false;
        sp->focused = false;
        sp->pressed = false;
        if (draggedsp == sp) draggedsp.reset();
        movelist.erase(std::remove(movelist.begin(), movelist.end(), no), movelist.end());
    }
    void sp_free_all() {
        std::vector<int> ids;
        for (auto& kv : sprites) if (kv.first != 0) ids.push_back(kv.first);
        for (int id : ids) sp_free(id);
    }
    void sp_set_wall_paper(int no) {
        auto sp = sp_get(0);
        if (!sp) { sp = sp_make(0); sp->show = true; }
        sp->cg1.reset();
        sp->cur = no ? cg_addref(no) : nullptr;
        if (sp->cur && sp->cur->cg) {
            sp->width = sp->cur->cg->w; sp->height = sp->cur->cg->h;
        } else {
            sp->width = I->world_w; sp->height = I->world_h;
        }
        sp->type = SactSprite::WP;
        sp->show = true; sp->blendrate = 255;
        sp->curx = 0; sp->cury = 0; sp->locx = 0; sp->locy = 0;
    }
    void sp_new(int no, int cg1, int cg2, int cg3, int type) {
        if (no < 0 || no >= 21845) return;
        bool had = sp_get(no) && sp_get(no)->type != SactSprite::NONE;
        int savednumcg[10]; int savedx = 0, savedy = 0, savedspan = 0;
        if (had) {
            auto old = sp_get(no);
            memcpy(savednumcg, old->num_cg, sizeof(savednumcg));
            savedx = old->num_x; savedy = old->num_y; savedspan = old->num_span;
            sp_free(no);
        } else {
            memset(savednumcg, 0, sizeof(savednumcg));
        }
        auto sp = sp_get(no);
        if (!sp || sp->type == SactSprite::NONE) sp = sp_make(no);
        sp->type = type; sp->no = no;
        sp->cg1 = cg_addref(cg1); sp->cg2 = cg_addref(cg2); sp->cg3 = cg_addref(cg3);
        sp->cg1no = cg1; sp->cg2no = cg2; sp->cg3no = cg3;
        sp->cur = sp->cg1;
        sp->show = true; sp->blendrate = 255;
        sp->locx = 0; sp->locy = 0; sp->curx = 0; sp->cury = 0;
        sp->width = sp->cur ? sp->cur->cg->w : 0;
        sp->height = sp->cur ? sp->cur->cg->h : 0;
        sp->freezed_state = 0; sp->focused = false; sp->pressed = false; sp->moving = false;
        memcpy(sp->num_cg, savednumcg, sizeof(savednumcg));
        sp->num_x = savedx; sp->num_y = savedy; sp->num_span = savedspan;
        if (type == SactSprite::ANIME) {
            int n = 0;
            if (sp->cg1) n++;
            if (sp->cg2) n++;
            if (sp->cg3) n++;
            sp->anime_npat = n;
            sp->anime_interval = 500;
            sp->anime_start = (int)now();
            sp->anime_tick = 0;
        }
    }
    void sp_new_msg(int no, int x, int y, int w, int h) {
        if (no < 0 || no >= 21845) return;
        if (sp_get(no) && sp_get(no)->type != SactSprite::NONE) sp_free(no);
        auto sp = sp_get(no);
        if (!sp || sp->type == SactSprite::NONE) sp = sp_make(no);
        sp->type = SactSprite::MSG; sp->no = no;
        sp->show = true; sp->blendrate = 255; sp->freezed_state = 0;
        sp->locx = x - origin_x; sp->locy = y - origin_y;
        sp->curx = sp->locx; sp->cury = sp->locy;
        sp->width = w; sp->height = h;
        sp->dspx = 0; sp->dspy = 0;
        if (w < 0) w = 0;
        if (h < 0) h = 0;
        sp->canvas.assign((size_t)w * h, 0);
    }
    void sp_set_show(int no, int count, int s) {
        for (int i = no; i < no + count && i < 21844; i++) {
            auto sp = sp_get(i);
            if (sp) sp->show = (s == 1);
        }
    }
    void sp_set_blendrate(int no, int count, int rate) {
        for (int i = no; i < no + count && i < 21844; i++) {
            auto sp = sp_get(i);
            if (sp) sp->blendrate = rate;
        }
    }
    void sp_set_pos(int no, int x, int y) {
        auto sp = sp_get(no);
        if (!sp) return;
        sp->locx = x - origin_x; sp->locy = y - origin_y;
        sp->curx = sp->locx; sp->cury = sp->locy;
    }
    void sp_set_move(int no, int x, int y) {
        auto sp = sp_get(no);
        if (!sp) return;
        sp->move_tox = x - origin_x; sp->move_toy = y - origin_y;
        if (!sp->move_time && !sp->move_speed) sp->move_speed = 100;
        sp->curx = sp->locx; sp->cury = sp->locy;
        if (std::find(movelist.begin(), movelist.end(), no) == movelist.end()) movelist.push_back(no);
    }
    void sp_set_movetime(int no, int t) {
        auto sp = sp_get(no); if (!sp) return;
        sp->move_time = t * 10; sp->move_speed = 0;
    }
    void sp_set_movespeed(int no, int s) {
        auto sp = sp_get(no); if (!sp) return;
        if (s == 0) s = 1;
        sp->move_speed = s; sp->move_time = 0;
    }
    void sp_freeze(int no, int state) {
        auto sp = sp_get(no); if (!sp) return;
        sp->freezed_state = state;
        if (state == 1) sp->cur = sp->cg1;
        else if (state == 2) sp->cur = sp->cg2;
        else if (state == 3) sp->cur = sp->cg3;
    }
    void sp_thaw(int no) { auto sp = sp_get(no); if (sp) sp->freezed_state = 0; }
    void sp_set_animeinterval(int no, int t) {
        auto sp = sp_get(no); if (sp && sp->type == SactSprite::ANIME) sp->anime_interval = t * 10;
    }

    // ---- movement / animation ticking ----
    void start_moves() {
        int t = (int)now();
        movestarttime = t;
        for (int no : movelist) {
            auto sp = sp_get(no);
            if (!sp) continue;
            if (!sp->show) { sp->curx = sp->locx = sp->move_tox; sp->cury = sp->locy = sp->move_toy; continue; }
            sp->move_start = t;
            sp->moving = true;
            if (sp->move_speed > 0) {
                int dx = sp->move_tox - sp->locx, dy = sp->move_toy - sp->locy;
                int d = (int)std::sqrt((double)(dx * dx + dy * dy));
                sp->move_time = d * 100 / sp->move_speed;
            }
            if (sp->move_time <= 0) sp->move_time = 1;
            sp->move_end = t + sp->move_time;
        }
    }
    bool tick_moves(int t) {
        bool any = false;
        for (int no : movelist) {
            auto sp = sp_get(no);
            if (!sp || !sp->moving) continue;
            if (t >= sp->move_end) {
                sp->curx = sp->locx = sp->move_tox;
                sp->cury = sp->locy = sp->move_toy;
                sp->moving = false;
            } else {
                int el = t - sp->move_start;
                sp->curx = sp->locx + el * (sp->move_tox - sp->locx) / sp->move_time;
                sp->cury = sp->locy + el * (sp->move_toy - sp->locy) / sp->move_time;
                any = true;
            }
        }
        {
            std::vector<int> keep;
            for (int no : movelist) { auto sp = sp_get(no); if (sp && sp->moving) keep.push_back(no); }
            movelist.swap(keep);
        }
        return any;
    }
    bool any_moving() const {
        for (int no : movelist) {
            auto it = sprites.find(no);
            if (it != sprites.end() && it->second->moving) return true;
        }
        return false;
    }
    void tick_anime(int t) {
        for (auto& kv : sprites) {
            auto sp = kv.second;
            if (sp->type != SactSprite::ANIME || sp->anime_npat <= 0) continue;
            if (t - sp->anime_start < sp->anime_interval) continue;
            sp->anime_start = t;
            int idx = (int)(sp->anime_tick % (unsigned)sp->anime_npat);
            sp->cur = idx == 0 ? sp->cg1 : (idx == 1 ? sp->cg2 : sp->cg3);
            sp->anime_tick++;
        }
    }
    void tick() {
        int t = (int)now();
        tick_anime(t);
        tick_moves(t);
    }

    // ---------------- drawing ----------------
    static inline uint32_t blend_rgb(uint32_t dst, uint32_t src, int a) {
        if (a <= 0) return dst;
        if (a >= 255) return 0xFF000000u | (src & 0xFFFFFFu);
        int dr = (int)((dst >> 16) & 255), dg = (int)((dst >> 8) & 255), db = (int)(dst & 255);
        int sr = (int)((src >> 16) & 255), sg = (int)((src >> 8) & 255), sb = (int)(src & 255);
        int r = (dr * (255 - a) + sr * a) / 255;
        int g = (dg * (255 - a) + sg * a) / 255;
        int b = (db * (255 - a) + sb * a) / 255;
        return 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
    }

    void draw_surface(std::vector<uint32_t>& dst, int dw, int dh, const SactCG& c, int dx, int dy, int blendrate) {
        if (c.w <= 0 || c.h <= 0 || c.px.empty()) return;
        if (blendrate < 0) blendrate = 0;
        if (blendrate > 255) blendrate = 255;
        int x0 = std::max(0, dx), y0 = std::max(0, dy);
        int x1 = std::min(dw, dx + c.w), y1 = std::min(dh, dy + c.h);
        if (x1 <= x0 || y1 <= y0) return;
        bool hasA = c.alpha;
        for (int y = y0; y < y1; y++) {
            const uint32_t* srow = c.px.data() + (size_t)(y - dy) * c.w;
            uint32_t* drow = dst.data() + (size_t)y * dw;
            for (int x = x0; x < x1; x++) {
                uint32_t s = srow[x - dx];
                int a;
                if (hasA) a = (int)(((s >> 24) & 255) * blendrate / 255);
                else a = blendrate;
                if (a <= 0) continue;
                if (hasA && ((s >> 24) & 255) == 0) continue;
                uint32_t& d = drow[x];
                if (a >= 255) d = 0xFF000000u | (s & 0xFFFFFFu);
                else d = blend_rgb(d, s, a);
            }
        }
    }

    // draw UTF-8 text; if blend_onto_canvas=true, dst is a transparent ARGB canvas (alpha accumulates)
    int draw_text_vec(Sys35Engine::Impl& im, std::vector<uint32_t>& dst, int dw, int dh, int x, int y,
                      const std::string& utf8, uint8_t r, uint8_t g, uint8_t b, int size, bool blend_onto_canvas) {
        if (size <= 0) size = 16;
        int cx = x;
        uint32_t rgb = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
        for (uint32_t cp : utf8_codepoints(utf8)) {
            if (cp == '\r' || cp == '\n') continue;
            int adv = (cp < 0x80) ? std::max(1, size / 2) : size;
            if (cp == '\t') { cx += adv * 4; continue; }
            SoftGlyph gl;
            bool have = im.sact_glyph(cp, size, gl);
            if (have) {
                for (int yy = 0; yy < gl.height; yy++) {
                    int py = y + yy;
                    if (py < 0 || py >= dh) continue;
                    uint32_t* drow = dst.data() + (size_t)py * dw;
                    for (int xx = 0; xx < gl.width; xx++) {
                        int a = gl.alpha[(size_t)yy * gl.width + xx];
                        if (!a) continue;
                        int px = cx + xx;
                        if (px < 0 || px >= dw) continue;
                        if (blend_onto_canvas) {
                            uint32_t d = drow[px];
                            int da = (int)((d >> 24) & 255);
                            int sa = a;
                            int oa = da + sa - da * sa / 255;
                            if (oa <= 0) continue;
                            int cr = (int)((d >> 16) & 255) * da / 255 + (int)r * sa / 255;
                            int cg = (int)((d >> 8) & 255) * da / 255 + (int)g * sa / 255;
                            int cb = (int)(d & 255) * da / 255 + (int)b * sa / 255;
                            // un-premultiply
                            cr = cr * 255 / oa; cg = cg * 255 / oa; cb = cb * 255 / oa;
                            drow[px] = ((uint32_t)std::min(255, oa) << 24) | ((uint32_t)std::min(255, cr) << 16) |
                                       ((uint32_t)std::min(255, cg) << 8) | (uint32_t)std::min(255, cb);
                        } else {
                            drow[px] = blend_rgb(drow[px], rgb, a);
                        }
                    }
                }
            }
            cx += adv;
        }
        return cx - x;
    }

    int text_pixel_width(const std::string& utf8, int size) const {
        int w = 0;
        for (uint32_t cp : utf8_codepoints(utf8)) {
            if (cp == '\r' || cp == '\n') continue;
            w += (cp < 0x80) ? std::max(1, size / 2) : size;
        }
        return w;
    }

    void draw_menu_overlay(std::vector<uint32_t>& dst, int dw, int dh) {
        auto sp = sp_get(sel_spno);
        if (!sp) return;
        int x0 = sp->curx + sel_frame_dot;
        int y0 = sp->cury + sel_frame_dot;
        int rowH = sel_font_size + sel_linespace;
        if (rowH <= 0) rowH = sel_font_size;
        if (sel_hover >= 1 && sel_hover < (int)sel_elem.size() && !sel_elem[sel_hover].empty()) {
            int w = sp->width - 2 * sel_frame_dot;
            if (w < 0) w = 0;
            int y = y0 + (sel_hover - 1) * rowH;
            // black box
            for (int yy = std::max(0, y); yy < std::min(dh, y + rowH); yy++)
                for (int xx = std::max(0, x0); xx < std::min(dw, x0 + w); xx++)
                    dst[(size_t)yy * dw + xx] = 0xFF000000u;
            // white 1px border
            auto hline = [&](int yy) {
                if (yy < 0 || yy >= dh) return;
                for (int xx = std::max(0, x0); xx < std::min(dw, x0 + w); xx++) dst[(size_t)yy * dw + xx] = 0xFFFFFFFFu;
            };
            auto vline = [&](int xx) {
                if (xx < 0 || xx >= dw) return;
                for (int yy = std::max(0, y); yy < std::min(dh, y + rowH); yy++) dst[(size_t)yy * dw + xx] = 0xFFFFFFFFu;
            };
            hline(y);
            hline(y + rowH - 1);
            vline(x0);
            vline(x0 + w - 1);
        }
        for (int i = 1; i < (int)sel_elem.size(); i++) {
            if (sel_elem[i].empty()) continue;
            std::string u = decode_best(sel_elem[i]);
            int y = y0 + (i - 1) * rowH;
            draw_text_vec(*I, dst, dw, dh, x0, y, u, 255, 255, 255, sel_font_size, false);
        }
    }

    // redraw the whole main surface from sprites. Assumes I->gfx_mu is held by caller.
    void render_locked() {
        int w = I->world_w, h = I->world_h;
        if (w <= 0) w = 640;
        if (h <= 0) h = 480;
        if (w != sw || h != sh || screen.size() != (size_t)w * h) {
            sw = w; sh = h;
            screen.assign((size_t)w * h, 0xFF000000u);
        }
        std::fill(screen.begin(), screen.end(), 0xFF000000u);
        if (max_sprite_no >= 0) {
            std::vector<int> ids;
            ids.reserve(sprites.size());
            for (auto& kv : sprites) ids.push_back(kv.first);
            std::sort(ids.begin(), ids.end());
            for (int no : ids) {
                auto sp = sp_get(no);
                if (!sp || !sp->show) continue;
                if (sp->type == SactSprite::WP) {
                    if (sp->cur && sp->cur->cg) draw_surface(screen, w, h, *sp->cur->cg, 0, 0, 255);
                } else if (sp->type == SactSprite::MSG) {
                    if (!sp->canvas.empty() && sp->width > 0 && sp->height > 0) {
                        SactCG tmp; tmp.w = sp->width; tmp.h = sp->height; tmp.alpha = true; tmp.px = sp->canvas;
                        draw_surface(screen, w, h, tmp, sp->curx, sp->cury, sp->blendrate);
                    }
                } else if (sp->cur && sp->cur->cg) {
                    draw_surface(screen, w, h, *sp->cur->cg, sp->curx, sp->cury, sp->blendrate);
                }
            }
        }
        if (menu_active) draw_menu_overlay(screen, w, h);
    }

    void present() {
        if (!I) return;
        std::lock_guard<std::mutex> lk(I->gfx_mu);
        render_locked();
    }
    bool capture(int vx, int vy, int vw, int vh, std::vector<uint8_t>& rgba) {
        if (!I) return false;
        std::lock_guard<std::mutex> lk(I->gfx_mu);
        if (screen.size() != (size_t)sw * sh || vw <= 0 || vh <= 0) return false;
        rgba.assign((size_t)vw * vh * 4, 0);
        for (int y = 0; y < vh; y++) {
            int sy = vy + y;
            if (sy < 0 || sy >= sh) continue;
            uint8_t* d = rgba.data() + (size_t)y * vw * 4;
            const uint32_t* row = screen.data() + (size_t)sy * sw;
            for (int x = 0; x < vw; x++) {
                int sx = vx + x;
                uint32_t c = (sx >= 0 && sx < sw) ? row[sx] : 0xFF000000u;
                d[x * 4 + 0] = (uint8_t)((c >> 16) & 255);
                d[x * 4 + 1] = (uint8_t)((c >> 8) & 255);
                d[x * 4 + 2] = (uint8_t)(c & 255);
                d[x * 4 + 3] = 255;
            }
        }
        return true;
    }

    // ---------------- message text ----------------
    // Decode text bytes: supports UTF-8, CP932 and GBK (the Chinese patches mix both).
    // CP932 is permissive and decodes most GBK bytes into halfwidth katakana, so score
    // both candidates and pick the more plausible one.
    static int decode_score(const std::string& u) {
        int score = 0;
        for (uint32_t cp : utf8_codepoints(u)) {
            if (cp < 0x80) continue;
            if (cp >= 0xFF61 && cp <= 0xFF9F) score -= 3;         // halfwidth katakana (mojibake sign)
            else if (cp == 0xFFFD) score -= 4;
            else if (cp >= 0x4E00 && cp <= 0x9FFF) score += 2;   // CJK ideograph
            else if ((cp >= 0x3040 && cp <= 0x30FF)) score += 2;  // hiragana / katakana
            else if (cp >= 0xFF01 && cp <= 0xFF5E) score += 1;   // fullwidth ASCII
            else if (cp >= 0x3000 && cp <= 0x303F) score += 1;   // CJK punctuation
            else if (cp >= 0x2000 && cp <= 0x206F) score += 1;   // general punctuation
            else score -= 1;
        }
        return score;
    }
    // External text encoding (vgemu_config.json text.encoding > env VGEMU_TEXT_ENCODING): set by
    // Sys35Engine::Impl::start(). When active it takes priority over the auto heuristics and is
    // applied strictly (no replacement chars); on strict failure the normal auto path below runs.
    inline static const vgemu::VgemuConfig* s_cfg = nullptr;
    inline static long long s_cfg_decodes = 0, s_cfg_fallbacks = 0;
    static std::string decode_best(const std::string& raw) {
        if (raw.empty()) return raw;
        if (s_cfg && s_cfg->text.has_encoding) {
            std::string out, derr;
            vgemu::TextEncoding used = vgemu::TextEncoding::Unknown;
            if (vgemu::game_config_decode_text(*s_cfg, (const uint8_t*)raw.data(), raw.size(), out, &used, &derr)) {
                s_cfg_decodes++;
                return out;
            }
            s_cfg_fallbacks++;
        }
        bool all_ascii = true;
        for (unsigned char c : raw) if (c >= 0x80) { all_ascii = false; break; }
        if (all_ascii || is_valid_utf8(raw)) return raw;
        bool ok932 = false, ok936 = false;
        std::string u932 = cp932_to_utf8(raw, &ok932);
        std::string u936 = gbk_to_utf8(raw, &ok936);
        if (ok932 && !ok936) return u932;
        if (ok936 && !ok932) return u936;
        if (ok932 && ok936) {
            int s932 = decode_score(u932), s936 = decode_score(u936);
            return (s936 > s932) ? u936 : u932;
        }
        return raw;
    }
    void msgbuf_add(const std::string& s) {
        if (s.empty()) return;
        size_t cap = 257 * 10 + 4096;
        if (msgbuf.size() + s.size() > cap) msgbuf.erase(0, msgbuf.size() + s.size() - cap);
        msgbuf += s;
    }
    void msgbuf_newline(int size) {
        msgbuf.push_back('\n');
        msgbuf.push_back((char)(size & 0xff));
    }
    std::string apply_replace(const std::string& in) {
        if (strreplace.empty()) return in;
        std::string cur = in;
        for (auto& pr : strreplace) {
            if (pr.first.empty()) continue;
            std::string out;
            size_t pos = 0;
            while (pos <= cur.size()) {
                size_t f = cur.find(pr.first, pos);
                if (f == std::string::npos) { out.append(cur, pos, std::string::npos); break; }
                out.append(cur, pos, f - pos);
                out += pr.second;
                pos = f + pr.first.size();
            }
            cur.swap(out);
            if (cur.size() > 257 * 10 + 4096) cur.resize(257 * 10 + 4096);
        }
        return cur;
    }
    void msg_out(Sys35Engine::Impl& im, int spno, int size, int r, int g, int b, int font,
                 int speed, int linespace, int align) {
        (void)font; (void)speed;
        if (msgbuf.empty()) return;
        auto sp = sp_get(spno);
        if (!sp || sp->type != SactSprite::MSG) { msgbuf.clear(); return; }
        std::string raw = apply_replace(msgbuf);
        msgbuf.clear();
        std::string logtext;
        size_t i = 0;
        auto clampc = [](int v) { return (uint8_t)std::max(0, std::min(255, v)); };
        int r8 = clampc(r), g8 = clampc(g), b8 = clampc(b);
        while (i < raw.size()) {
            if (raw[i] == '\n') {
                int nl = (i + 1 < raw.size()) ? (unsigned char)raw[i + 1] : (unsigned char)size;
                sp->dspx = 0;
                sp->dspy += nl + linespace;
                i += 2;
                logtext.push_back('\n');
                continue;
            }
            size_t j = i;
            while (j < raw.size() && raw[j] != '\n') j++;
            std::string chunk = raw.substr(i, j - i);
            std::string u = decode_best(chunk);
            if (sp->dspx == 0 && align != 0) {
                int mlen = text_pixel_width(u, size);
                int adj = 0;
                if (align == 1) adj = (sp->width - mlen) / 2;
                else if (align == 2) adj = sp->width - mlen;
                sp->dspx = std::max(0, adj);
            }
            int cw = draw_text_vec(im, sp->canvas, sp->width, sp->height, sp->dspx, sp->dspy, u, r8, g8, b8, size, true);
            sp->dspx += cw;
            logtext += u;
            i = j;
        }
        im.texts++;
        im.last_text = logtext;
        msgs++;
        im.logf("[sys35] sact msg %03d:%05x %s\n", im.sl_page, im.sl_index, logtext.c_str());
    }
    void msg_clear(int spno) {
        auto sp = sp_get(spno);
        if (!sp || sp->type != SactSprite::MSG) return;
        sp->dspx = 0; sp->dspy = 0;
        std::fill(sp->canvas.begin(), sp->canvas.end(), 0u);
        msgbuf.clear();
    }

    // ---------------- events / waits ----------------
    void push_event(const SactEvent& e) {
        std::lock_guard<std::mutex> lk(ev_mu);
        events.push_back(e);
    }
    bool pop_event(SactEvent& e) {
        std::lock_guard<std::mutex> lk(ev_mu);
        if (events.empty()) return false;
        e = events.front();
        events.pop_front();
        return true;
    }

    bool sp_contains(const std::shared_ptr<SactSprite>& sp, int x, int y) const {
        if (!sp || !sp->show || !sp->cur || !sp->cur->cg) return false;
        const SactCG& c = *sp->cur->cg;
        int lx = x - sp->curx, ly = y - sp->cury;
        if (lx < 0 || ly < 0 || lx >= c.w || ly >= c.h) return false;
        if (c.alpha) {
            uint32_t px = c.px[(size_t)ly * c.w + lx];
            if (((px >> 24) & 255) == 0) return false;
        }
        return true;
    }
    bool is_interactive(const std::shared_ptr<SactSprite>& sp) const {
        if (!sp || !sp->show || sp->freezed_state != 0) return false;
        switch (sp->type) {
        case SactSprite::SWITCH: case SactSprite::GETA: case SactSprite::GETB:
        case SactSprite::PUT: case SactSprite::SWPUT: return true;
        default: return false;
        }
    }
    std::shared_ptr<SactSprite> hit_test(int x, int y) {
        std::shared_ptr<SactSprite> best;
        int bestno = -1;
        for (auto& kv : sprites) {
            auto sp = kv.second;
            if (!is_interactive(sp)) continue;
            if (sp == draggedsp) continue;
            if (kv.first > bestno && sp_contains(sp, x, y)) { best = sp; bestno = kv.first; }
        }
        return best;
    }
    bool hover_allowed(const std::shared_ptr<SactSprite>& sp) const {
        if (draggedsp) return sp->type == SactSprite::PUT || sp->type == SactSprite::SWPUT;
        return sp->type != SactSprite::PUT;
    }
    void set_expsp_show(const std::shared_ptr<SactSprite>& sw, bool show) {
        if (!sw) return;
        for (int id : sw->expsp) {
            auto e = sp_get(id);
            if (e) e->show = show;
        }
    }
    void focus_sp(const std::shared_ptr<SactSprite>& sp) {
        if (!sp || sp->focused) return;
        if (!hover_allowed(sp)) return;
        if (sp->cg2) sp->cur = sp->cg2;
        sp->focused = true;
        set_expsp_show(sp, true);
        if (sp->snd1) snd_play_no(sp->snd1);
    }
    void defocus_sp(const std::shared_ptr<SactSprite>& sp) {
        if (!sp || !sp->focused) return;
        sp->cur = sp->cg1;
        sp->focused = false;
        set_expsp_show(sp, false);
    }
    void update_hover(int mx, int my) {
        cur_mouse_x = mx; cur_mouse_y = my;
        auto hit = hit_test(mx, my);
        for (auto& kv : sprites) {
            auto sp = kv.second;
            if (sp->focused && sp != hit) defocus_sp(sp);
        }
        if (hit) focus_sp(hit);
    }
    void drag_motion(int mx, int my) {
        if (!draggedsp || !draggedsp->dragging) return;
        draggedsp->curx = draggedsp->locx + (mx - draggedsp->dragstartx);
        draggedsp->cury = draggedsp->locy + (my - draggedsp->dragstarty);
    }

    // returns true when wait should end.
    bool handle_sprite_event(const SactEvent& e) {
        if (e.type == SactEvent::MOTION) {
            if (draggedsp) { drag_motion(e.x, e.y); return false; }
            update_hover(e.x, e.y);
            return false;
        }
        if (e.type == SactEvent::PRESS) {
            update_hover(e.x, e.y);
            if (draggedsp) {
                auto sp = draggedsp;
                if (sp->dragging) drag_motion(e.x, e.y);
                auto hit = hit_test(e.x, e.y);
                if (hit && (hit->type == SactSprite::PUT || hit->type == SactSprite::SWPUT)) {
                    if (hit->cg3) hit->cur = hit->cg3;
                    hit->pressed = true;
                }
                return false;
            }
            auto hit = hit_test(e.x, e.y);
            if (!hit) { if (numsoundob) snd_play_no(numsoundob); return false; }
            if (hit->type == SactSprite::SWITCH || hit->type == SactSprite::PUT || hit->type == SactSprite::SWPUT) {
                if (hit->cg3) hit->cur = hit->cg3;
                hit->pressed = true;
            } else if (hit->type == SactSprite::GETA || hit->type == SactSprite::GETB) {
                hit->dragging = true;
                hit->dragstartx = e.x; hit->dragstarty = e.y;
                if (hit->cg3) hit->cur = hit->cg3;
                draggedsp = hit;
                dropped = false;
                set_expsp_show(hit, false);
                if (hit->snd2) snd_play_no(hit->snd2);
            }
            return false;
        }
        if (e.type == SactEvent::RELEASE) {
            // dragged sprite handles its own drop
            if (draggedsp) {
                auto sp = draggedsp;
                sp->dragging = false;
                dropped = true;
                // focus may land on a PUT/SWPUT
                auto hit = hit_test(e.x, e.y);
                if (hit && (hit->type == SactSprite::PUT || hit->type == SactSprite::SWPUT)) {
                    if (sp_result_sw == 0) {
                        sp_result_sw = hit->no;
                        wait_key = hit->no;
                        sp_result_put = hit->no;
                    }
                }
                if (wait_key != -1) {
                    sp_result_get = sp->no;
                    sp_result_put = wait_key;
                    set_expsp_show(sp, false);
                    sp->show = false;
                    sp->cur = sp->cg1;
                    int free_no = sp->no;
                    if (sp->snd3) snd_play_no(sp->snd3);
                    draggedsp.reset();
                    dropped = false;
                    // free the dragged sprite but keep its result
                    sp_free(free_no);
                    return true;
                }
                // dropped outside a PUT: GETA returns to origin, GETB stays
                if (sp->type == SactSprite::GETA) { sp->curx = sp->locx; sp->cury = sp->locy; }
                else { sp->locx = sp->curx; sp->locy = sp->cury; }
                if (sp->cg2) sp->cur = sp->focused ? sp->cg2 : sp->cg1;
                if (sp->snd3) snd_play_no(sp->snd3);
                draggedsp.reset();
                dropped = false;
                update_hover(e.x, e.y);
                return false;
            }
            auto hit = hit_test(e.x, e.y);
            if (hit && hit->pressed) {
                if (hit->type == SactSprite::SWITCH || hit->type == SactSprite::PUT || hit->type == SactSprite::SWPUT) {
                    if (hit->cg2 && hit->focused) hit->cur = hit->cg2;
                    sp_result_sw = hit->no;
                    wait_key = hit->no;
                    hit->pressed = false;
                    if (hit->snd2) snd_play_no(hit->snd2);
                    return true;
                }
            }
            for (auto& kv : sprites) kv.second->pressed = false;
            return false;
        }
        return false;
    }
    void process_events_for_sprite() {
        SactEvent e;
        while (pop_event(e)) {
            if (e.type == SactEvent::KEYDOWN || e.type == SactEvent::KEYUP) continue;
            if (e.type == SactEvent::RELEASE && wait_key != -1) break;
            handle_sprite_event(e);
        }
    }
    void process_events_simple() {
        SactEvent e;
        while (pop_event(e)) {
            if (e.type == SactEvent::RELEASE || e.type == SactEvent::KEYUP || e.type == SactEvent::KEYDOWN) {
                if (wait_key == -1) wait_key = e.type == SactEvent::KEYDOWN ? 1 : 16;
            }
        }
    }

    // ---------------- wait implementations ----------------
    int wait_simple(Sys35Engine::Impl& im) {
        wait_type = 1; wait_key = -1;
        auto_wait_ticks = 0;
        while (wait_key == -1 && !im.quit) {
            if (im.auto_click_on()) {
                im.sleep_ms(4);
                wait_key = 16;
                break;
            }
            int k = im.keywait(25, s35::KEYWAIT_CANCELABLE);
            process_events_simple();
            if (k && wait_key == -1) wait_key = 16;
            tick();
            if (k || wait_key != -1) { present(); break; }
            present();
        }
        wait_type = 0;
        return wait_key;
    }
    void wait_message(Sys35Engine::Impl& im, int mark1, int mark2) {
        (void)mark1; (void)mark2;
        wait_type = 2; wait_key = -1;
        auto_wait_ticks = 0;
        present();
        while (wait_key == -1 && !im.quit) {
            if (im.auto_click_on()) {
                im.sleep_ms(6);
                wait_key = 16;
                break;
            }
            int k = im.keywait(25, s35::KEYWAIT_CANCELABLE);
            process_events_simple();
            if (k && wait_key == -1) wait_key = 16;
            tick();
            present();
            if (k || wait_key != -1) break;
        }
        wait_type = 0;
    }
    // returns: 0=cancel/timeout marker handled via outputs
    void wait_sprite(Sys35Engine::Impl& im, uint16_t* vOK, uint16_t* vRND, uint16_t* vD01, uint16_t* vD02,
                     uint16_t* vD03, int timeout) {
        wait_type = 3; wait_key = -1;
        sp_result_sw = sp_result_get = sp_result_put = 0;
        draggedsp.reset();
        dropped = false;
        auto_wait_ticks = 0;
        // initial hover at current mouse position
        {
            int mx = 320, my = 240;
            {
                std::lock_guard<std::mutex> lk(im.in_mu);
                mx = im.mouse_x; my = im.mouse_y;
            }
            cur_mouse_x = mx; cur_mouse_y = my;
            update_hover(mx, my);
        }
        present();
        long long endtime = timeout < 0 ? (long long)4e18 : (long long)now() + (long long)timeout * 10;
        while (wait_key == -1 && !im.quit) {
            if (im.auto_click_on()) {
                im.sleep_ms(4);
                auto_wait_ticks++;
                // pick an interactive sprite (switch preferred) and click its centre
                std::shared_ptr<SactSprite> pick;
                for (auto& kv : sprites) {
                    auto sp = kv.second;
                    if (!is_interactive(sp) || !sp->cur || !sp->cur->cg) continue;
                    if (sp->type == SactSprite::GETA || sp->type == SactSprite::GETB || sp->type == SactSprite::PUT) continue;
                    if (!pick || sp->no < pick->no) pick = sp;
                }
                if (pick) {
                    int cx = pick->curx + pick->cur->cg->w / 2;
                    int cy = pick->cury + pick->cur->cg->h / 2;
                    update_hover(cx, cy);
                    SactEvent pr; pr.type = SactEvent::PRESS; pr.x = cx; pr.y = cy;
                    SactEvent rl; rl.type = SactEvent::RELEASE; rl.x = cx; rl.y = cy;
                    handle_sprite_event(pr);
                    handle_sprite_event(rl);
                    tick();
                    present();
                    if (wait_key != -1) break;
                }
                if (auto_wait_ticks > 40) { wait_key = 0; break; }  // emulate right-click cancel
                continue;
            }
            int k = im.keywait(25, s35::KEYWAIT_CANCELABLE);
            if (k & s35::SYS35KEY_ESC) { wait_key = 0; }
            process_events_for_sprite();
            tick();
            present();
            if (timeout >= 0 && (long long)now() >= endtime) break;
            if (k && wait_key == -1) {
                // keyboard activation: pick focused interactive sprite if any
                for (auto& kv : sprites) {
                    auto sp = kv.second;
                    if (sp->focused && sp->pressed) { wait_key = sp->no; sp_result_sw = sp->no; break; }
                }
                // Enter on hovered switch
                for (auto& kv : sprites) {
                    auto sp = kv.second;
                    if (wait_key != -1) break;
                    if (is_interactive(sp) && sp_contains(sp, cur_mouse_x, cur_mouse_y) &&
                        (sp->type == SactSprite::SWITCH || sp->type == SactSprite::SWPUT)) {
                        wait_key = sp->no; sp_result_sw = sp->no;
                    }
                }
            }
        }
        bool timed_out = (wait_key == -1);
        if (vOK) {
            if (wait_key == 0) *vOK = 0;
            else *vOK = 1;
        }
        if (vRND) *vRND = (uint16_t)sp_result_sw;
        if (vD01) *vD01 = (uint16_t)sp_result_get;
        if (vD02) *vD02 = (uint16_t)sp_result_put;
        if (vD03) *vD03 = timed_out ? 1 : 0;
        wait_type = 0;
    }

    int menu_select(Sys35Engine::Impl& im, int spno, int font_size, int outspc, int linespace, int movecursor, int align) {
        sel_result = -1;
        if (spno <= 0 || spno >= 21844) return 0;
        auto sp = sp_get(spno);
        if (!sp || sp->type != SactSprite::NORMAL) return 0;
        sel_spno = spno; sel_font_size = font_size; sel_frame_dot = outspc; sel_linespace = linespace;
        sel_movecursor = movecursor; sel_align = align;
        bool saveflag = sp->show;
        sp->show = true;
        sel_hover = (movecursor >= 1 && movecursor < (int)sel_elem.size() && !sel_elem[movecursor].empty()) ? movecursor : 0;
        menu_active = true;
        wait_type = 4;
        present();
        auto_wait_ticks = 0;
        auto row_of = [&](int y) -> int {
            int rowH = font_size + linespace;
            if (rowH <= 0) return 0;
            int top = sp->cury + outspc;
            int bottom = top + 19 * rowH;
            (void)bottom;
            int iy = (y - top) / rowH + 1;
            if (iy < 1 || iy >= (int)sel_elem.size()) return 0;
            if (y < top) return 0;
            if (sel_elem[iy].empty()) return 0;
            return iy;
        };
        while (sel_result == -1 && !im.quit) {
            if (im.auto_click_on()) {
                im.sleep_ms(4);
                auto_wait_ticks++;
                int pick = 0;
                if (sel_hover >= 1 && sel_hover < (int)sel_elem.size() && !sel_elem[sel_hover].empty()) pick = sel_hover;
                if (!pick) for (int i = 1; i < (int)sel_elem.size(); i++) if (!sel_elem[i].empty()) { pick = i; break; }
                if (!pick) break;
                sel_hover = pick;
                present();
                im.sleep_ms(4);
                sel_result = pick;
                break;
            }
            int k = im.keywait(25, s35::KEYWAIT_CANCELABLE);
            SactEvent e;
            while (pop_event(e)) {
                if (e.type == SactEvent::MOTION) {
                    int iy = row_of(e.y);
                    bool inx = e.x >= sp->curx + outspc && e.x < sp->curx + sp->width - outspc;
                    sel_hover = (inx && iy) ? iy : 0;
                    present();
                } else if (e.type == SactEvent::RELEASE) {
                    int iy = row_of(e.y);
                    bool inx = e.x >= sp->curx + outspc && e.x < sp->curx + sp->width - outspc;
                    if (inx && iy) { sel_result = iy; break; }
                } else if (e.type == SactEvent::KEYDOWN) {
                    int cur = sel_hover;
                    if (e.code == s35::SYS35KEY_DOWN) {
                        for (int i = cur + 1; i < (int)sel_elem.size(); i++) if (!sel_elem[i].empty()) { sel_hover = i; break; }
                        present();
                    } else if (e.code == s35::SYS35KEY_UP) {
                        for (int i = (cur > 0 ? cur - 1 : (int)sel_elem.size() - 1); i >= 1; i--) if (!sel_elem[i].empty()) { sel_hover = i; break; }
                        present();
                    } else if (e.code == s35::SYS35KEY_RET) {
                        if (sel_hover) sel_result = sel_hover;
                    } else if (e.code == s35::SYS35KEY_ESC) {
                        sel_result = 0;
                    }
                }
            }
            if (k & s35::SYS35KEY_ESC) sel_result = 0;
            tick();
            present();
        }
        if (sel_result == -1) sel_result = 0;
        selections++;
        im.logf("[sys35] sact menu select -> %d\n", sel_result);
        menu_active = false;
        sp->show = saveflag;
        wait_type = 0;
        int r = sel_result;
        sel_result = -1;
        return r;
    }

    // ---------------- menu data ----------------
    void menu_clear() {
        sel_elem.assign(20, std::string());
    }
    void menu_add(int strno, int idx) {
        if (idx >= (int)sel_elem.size() || idx <= 0) return;
        sel_elem[idx] = im_svar(strno);
    }
    std::string im_svar(int n) const {
        if (n < 0 || n >= s35::STRVAR_MAX) return std::string();
        return I->svar_c(n);
    }

    // ---------------- timers ----------------
    void timer_reset(int id, int val) {
        if (id < 0 || id >= 128) return;
        timer_base[id] = (uint32_t)now() - (uint32_t)(val * 10);
    }
    int timer_get(int id) {
        if (id < 0 || id >= 128) return 0;
        uint32_t d = (uint32_t)now() - timer_base[id];
        return (int)(d / 10);
    }
};

// ===========================================================================
// SACT function dispatch (2F60 with DLL type = SACT). Arguments are read from
// the scenario stream according to the function's signature order (value vs.
// variable reference). Returns true if the function was recognised.
// ===========================================================================
inline bool sact_call(Sys35Engine::Impl& I, int fnum, const std::string& name) {
    if (!I.sact) {
        I.sact = std::make_shared<SactState>();
        I.sact->I = &I;
    }
    SactState& raw = *I.sact;
    std::shared_ptr<SactState> hold = I.sact;
    SactState* S = &raw;
    auto cv = [&]() -> int { return I.get_cali_value(); };
    auto vr = [&]() -> uint16_t* { return I.cali_var(); };
    auto setv = [](uint16_t* p, int v) { if (p) *p = (uint16_t)v; };
    auto present = [&]() { if (S->active) S->present(); };
    auto draw_all = [&]() {
        S->draws++;
        if (!S->movelist.empty()) {
            S->start_moves();
            if (I.auto_click_on()) {
                S->tick_moves((int)S->now() + 1000000000);
            } else {
                S->present();
                while (S->any_moving() && !I.quit) {
                    I.sleep_ms(10);
                    S->tick();
                    S->present();
                }
            }
        }
        S->present();
    };
    auto sizec = [](int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); };
    const std::string& fn = name;
    (void)fnum;

    if (fn == "Init") {
        cv();
        // detect SACT version from MessageOutput argc in System39.ain
        int ver = 110;
        for (auto& d : I.ain.dlls) {
            bool isSact = true;
            const char* a = d.name.c_str();
            const char* b = "SACT";
            for (int i = 0; i < 4; i++) {
                char x = (char)tolower((unsigned char)a[i]), y = (char)tolower((unsigned char)b[i]);
                if (x != y) { isSact = false; break; }
            }
            if (!isSact) continue;
            for (auto& f : d.fns) {
                if (f.name == "MessageOutput") {
                    if (f.argv.size() == 8) ver = 100;
                    else if (f.argv.size() == 9) ver = 110;
                    else if (f.argv.size() == 10) ver = 120;
                }
            }
            break;
        }
        S->version = ver;
        S->active = true;
        S->origin_x = S->origin_y = 0;
        S->cg_freeall();
        S->sp_init();
        S->strreplace.clear();
        S->wave_cache.clear();
        S->wave_plays_logged = 0;
        S->load_bgi();
        S->strstack.clear();
        S->msgbuf.clear();
        S->menu_clear();
        S->events.clear();
        S->movelist.clear();
        S->draggedsp.reset();
        S->dropped = false;
        S->sel_hover = 0; S->sel_result = -1;
        S->wait_type = 0; S->wait_key = -1;
        memset(S->timer_base, 0, sizeof(S->timer_base));
        S->xmenu.clear(); S->xmenu_title.clear();
        S->sw = S->sh = 0;
        S->last_cg_no = 0;
        I.logf("[sys35] SACT.Init version=%d\n", ver);
    } else if (!S->active) {
        // Calls before Init are unusual; still consume nothing and report miss.
        return false;
    } else if (fn == "CreateSprite") {
        int a = cv(), b = cv(), c = cv(), d = cv(), e = cv();
        S->sp_new(a, b, c, d, e);
    } else if (fn == "CreateTextSprite") {
        int a = cv(), b = cv(), c = cv(), d = cv(), e = cv();
        S->sp_new_msg(a, b, c, d, e);
    } else if (fn == "SetWallPaper") {
        int a = cv();
        S->sp_set_wall_paper(a);
    } else if (fn == "Clear") {
        S->sp_free_all();
    } else if (fn == "Delete") {
        int a = cv();
        S->sp_free(a);
    } else if (fn == "SpriteDeleteCount") {
        int a = cv(), n = cv();
        for (int i = a; i < a + n; i++) S->sp_free(i);
    } else if (fn == "Draw") {
        draw_all();
    } else if (fn == "DrawEffect") {
        int t = cv(), tm = cv(), key = cv(); (void)t; (void)tm; (void)key;
        draw_all();
    } else if (fn == "DrawEffectAlphaMap") {
        int a = cv(), tm = cv(), key = cv(); (void)a; (void)tm; (void)key;
        draw_all();
    } else if (fn == "QuakeScreen") {
        int t = cv(), p1 = cv(), p2 = cv(), cnt = cv(), key = cv();
        (void)t; (void)p1; (void)p2; (void)key;
        if (!I.auto_click_on() && cnt > 0) {
            long long end = S->now() + cnt * 10;
            while (S->now() < end && !I.quit) { I.sleep_ms(10); S->tick(); S->present(); }
        } else if (cnt > 0) {
            S->tick();
        }
        present();
    } else if (fn == "SetOrigin") {
        int x = cv(), y = cv();
        S->origin_x = x; S->origin_y = y;
    } else if (fn == "SetShow") {
        int a = cv(), n = cv(), s = cv();
        S->sp_set_show(a, n, s);
    } else if (fn == "SetBlendRate") {
        int a = cv(), n = cv(), r = cv();
        S->sp_set_blendrate(a, n, r);
    } else if (fn == "SetPos") {
        int a = cv(), x = cv(), y = cv();
        S->sp_set_pos(a, x, y);
    } else if (fn == "SetMove") {
        int a = cv(), x = cv(), y = cv();
        S->sp_set_move(a, x, y);
    } else if (fn == "SetMoveTime") {
        int a = cv(), t = cv();
        S->sp_set_movetime(a, t);
    } else if (fn == "SetMoveSpeed") {
        int a = cv(), s = cv();
        S->sp_set_movespeed(a, s);
    } else if (fn == "SetMoveSpeedCount") {
        int a = cv(), n = cv(), s = cv();
        for (int i = a; i < a + n; i++) S->sp_set_movespeed(i, s);
    } else if (fn == "SetSpriteAnimeTimeInterval") {
        int a = cv(), n = cv(), t = cv();
        for (int i = a; i < a + n; i++) S->sp_set_animeinterval(i, t);
    } else if (fn == "AddZKeyHideSprite") {
        int a = cv(); (void)a;
    } else if (fn == "ClearZKeyHideSprite") {
    } else if (fn == "SpriteFreeze") {
        int a = cv(), s = cv();
        S->sp_freeze(a, s);
    } else if (fn == "SpriteThaw") {
        int a = cv();
        S->sp_thaw(a);
    } else if (fn == "SpriteFreezeCount") {
        int a = cv(), n = cv(), s = cv();
        for (int i = a; i < a + n; i++) S->sp_freeze(i, s);
    } else if (fn == "SpriteThawCount") {
        int a = cv(), n = cv();
        for (int i = a; i < a + n; i++) S->sp_thaw(i);
    } else if (fn == "QuakeSpriteAdd") {
        cv();
    } else if (fn == "QuakeSpriteReset") {
    } else if (fn == "QuakeSprite") {
        int t = cv(), ax = cv(), ay = cv(), cnt = cv(), key = cv();
        (void)t; (void)ax; (void)ay; (void)key;
        if (!I.auto_click_on() && cnt > 0) {
            long long end = S->now() + cnt * 10;
            while (S->now() < end && !I.quit) { I.sleep_ms(10); S->tick(); S->present(); }
        } else if (cnt > 0) {
            S->tick();
        }
        present();
    } else if (fn == "QuerySpriteIsExist") {
        int a = cv(); uint16_t* v = vr();
        auto sp = S->sp_get(a);
        setv(v, sp && sp->type != SactSprite::NONE ? 1 : 0);
    } else if (fn == "QuerySpriteInfo") {
        int a = cv(); uint16_t* vt = vr(); uint16_t* v1 = vr(); uint16_t* v2 = vr(); uint16_t* v3 = vr();
        auto sp = S->sp_get(a);
        if (sp && sp->type != SactSprite::NONE) {
            setv(vt, sp->type); setv(v1, sp->cg1no); setv(v2, sp->cg2no); setv(v3, sp->cg3no);
        } else { setv(vt, 0); setv(v1, 0); setv(v2, 0); setv(v3, 0); }
    } else if (fn == "QuerySpriteShow") {
        int a = cv(); uint16_t* v = vr();
        auto sp = S->sp_get(a);
        setv(v, sp && sp->type != SactSprite::NONE ? (sp->show ? 1 : 0) : 0);
    } else if (fn == "QuerySpritePos") {
        int a = cv(); uint16_t* vx = vr(); uint16_t* vy = vr();
        auto sp = S->sp_get(a);
        if (sp && sp->type != SactSprite::NONE) { setv(vx, sp->locx); setv(vy, sp->locy); }
        else { setv(vx, 0); setv(vy, 0); }
    } else if (fn == "QuerySpriteSize") {
        int a = cv(); uint16_t* vw = vr(); uint16_t* vh = vr();
        auto sp = S->sp_get(a);
        if (sp && sp->type != SactSprite::NONE) { setv(vw, sp->width); setv(vh, sp->height); }
        else { setv(vw, 0); setv(vh, 0); }
    } else if (fn == "QueryTextPos") {
        int a = cv(); uint16_t* vx = vr(); uint16_t* vy = vr();
        auto sp = S->sp_get(a);
        if (sp && sp->type == SactSprite::MSG) { setv(vx, sp->dspx + sp->locx); setv(vy, sp->dspy + sp->locy); }
        else { setv(vx, 0); setv(vy, 0); }
    } else if (fn == "CG_Clear") {
        S->cg_freeall();
    } else if (fn == "CG_Reset") {
        int a = cv();
        S->cg_free(a);
    } else if (fn == "CG_QueryType") {
        int a = cv(); uint16_t* v = vr();
        setv(v, S->cg_query_type(a));
    } else if (fn == "CG_QuerySize") {
        int a = cv(); uint16_t* vw = vr(); uint16_t* vh = vr();
        setv(vw, 0); setv(vh, 0);
        auto e = S->cg_ensure(a);
        if (e && e->cg) { setv(vw, e->cg->w); setv(vh, e->cg->h); }
    } else if (fn == "CG_QueryBpp") {
        int a = cv(); uint16_t* v = vr();
        auto e = S->cg_ensure(a);
        setv(v, e && e->cg ? 32 : 0);
    } else if (fn == "CG_ExistAlphaMap") {
        int a = cv(); uint16_t* v = vr();
        auto e = S->cg_ensure(a);
        setv(v, e && e->cg && e->cg->alpha ? 1 : 0);
    } else if (fn == "CG_Create") {
        int no = cv(), w = cv(), h = cv(), r = cv(), g = cv(), b = cv(), bl = cv();
        w = sizec(w, 0, 8192); h = sizec(h, 0, 8192);
        auto cg = std::make_shared<SactCG>();
        cg->w = w; cg->h = h; cg->alpha = true;
        uint32_t pxv = ((uint32_t)sizec(bl, 0, 255) << 24) | ((uint32_t)sizec(r, 0, 255) << 16) |
                       ((uint32_t)sizec(g, 0, 255) << 8) | (uint32_t)sizec(b, 0, 255);
        cg->px.assign((size_t)w * h, pxv);
        S->cg_new(2, no, cg);
    } else if (fn == "CG_CreateReverse") {
        int no = cv(), srcno = cv(), rx = cv(), ry = cv();
        auto e = S->cg_ensure(srcno);
        if (e && e->cg) {
            auto cg = std::make_shared<SactCG>(*e->cg);
            cg->px.assign((size_t)cg->w * cg->h, 0);
            const SactCG& s = *e->cg;
            for (int y = 0; y < s.h; y++) {
                int sy = ry ? (s.h - 1 - y) : y;
                for (int x = 0; x < s.w; x++) {
                    int sx = rx ? (s.w - 1 - x) : x;
                    cg->px[(size_t)y * s.w + x] = s.px[(size_t)sy * s.w + sx];
                }
            }
            S->cg_new(3, no, cg);
        }
    } else if (fn == "CG_CreateStretch") {
        int no = cv(), w = cv(), h = cv(), srcno = cv();
        auto e = S->cg_ensure(srcno);
        if (e && e->cg && w > 0 && h > 0 && w <= 8192 && h <= 8192) {
            auto cg = std::make_shared<SactCG>();
            const SactCG& s = *e->cg;
            cg->w = w; cg->h = h; cg->alpha = s.alpha;
            cg->px.assign((size_t)w * h, 0);
            for (int y = 0; y < h; y++) {
                int sy = (int)((long long)y * s.h / h);
                if (sy < 0 || sy >= s.h) sy = s.h - 1;
                for (int x = 0; x < w; x++) {
                    int sx = (int)((long long)x * s.w / w);
                    if (sx < 0 || sx >= s.w) sx = s.w - 1;
                    cg->px[(size_t)y * w + x] = s.px[(size_t)sy * s.w + sx];
                }
            }
            S->cg_new(4, no, cg);
        }
    } else if (fn == "CG_CreateBlend") {
        int no = cv(), baseno = cv(), bx = cv(), by = cv(), blno = cv(), mode = cv();
        auto be = S->cg_ensure(baseno), le = S->cg_ensure(blno);
        if (be && be->cg && le && le->cg) {
            const SactCG& base = *be->cg;
            const SactCG& bl = *le->cg;
            auto cg = std::make_shared<SactCG>();
            cg->w = base.w; cg->h = base.h; cg->alpha = true;
            cg->px.resize((size_t)base.w * base.h);
            for (size_t i = 0; i < cg->px.size(); i++)
                cg->px[i] = (base.alpha ? base.px[i] : (0xFF000000u | (base.px[i] & 0xFFFFFFu)));
            int x0 = std::max(0, bx), y0 = std::max(0, by);
            int x1 = std::min(base.w, bx + bl.w), y1 = std::min(base.h, by + bl.h);
            bool src_has_alpha = bl.alpha;
            for (int yy = y0; yy < y1; yy++) {
                for (int xx = x0; xx < x1; xx++) {
                    uint32_t spx = bl.px[(size_t)(yy - by) * bl.w + (xx - bx)];
                    size_t di = (size_t)yy * base.w + xx;
                    uint32_t dpx = cg->px[di];
                    int sa = (int)((spx >> 24) & 255);
                    int da = (int)((dpx >> 24) & 255);
                    int alpha = src_has_alpha ? sa : da;
                    uint32_t nrgb = dpx & 0xFFFFFFu;
                    if (alpha == 255) nrgb = spx & 0xFFFFFFu;
                    else if (alpha > 0) {
                        int dr = (int)((dpx >> 16) & 255), dg = (int)((dpx >> 8) & 255), db = (int)(dpx & 255);
                        int sr = (int)((spx >> 16) & 255), sg = (int)((spx >> 8) & 255), sb = (int)(spx & 255);
                        int rr = (dr * (255 - alpha) + sr * alpha) / 255;
                        int rg = (dg * (255 - alpha) + sg * alpha) / 255;
                        int rb = (db * (255 - alpha) + sb * alpha) / 255;
                        nrgb = ((uint32_t)rr << 16) | ((uint32_t)rg << 8) | (uint32_t)rb;
                    }
                    int nda = da;
                    if (mode) nda = std::min(255, da + sa);
                    cg->px[di] = ((uint32_t)nda << 24) | nrgb;
                }
            }
            S->cg_new(2, no, cg);
        }
    } else if (fn == "CG_CreateText") {
        int no = cv(), size = cv(), r = cv(), g = cv(), b = cv(), textno = cv();
        std::string u = SactState::decode_best(S->im_svar(textno));
        if (!u.empty()) {
            int w = S->text_pixel_width(u, size);
            if (w < 1) w = 1;
            if (size < 1) size = 1;
            auto cg = std::make_shared<SactCG>();
            cg->w = w; cg->h = size; cg->alpha = true;
            cg->px.assign((size_t)w * size, 0);
            S->draw_text_vec(I, cg->px, w, size, 0, 0, u, (uint8_t)sizec(r, 0, 255), (uint8_t)sizec(g, 0, 255),
                             (uint8_t)sizec(b, 0, 255), size, true);
            S->cg_new(2, no, cg);
        }
    } else if (fn == "CG_CreateTextNum") {
        int no = cv(), size = cv(), r = cv(), g = cv(), b = cv(), figs = cv(), zp = cv(), val = cv();
        char buf[128];
        if (figs < 1) figs = 1;
        if (figs > 64) figs = 64;
        if (zp) snprintf(buf, sizeof(buf), "%0*d", figs, val);
        else snprintf(buf, sizeof(buf), "%*d", figs, val);
        std::string u = I.to_utf8_text(buf);
        if (!u.empty()) {
            int w = S->text_pixel_width(u, size);
            if (w < 1) w = 1;
            if (size < 1) size = 1;
            auto cg = std::make_shared<SactCG>();
            cg->w = w; cg->h = size; cg->alpha = true;
            cg->px.assign((size_t)w * size, 0);
            S->draw_text_vec(I, cg->px, w, size, 0, 0, u, (uint8_t)sizec(r, 0, 255), (uint8_t)sizec(g, 0, 255),
                             (uint8_t)sizec(b, 0, 255), size, true);
            S->cg_new(2, no, cg);
        }
    } else if (fn == "CG_Copy") {
        int dstno = cv(), srcno = cv();
        auto e = S->cg_ensure(srcno);
        if (e && e->cg) S->cg_new(2, dstno, std::make_shared<SactCG>(*e->cg));
    } else if (fn == "CG_Cut") {
        int dstno = cv(), srcno = cv(), x = cv(), y = cv(), w = cv(), h = cv();
        auto e = S->cg_ensure(srcno);
        if (e && e->cg && w > 0 && h > 0 && w <= 8192 && h <= 8192) {
            const SactCG& s = *e->cg;
            auto cg = std::make_shared<SactCG>();
            cg->w = w; cg->h = h; cg->alpha = s.alpha;
            cg->px.assign((size_t)w * h, s.alpha ? 0u : 0xFF000000u);
            for (int yy = 0; yy < h; yy++) {
                int sy = y + yy;
                if (sy < 0 || sy >= s.h) continue;
                for (int xx = 0; xx < w; xx++) {
                    int sx = x + xx;
                    if (sx < 0 || sx >= s.w) continue;
                    cg->px[(size_t)yy * w + xx] = s.px[(size_t)sy * s.w + sx];
                }
            }
            S->cg_new(2, dstno, cg);
        }
    } else if (fn == "CG_PartCopy") {
        int dstno = cv(), srcno = cv(), x = cv(), y = cv(), w = cv(), h = cv();
        auto e = S->cg_ensure(srcno);
        if (e && e->cg) {
            const SactCG& s = *e->cg;
            auto cg = std::make_shared<SactCG>();
            cg->w = s.w; cg->h = s.h; cg->alpha = s.alpha;
            cg->px.assign((size_t)s.w * s.h, 0xFF000000u);
            for (int yy = 0; yy < h; yy++) {
                int sy = y + yy;
                if (sy < 0 || sy >= s.h) continue;
                for (int xx = 0; xx < w; xx++) {
                    int sx = x + xx;
                    if (sx < 0 || sx >= s.w) continue;
                    uint32_t p = s.px[(size_t)sy * s.w + sx];
                    cg->px[(size_t)sy * s.w + sx] = s.alpha ? p : (0xFF000000u | (p & 0xFFFFFFu));
                }
            }
            S->cg_new(2, dstno, cg);
        }
    } else if (fn == "WaitKeySimple") {
        uint16_t* v = vr();
        int k = S->wait_simple(I);
        setv(v, k);
    } else if (fn == "WaitKeyMessage") {
        int m1 = cv(), m2 = cv();
        S->wait_message(I, m1, m2);
    } else if (fn == "WaitKeySprite") {
        uint16_t* vOK = vr(); uint16_t* vRND = vr(); uint16_t* vD01 = vr(); uint16_t* vD02 = vr();
        S->wait_sprite(I, vOK, vRND, vD01, vD02, nullptr, -1);
    } else if (fn == "WaitMsgSkipKeyUp") {
    } else if (fn == "WaitKeySimpleTimeOut") {
        uint16_t* vRND = vr(); uint16_t* vD03 = vr(); int t = cv();
        S->wait_type = 1; S->wait_key = -1;
        long long end = S->now() + (long long)t * 10;
        while (S->wait_key == -1 && !I.quit) {
            if (I.auto_click_on()) { I.sleep_ms(4); S->wait_key = 16; break; }
            int k = I.keywait(25, s35::KEYWAIT_CANCELABLE);
            S->process_events_simple();
            if (k && S->wait_key == -1) S->wait_key = 16;
            S->tick(); S->present();
            if (S->now() >= end) break;
        }
        if (S->wait_key == -1) { setv(vD03, 1); setv(vRND, 0); }
        else { setv(vD03, 0); setv(vRND, S->wait_key); }
        S->wait_type = 0;
    } else if (fn == "WaitKeySpriteTimeOut") {
        uint16_t* vOK = vr(); uint16_t* vRND = vr(); uint16_t* vD01 = vr(); uint16_t* vD02 = vr(); uint16_t* vD03 = vr();
        int t = cv();
        S->wait_sprite(I, vOK, vRND, vD01, vD02, vD03, t);
    } else if (fn == "QueryMessageSkip") {
        uint16_t* v = vr();
        setv(v, 0);
    } else if (fn == "RegistReplaceString") {
        int sstr = cv(), dstr = cv();
        if (sstr != dstr) S->strreplace.emplace_back(S->im_svar(sstr), S->im_svar(dstr));
    } else if (fn == "MessageOutput") {
        int spn = cv(), size = cv(), r = cv(), g = cv(), b = cv(), font = cv(), speed = cv(), lsp = cv(), align = 0;
        if (S->version >= 110) align = cv();
        uint16_t* vlen = nullptr;
        if (S->version >= 120) vlen = vr();
        S->msg_out(I, spn, size, r, g, b, font, speed, lsp, align);
        if (vlen) setv(vlen, 0);
        present();
    } else if (fn == "MessageOutputEx") {
        int spn = cv(), size = cv(), r = cv(), g = cv(), b = cv(), font = cv(), speed = cv(), lsp = cv(), align = cv();
        cv(); cv(); cv();  // ruby size/font/linespace
        uint16_t* vlen = nullptr;
        if (S->version >= 120) vlen = vr();
        int saved = S->version;
        (void)saved;
        S->msg_out(I, spn, size, r, g, b, font, speed, lsp, align);
        if (vlen) setv(vlen, 0);
        present();
    } else if (fn == "MessageNewLine") {
        int a = cv(), size = cv();
        (void)a;
        S->msgbuf_newline(size);
    } else if (fn == "MessageClear") {
        int a = cv();
        S->msg_clear(a);
        present();
    } else if (fn == "MessageIsEmpty") {
        uint16_t* v = vr();
        setv(v, S->msgbuf.empty() ? 1 : 0);
    } else if (fn == "MessagePeek") {
        uint16_t* vcnt = vr(); int top = cv();
        int i = 0;
        size_t p = 0;
        while (p < S->msgbuf.size()) {
            size_t q = S->msgbuf.find('\n', p);
            std::string seg = S->msgbuf.substr(p, q == std::string::npos ? std::string::npos : q - p);
            if (top + i < 5000) I.svar_set(top + i, seg);
            i++;
            if (q == std::string::npos) break;
            p = q + 2;
        }
        setv(vcnt, i);
    } else if (fn == "MenuClear") {
        S->menu_clear();
    } else if (fn == "MenuAdd") {
        int strno = cv(), idx = cv();
        S->menu_add(strno, idx);
    } else if (fn == "MenuOpen") {
        uint16_t* vres = vr();
        int num = cv(), size = cv(), outspc = cv(), lspace = cv(), automove = cv(), align = 0;
        if (S->version >= 110) align = cv();
        int res = S->menu_select(I, num, size, outspc, lspace, automove, align);
        setv(vres, res);
        present();
    } else if (fn == "PushString") {
        int strno = cv();
        S->strstack.push_back(S->im_svar(strno));
    } else if (fn == "PopString") {
        int strno = cv();
        if (!S->strstack.empty()) {
            I.svar_set(strno, S->strstack.back());
            S->strstack.pop_back();
        }
    } else if (fn == "Numeral_SetCG") {
        int n = cv(), idx = cv(), cgno = cv();
        auto sp = S->sp_get(n);
        if (sp && idx >= 0 && idx < 10) sp->num_cg[idx] = cgno;
    } else if (fn == "Numeral_GetCG") {
        int n = cv(), idx = cv(); uint16_t* v = vr();
        auto sp = S->sp_get(n);
        setv(v, sp && idx >= 0 && idx < 10 ? sp->num_cg[idx] : 0);
    } else if (fn == "Numeral_SetPos") {
        int n = cv(), x = cv(), y = cv();
        auto sp = S->sp_get(n);
        if (sp) { sp->num_x = x; sp->num_y = y; }
    } else if (fn == "Numeral_GetPos") {
        int n = cv(); uint16_t* vx = vr(); uint16_t* vy = vr();
        auto sp = S->sp_get(n);
        setv(vx, sp ? sp->num_x : 0); setv(vy, sp ? sp->num_y : 0);
    } else if (fn == "Numeral_SetSpan") {
        int n = cv(), span = cv();
        auto sp = S->sp_get(n);
        if (sp) sp->num_span = span;
    } else if (fn == "Numeral_GetSpan") {
        int n = cv(); uint16_t* v = vr();
        auto sp = S->sp_get(n);
        setv(v, sp ? sp->num_span : 0);
    } else if (fn == "ExpSp_Clear") {
        for (auto& kv : S->sprites) kv.second->expsp.clear();
    } else if (fn == "ExpSp_Add") {
        int a = cv(), b = cv();
        auto sw = S->sp_get(a);
        if (sw) sw->expsp.push_back(b);
    } else if (fn == "ExpSp_Del") {
        int a = cv();
        auto sw = S->sp_get(a);
        if (sw) sw->expsp.clear();
    } else if (fn == "TimerSet") {
        int id = cv(), val = cv();
        S->timer_reset(id, val);
    } else if (fn == "TimerGet") {
        int id = cv(); uint16_t* v = vr();
        setv(v, S->timer_get(id));
    } else if (fn == "TimerWait") {
        int id = cv(), cnt = cv();
        int msec = (cnt - S->timer_get(id)) * 10;
        if (msec > 0) {
            if (I.auto_click_on()) { I.sleep_ms(2); }
            else {
                long long end = S->now() + msec;
                while (S->now() < end && !I.quit) { int k = I.keywait(15, s35::KEYWAIT_CANCELABLE); S->tick(); S->present(); if (k & s35::SYS35KEY_ESC) break; }
            }
        }
    } else if (fn == "Wait") {
        int cnt = cv();
        if (cnt > 0) {
            if (I.auto_click_on()) {
                S->tick(); S->present();
            } else {
                long long end = S->now() + (long long)cnt * 10;
                while (S->now() < end && !I.quit) {
                    int k = I.keywait(15, s35::KEYWAIT_CANCELABLE);
                    S->tick(); S->present();
                    if (k & s35::SYS35KEY_ESC) break;
                }
            }
        }
    } else if (fn == "SoundPlay") {
        int no = cv();
        S->snd_play_no(no);
    } else if (fn == "SoundWait") {
        int no = cv();
        if (I.audio && no > 0) {
            if (I.auto_click_on()) I.sleep_ms(2);
            else {
                long long guard = S->now() + 30000;
                while (I.audio->se_is_playing(no) && !I.quit && S->now() < guard) I.sleep_ms(10);
            }
        }
    } else if (fn == "SoundPrepare") {
        int no = cv();
        auto s = S->wave_get(no);
        if (s && I.audio) I.audio->se_load(no, s);
    } else if (fn == "SoundPrepareLR" || fn == "SoundPlayLR") {
        int no = cv();
        auto s = S->wave_get(no);
        if (s && I.audio) {
            auto lr = std::make_shared<S35Sound>(*s);
            if (lr->channels == 2) {
                for (size_t i = 0; i + 1 < lr->pcm.size(); i += 2) std::swap(lr->pcm[i], lr->pcm[i + 1]);
            }
            const int lrkey = 100030;  // fixed slot 30 used by xsystem35 ssnd_playLRrev
            if (fn == "SoundPrepareLR") I.audio->se_load(lrkey, lr);
            else I.audio->se_play(lrkey, lr, 1, 0, 100);
        }
    } else if (fn == "SpriteSoundWait") {
        // sp_sound_wait is a no-op in xsystem35 as well
    } else if (fn == "SoundStop") {
        int no = cv(), fade = cv();
        if (I.audio) I.audio->se_stop(no, fade * 10);
    } else if (fn == "SoundStopAll") {
        int fade = cv();
        if (I.audio) I.audio->se_stop_all(fade * 10);
    } else if (fn == "SoundWaitKey") {
        int no = cv(); uint16_t* v = vr();
        int res = 0;
        if (I.audio && no > 0 && I.audio->se_is_playing(no)) {
            if (I.auto_click_on()) { I.sleep_ms(2); res = 0; }
            else {
                S->wait_type = 1; S->wait_key = -1;
                while (I.audio->se_is_playing(no) && S->wait_key == -1 && !I.quit) {
                    S->process_events_simple();
                    S->tick(); S->present();
                    I.sleep_ms(8);
                }
                if (S->wait_key != -1) res = S->wait_key;
                S->wait_type = 0;
            }
        }
        setv(v, res);
    } else if (fn == "SpriteSound") {
        int a = cv(), n = cv(), w1 = cv(), w2 = cv(), w3 = cv();
        for (int i = a; i < a + n && i < 21844; i++) {
            auto sp = S->sp_get(i);
            if (sp) { sp->snd1 = w1; sp->snd2 = w2; sp->snd3 = w3; }
        }
    } else if (fn == "SpriteSoundOB") {
        int a = cv(); S->numsoundob = a;
    } else if (fn == "MusicCheck") {
        int n = cv(); uint16_t* v = vr();
        setv(v, (I.ald_open[s35::DR_BGM] && I.ald[s35::DR_BGM].exists(n - 1)) ? 1 : 0);
    } else if (fn == "MusicGetLength") {
        int n = cv(); uint16_t* v = vr();
        int len = 0;
        auto bit = S->bgi_len.find(n);
        if (bit != S->bgi_len.end()) len = bit->second;
        else if (I.audio && I.audio->bgm_id_playing(n)) len = I.audio->bgm_len_cs();
        else if (I.audio) {
            int idx = n - 1;
            if (I.ald_open[s35::DR_BGM] && I.ald[s35::DR_BGM].exists(idx)) {
                uint32_t sz = 0;
                const uint8_t* p = I.ald[s35::DR_BGM].data(idx, &sz);
                S35Sound tmp; std::string err;
                if (p && s35_decode_audio(p, sz, tmp, &err)) len = tmp.ms() / 10;
            }
        }
        setv(v, len);
    } else if (fn == "MusicGetPos") {
        int n = cv(); uint16_t* v = vr();
        setv(v, (I.audio && I.audio->bgm_id_playing(n)) ? (uint16_t)I.audio->bgm_pos_cs() : 0);
    } else if (fn == "MusicPlay") {
        int no = cv(), fade = cv(), vol = cv();
        bool ok = false;
        if (I.audio && no > 0) {
            std::string name = "bgm#" + std::to_string(no);
            auto cit = S->wave_cache.find(0x40000000 | no);
            if (cit != S->wave_cache.end() && cit->second) {
                ok = I.audio->bgm_play(no, cit->second, fade * 10, vol, 0, name);
            } else {
                int idx = no - 1;
                if (I.ald_open[s35::DR_BGM] && I.ald[s35::DR_BGM].exists(idx)) {
                    uint32_t sz = 0;
                    const uint8_t* p = I.ald[s35::DR_BGM].data(idx, &sz);
                    if (p && sz) {
                        auto snd = std::make_shared<S35Sound>();
                        std::string err;
                        if (s35_decode_audio(p, sz, *snd, &err)) {
                            S->wave_cache[0x40000000 | no] = snd;
                            I.audio->note_decode(true);
                            ok = I.audio->bgm_play(no, snd, fade * 10, vol, 0, name);
                        } else {
                            I.audio->note_decode(false, "bgm " + std::to_string(no) + ": " + err);
                            I.logf("[sys35] SACT MusicPlay decode failed no=%d: %s\n", no, err.c_str());
                        }
                    }
                }
            }
            if (ok) S->music_plays++;
            if (S->music_plays <= 60 || !ok)
                I.logf("[sys35] SACT MusicPlay no=%d fade=%d(1/100s) vol=%d -> %s\n", no, fade, vol, ok ? "playing" : "FAILED");
        }
    } else if (fn == "MusicStop") {
        int no = cv(), fade = cv();
        if (I.audio) I.audio->bgm_stop(no, fade * 10);
        I.logf("[sys35] SACT MusicStop no=%d fade=%d\n", no, fade);
    } else if (fn == "MusicStopAll") {
        int fade = cv();
        if (I.audio) I.audio->bgm_stop_all(fade * 10);
    } else if (fn == "MusicFade") {
        int no = cv(), fade = cv(), vol = cv();
        if (I.audio) I.audio->bgm_fade(no, fade * 10, vol);
    } else if (fn == "MusicWait") {
        int no = cv();
        int timeout = 0;
        if (S->version >= 110) timeout = cv();
        if (I.audio && I.auto_click_on()) I.sleep_ms(2);
        else if (I.audio) {
            long long end = S->now() + (long long)(timeout > 0 ? timeout * 10 : 60000);
            while (I.audio->bgm_id_playing(no) && !I.quit && S->now() < end) I.sleep_ms(10);
        }
    } else if (fn == "MusicWaitPos") {
        cv(); cv();
    } else if (fn == "SoundGetLinkNum") {
        cv(); uint16_t* v = vr(); setv(v, 0);
    } else if (fn == "ChartPos") {
        uint16_t* pos = vr(); int p1 = cv(), p2 = cv(), v1 = cv(), v2 = cv(), val = cv();
        int r = (v1 == v2) ? 0 : (((p2 - p1) * (val - v1)) / (v2 - v1)) + p1;
        setv(pos, r);
    } else if (fn == "NumToStr") {
        int strno = cv(), fig = cv(), zp = cv(), num = cv();
        char buf[128];
        if (fig < 1) fig = 1;
        if (fig > 64) fig = 64;
        if (zp) snprintf(buf, sizeof(buf), "%0*d", fig, num);
        else snprintf(buf, sizeof(buf), "%*d", fig, num);
        I.svar_set(strno, buf);
    } else if (fn == "Maze_Create") {
        cv(); cv();
    } else if (fn == "Maze_Get") {
        uint16_t* p1 = vr(); cv(); cv(); setv(p1, 0);
    } else if (fn == "EncryptWORD" || fn == "DecryptWORD") {
        uint16_t* arr = vr(); int num = cv(), key = cv();
        // simple reversible XOR (reference uses a word-wise cipher; rarely used)
        if (arr) for (int i = 0; i < num; i++) arr[i] = (uint16_t)(arr[i] ^ (uint16_t)key);
    } else if (fn == "EncryptString" || fn == "DecryptString") {
        cv(); cv();
    } else if (fn == "XMenuClear") {
        S->xmenu.clear(); S->xmenu_title.clear();
    } else if (fn == "XMenuRegister") {
        int reg = cv(), id = cv();
        S->xmenu[reg].id = id;
        S->xmenu[reg].text = S->msgbuf;
        S->msgbuf.clear();
    } else if (fn == "XMenuGetNum") {
        int reg = cv(); uint16_t* v = vr();
        auto it = S->xmenu.find(reg);
        setv(v, it != S->xmenu.end() ? it->second.id : 0);
    } else if (fn == "XMenuGetText") {
        int reg = cv(), strno = cv();
        auto it = S->xmenu.find(reg);
        if (it != S->xmenu.end() && !it->second.text.empty()) I.svar_set(strno, it->second.text);
    } else if (fn == "XMenuTitleRegister") {
        S->xmenu_title = S->msgbuf;
        S->msgbuf.clear();
    } else if (fn == "XMenuTitleGet") {
        int strno = cv();
        if (!S->xmenu_title.empty()) I.svar_set(strno, S->xmenu_title);
    } else if (fn == "Log_Start" || fn == "Log_Stop") {
    } else {
        return false;
    }
    present();
    return true;
}

}  // namespace vgemu
