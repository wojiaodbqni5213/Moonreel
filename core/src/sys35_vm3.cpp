// VGEmu core — sys35 S380 command dispatch (part 3: unit map, W/Y/Z, slash + 2F subsystems).
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "vgemu/sys35.h"
#include "vgemu/sys35_impl.h"
#include "vgemu/sys35_sact.h"

namespace vgemu {
using namespace s35;

// ===========================================================================
// V commands (SLG unit map)
// ===========================================================================
void Sys35Engine::Impl::cmd_v(int sub) {
    switch (sub) {
    case 'C': {
        int npage = get_cali_value(), x0 = get_cali_value(), y0 = get_cali_value();
        int cx = get_cali_value(), cy = get_cali_value();
        int cxu = get_cali_value(), cyu = get_cali_value();
        if (npage > 16 || cx <= 0 || cy <= 0) { sysVar[0] = 0; return; }
        um_pages = npage;
        um_x0 = x0; um_y0 = y0;
        um_cx = cx; um_cy = cy;
        um_cxu = cxu; um_cyu = cyu;
        unitmap.assign((size_t)npage * 4 * um_cx * um_cy, 0);
        um_src.assign(npage, UmSrc());
        sysVar[0] = 1;
        break;
    }
    case 'P': {
        int page = get_cali_value(), x0 = get_cali_value(), y0 = get_cali_value();
        int nx = get_cali_value(), ny = get_cali_value(), spcol = get_cali_value();
        if (page < 0 || page >= um_pages) return;
        UmSrc& s = um_src[page];
        s.x0 = x0; s.y0 = y0; s.nx = nx; s.ny = ny; s.spcol = spcol;
        s.use_ttp = false; s.enable = true;
        break;
    }
    case 'S': {
        int page = get_cali_value(), type = get_cali_value();
        int x = get_cali_value(), y = get_cali_value(), data = get_cali_value();
        uint16_t* p = um_at(page, type, x, y);
        if (p) *p = (uint16_t)data;
        break;
    }
    case 'G': {
        int page = get_cali_value(), type = get_cali_value();
        int x = get_cali_value(), y = get_cali_value();
        uint16_t* p = um_at(page, type, x, y);
        sysVar[0] = p ? *p : 65535;
        break;
    }
    case 'V': {
        int page = get_cali_value(), enable = get_cali_value();
        if (page >= 0 && page < um_pages) um_src[page].enable = enable == 1;
        break;
    }
    case 'F': {
        std::lock_guard<std::mutex> lk(gfx_mu);
        for (int i = 0; i < um_pages; i++) {
            UmSrc& s = um_src[i];
            if (!s.enable || s.nx <= 0) continue;
            for (int y = 0; y < um_cy; y++) {
                for (int x = 0; x < um_cx; x++) {
                    uint16_t* up = um_at(i, 1, x, y);
                    if (!up) continue;
                    int unit = *up;
                    if (s.use_ttp && unit == s.ttp) continue;
                    int ux = unit % s.nx, uy = unit / s.nx;
                    int sx = s.x0 + um_cxu * ux, sy = s.y0 + um_cyu * uy;
                    int dx = um_x0 + x * um_cxu, dy = um_y0 + y * um_cyu;
                    if (s.spcol == 256) gfx_copy_area(sx, sy, um_cxu, um_cyu, dx, dy);
                    else gfx_copy_area_sp(sx, sy, um_cxu, um_cyu, dx, dy, s.spcol);
                }
            }
        }
        break;
    }
    case 'R': {
        int page = get_cali_value(), type = get_cali_value();
        uint16_t* var = cali_var();
        if (!var || page < 0 || page >= um_pages) break;
        int n = um_cx * um_cy;
        for (int i = 0; i < n; i++) {
            uint16_t* p = um_at(page, type, i % um_cx, i / um_cx);
            var[i] = p ? *p : 0;
        }
        break;
    }
    case 'W': {
        int page = get_cali_value(), type = get_cali_value();
        uint16_t* var = cali_var();
        if (!var || page < 0 || page >= um_pages) break;
        int n = um_cx * um_cy;
        for (int i = 0; i < n; i++) {
            uint16_t* p = um_at(page, type, i % um_cx, i / um_cx);
            if (p) *p = var[i];
        }
        break;
    }
    case 'H': {
        int page = get_cali_value(), x = get_cali_value(), y = get_cali_value();
        int width = get_cali_value(), height = get_cali_value(), maxfoot = get_cali_value();
        if (page < 0 || page >= um_pages || um_cx <= 0 || um_cy <= 0) break;
        if (x < 0 || x >= um_cx || y < 0 || y >= um_cy) break;
        if (maxfoot == 0) {
            for (int yy = 0; yy < um_cy; yy++)
                for (int xx = 0; xx < um_cx; xx++) { uint16_t* p = um_at(page, 4, xx, yy); if (p) *p = 255; }
            uint16_t* p0 = um_at(page, 4, x, y); if (p0) *p0 = 0;
            break;
        }
        int mf = std::min(maxfoot, 255);
        for (int yy = 0; yy < um_cy; yy++) {
            for (int xx = 0; xx < um_cx; xx++) {
                uint16_t* wp = um_at(page, 3, xx, yy);
                uint16_t* rp = um_at(page, 4, xx, yy);
                if (!rp) continue;
                if (mf < abs(yy - y) + abs(xx - x)) *rp = 255;
                else if (wp && *wp >= 255) *rp = 255;
                else *rp = 0;
            }
        }
        if (width > 1 || height > 1) {
            int lmtx = std::max(0, x - mf), lmty = std::max(0, y - mf);
            int lmtw = std::min(mf + um_cx - x, std::min(um_cx, 2 * mf + 1));
            int lmth = std::min(mf + um_cy - y, std::min(um_cy, 2 * mf + 1));
            for (int yy = 0; yy < lmth; yy++) {
                for (int xx = 0; xx < lmtw; xx++) {
                    bool blocked = false;
                    if (xx + lmtx + width > um_cx || yy + lmty + height > um_cy) blocked = true;
                    for (int by = 0; by < height && !blocked; by++)
                        for (int bx = 0; bx < width && !blocked; bx++) {
                            uint16_t* rp = um_at(page, 4, xx + lmtx + bx, yy + lmty + by);
                            if (rp && *rp == 255) blocked = true;
                        }
                    if (blocked) { uint16_t* rp = um_at(page, 4, xx + lmtx, yy + lmty); if (rp) *rp = 255; }
                }
            }
        }
        // BFS distance marking
        std::vector<std::pair<int, int>> cur, next;
        {
            uint16_t* rp = um_at(page, 4, x, y);
            if (rp) *rp = 0;
            cur.emplace_back(x, y);
        }
        for (int n = 1; n <= mf && !cur.empty(); n++) {
            next.clear();
            for (auto& pos : cur) {
                const int dirs[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
                for (auto& d : dirs) {
                    int nx = pos.first + d[0], ny = pos.second + d[1];
                    uint16_t* rp = um_at(page, 4, nx, ny);
                    if (rp && *rp == 0) { *rp = (uint16_t)n; next.emplace_back(nx, ny); }
                }
            }
            std::swap(cur, next);
        }
        for (int yy = 0; yy < um_cy; yy++)
            for (int xx = 0; xx < um_cx; xx++) {
                uint16_t* rp = um_at(page, 4, xx, yy);
                if (rp && *rp == 0) *rp = 255;
            }
        uint16_t* rp = um_at(page, 4, x, y);
        if (rp) *rp = 0;
        break;
    }
    case 'E': {
        int x = get_cali_value(), y = get_cali_value();
        int width = get_cali_value(), height = get_cali_value();
        int out_ptn = get_cali_value();
        get_cali_value();  // flag
        std::lock_guard<std::mutex> lk(gfx_mu);
        for (int i = 0; i < um_pages; i++) {
            UmSrc& s = um_src[i];
            if (!s.enable || s.nx <= 0) continue;
            for (int yy = 0; yy < height; yy++) {
                for (int xx = 0; xx < width; xx++) {
                    uint16_t* up = um_at(i, 1, x + xx, y + yy);
                    int unit = up ? *up : out_ptn;
                    if (s.use_ttp && unit == s.ttp) continue;
                    int ux = unit % s.nx, uy = unit / s.nx;
                    int dx = um_x0 + xx * um_cxu, dy = um_y0 + yy * um_cyu;
                    gfx_copy_area_sp(s.x0 + um_cxu * ux, s.y0 + um_cyu * uy, um_cxu, um_cyu, dx, dy, s.spcol);
                }
            }
        }
        break;
    }
    case 'I': {
        int n2 = sl_getc();
        if (n2 == 'C') {
            int sx = get_cali_value(), sy = get_cali_value(), width = get_cali_value(), height = get_cali_value();
            std::lock_guard<std::mutex> lk(gfx_mu);
            for (int i = 0; i < um_pages; i++) {
                UmSrc& s = um_src[i];
                if (!s.enable || s.nx <= 0) continue;
                for (int yy = 0; yy < height; yy++)
                    for (int xx = 0; xx < width; xx++) {
                        uint16_t* up = um_at(i, 1, sx + xx, sy + yy);
                        if (!up) continue;
                        int unit = *up;
                        if (s.use_ttp && unit == s.ttp) continue;
                        int ux = unit % s.nx, uy = unit / s.nx;
                        gfx_copy_area_sp(s.x0 + um_cxu * ux, s.y0 + um_cyu * uy, um_cxu, um_cyu,
                                         um_x0 + (sx + xx) * um_cxu, um_y0 + (sy + yy) * um_cyu, s.spcol);
                    }
            }
        } else if (n2 == 'P') {
            get_cali_value(); get_cali_value(); get_cali_value(); get_cali_value();
        } else undeferr();
        break;
    }
    case 'X': {
        int p1 = get_cali_value(), p2 = get_cali_value(), p3 = get_cali_value(), p4 = get_cali_value();
        if (p2 < 0 || p2 >= um_pages) break;
        UmSrc& s = um_src[p2];
        if (p1 == 0) { s.x0 = p3; s.y0 = p4; }
        else if (p1 == 1) { s.nx = p3; s.ny = p4; }
        else if (p1 == 2) { s.spcol = p3; }
        break;
    }
    case 'Z': {
        int p1 = sl_getc();
        int p2 = get_cali_value(), p3 = get_cali_value();
        if (p1 == 0) { if (p2 >= 0 && p2 < um_pages) um_src[p2].use_ttp = false; }
        else if (p1 == 1) { if (p2 >= 0 && p2 < um_pages) { um_src[p2].use_ttp = true; um_src[p2].ttp = p3; } }
        else if (p1 == 2) { um_x0 = p2; um_y0 = p3; }
        else if (p1 == 3) { um_cxu = p2; um_cyu = p3; }
        break;
    }
    case 'T': {
        int sp = get_cali_value(), sa = get_cali_value(), sx = get_cali_value(), sy = get_cali_value();
        int width = get_cali_value(), height = get_cali_value();
        int dp = get_cali_value(), da = get_cali_value(), dx = get_cali_value(), dy = get_cali_value();
        for (int yy = 0; yy < height; yy++)
            for (int xx = 0; xx < width; xx++) {
                uint16_t* src = um_at(sp, sa, sx + xx, sy + yy);
                uint16_t* dst = um_at(dp, da, dx + xx, dy + yy);
                if (src && dst) *dst = *src;
            }
        break;
    }
    case 'B': {
        for (int i = 0; i < 7; i++) get_cali_value();
        break;
    }
    case 'J': {
        for (int i = 0; i < 4; i++) get_cali_value();
        break;
    }
    case 'A': {
        int no = sl_getc();
        int p1 = get_cali_value();
        int p2 = 0, p3 = 0;
        uint16_t* var1 = nullptr;
        uint16_t* var2 = nullptr;
        if (no >= 10) { var1 = cali_var(); var2 = cali_var(); }
        else { p2 = get_cali_value(); p3 = get_cali_value(); }
        if (p1 < 1 || p1 > 20) { logf("[sys35] VA index out of range %d\n", p1); return; }
        int no0 = p1 - 1;
        switch (no) {
        case 0:
            va_state[no0] = (p2 == 0) ? 0 : 1;
            va_cut[no0] = 0;
            if (p2 != 0) { va_state[no0] = 0; }  // animations finish instantly in this build
            break;
        case 1: va_curx[no0] = va_startx[no0] = p2; va_cury[no0] = va_starty[no0] = p3; break;
        case 2: va_endx[no0] = p2; va_endy[no0] = p3; break;
        case 3: va_w[no0] = p2; va_h[no0] = p3; break;
        case 4: va_pat[no0] = p2 > 0 ? p2 : 1; break;
        case 5: va_srcx[no0] = p2; va_srcy[no0] = p3; break;
        case 6: va_savex[no0] = p2; va_savey[no0] = p3; break;
        case 7: va_sptype[no0] = p2; va_spcol[no0] = p3; break;
        case 10: if (var1) *var1 = (uint16_t)(va_state[no0] ? 1 : 0); if (var2) *var2 = (uint16_t)va_cut[no0]; break;
        case 11: if (var1) *var1 = (uint16_t)va_curx[no0]; if (var2) *var2 = (uint16_t)va_cury[no0]; break;
        default: break;
        }
        break;
    }
    default:
        undeferr();
        break;
    }
}

// ===========================================================================
// W commands (world / view)
// ===========================================================================
void Sys35Engine::Impl::cmd_w(int sub) {
    switch (sub) {
    case 'W': {
        int w = get_cali_value(), h = get_cali_value(), depth = get_cali_value();
        set_world_size(w, h, depth);
        break;
    }
    case 'V': {
        int x = get_cali_value(), y = get_cali_value(), w = get_cali_value(), h = get_cali_value();
        set_view_area(x, y, w, h);
        break;
    }
    case 'X': {
        for (int i = 0; i < 4; i++) get_cali_value();
        break;
    }
    case 'Z': {
        int p1 = sl_getc();
        int sw = get_cali_value();
        if (p1 == 0 || p1 == 1) {
            std::lock_guard<std::mutex> lk(gfx_mu);
            need_update = sw != 0;
        }
        break;
    }
    default:
        undeferr();
        break;
    }
}

// ===========================================================================
// Y command
// ===========================================================================
void Sys35Engine::Impl::cmd_y() {
    unsigned int p1 = (unsigned int)get_cali_value();
    unsigned int p2 = (unsigned int)get_cali_value();
    switch (p1) {
    case 1:
        if (p2 == 0) msg_next_page(true);
        else if (p2 == 1) msg_next_page(false);
        break;
    case 2:
        for (int i = 0; i < 20; i++) sysVar[i + 1] = 0;
        break;
    case 3:
    case 1003: {
        if (p1 == 3 && p2 == 1 && sl_getc_at(sl_index) == 'I' && sl_getc_at(sl_index + 1) == 'M') {
            // Rance4 map-click wait: the scenario loops around this Y command; each execution
            // reads the two result variables once and fills them with the mouse position,
            // sysVar[0] receiving the mouse button bits.
            sl_getc();
            sl_getc();
            uint16_t* xv = cali_var();
            uint16_t* yv = cali_var();
            int mx = 0, my = 0;
            sysVar[0] = (uint16_t)get_mouse_info(&mx, &my, false);
            if (xv) *xv = (uint16_t)mx;
            if (yv) *yv = (uint16_t)my;
            if (!sysVar[0]) sleep_ms(5); else sleep_ms(1);
            break;
        }
        switch (p2) {
        case 10000:
        case 10001:
            break;
        case 0:
            sysVar[0] = (uint16_t)get_input_info();
            break;
        default:
            if (p1 == 1003) {
                key_releasewait(SYS35KEY_RET, false);
            } else {
                waits++;
                sysVar[0] = (uint16_t)keywait((int)(16 * p2), KEYWAIT_CANCELABLE | KEYWAIT_SKIPPABLE);
            }
            break;
        }
        break;
    }
    case 4: {
        if (p2 == 0 || p2 == 1) {
            sysVar[0] = (uint16_t)p2;
        } else {
            rng_state ^= rng_state << 13;
            rng_state ^= rng_state >> 17;
            rng_state ^= rng_state << 5;
            sysVar[0] = (uint16_t)((rng_state % p2) + 1);
        }
        break;
    }
    case 1900:
        patch_ec = p2 == 1;
        break;
    default:
        logf("[sys35] Y undefined command %u\n", p1);
        break;
    }
}

// ===========================================================================
// Z commands
// ===========================================================================
void Sys35Engine::Impl::cmd_zd() {
    int c0 = sl_getc();
    switch (c0) {
    case 0: case 1: case 3: get_cali_value(); break;
    case 2: {
        int sw = get_cali_value();
        logf("[sys35] ZD debug string: %s\n", svar_c(sw).c_str());
        break;
    }
    case 4: { uint16_t* v = cali_var(); if (v) *v = 0; break; }
    default: undeferr(); break;
    }
}

void Sys35Engine::Impl::cmd_zt(int sub) {
    auto now_ms = [&]() -> long long {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    };
    auto counter_val = [&](int num) -> int {
        if (num < 0 || num > 256) return 0;
        Counter& c = counters[num];
        long long elapsed = now_ms() - (long long)c.base;
        if (elapsed < 0) elapsed = 0;
        return (int)(elapsed & 0x7fffffff) + c.offset;
    };
    switch (sub) {
    case 0: {
        int sav = sl_index;
        int c1 = sl_getc(), c2 = sl_getc();
        if (c1 == 0x41 && c2 == 0x7f) {
            counters[0].base = (uint32_t)now_ms();
            counters[0].divisor = 1;
            counters[0].offset = 0;
            return;
        }
        sl_index = sav;
        uint16_t* var = cali_var();
        if (!var) break;
        time_t tnow = time(nullptr);
        struct tm lc;
#if defined(_WIN32)
        localtime_s(&lc, &tnow);
#else
        struct tm* lt = localtime(&tnow);
        lc = lt ? *lt : tm{};
#endif
        var[0] = (uint16_t)(1900 + lc.tm_year);
        var[1] = (uint16_t)(1 + lc.tm_mon);
        var[2] = (uint16_t)lc.tm_mday;
        var[3] = (uint16_t)lc.tm_hour;
        var[4] = (uint16_t)lc.tm_min;
        var[5] = (uint16_t)lc.tm_sec;
        var[6] = (uint16_t)(1 + lc.tm_wday);
        break;
    }
    case 1: {
        int n = get_cali_value();
        counters[0].base = (uint32_t)now_ms();
        counters[0].divisor = 1;
        counters[0].offset = n;
        break;
    }
    case 2: { uint16_t* v = cali_var(); if (v) *v = (uint16_t)((counter_val(0) / 100) & 0xffff); break; }
    case 3: { uint16_t* v = cali_var(); if (v) *v = (uint16_t)((counter_val(0) * 3 / 100) & 0xffff); break; }
    case 4: { uint16_t* v = cali_var(); if (v) *v = (uint16_t)((counter_val(0) * 3 / 50) & 0xffff); break; }
    case 5: { uint16_t* v = cali_var(); if (v) *v = (uint16_t)((counter_val(0) / 10) & 0xffff); break; }
    case 10: {
        int num = get_cali_value(), base = get_cali_value(), count = get_cali_value();
        if (num < 0 || num > 256) break;
        if (num == 0) {
            for (int i = 1; i <= 256; i++) { counters[i].base = (uint32_t)now_ms(); counters[i].divisor = base; counters[i].offset = count; }
        } else {
            counters[num].base = (uint32_t)now_ms(); counters[num].divisor = base; counters[num].offset = count;
        }
        break;
    }
    case 11: {
        int num = get_cali_value();
        uint16_t* v = cali_var();
        int divisor = (num >= 0 && num <= 256 && counters[num].divisor) ? counters[num].divisor : 1;
        if (v) *v = (uint16_t)((counter_val(num) / divisor) & 0xffff);
        break;
    }
    case 20: { int p = get_cali_value(); waits++; sysVar[0] = (uint16_t)keywait(p, KEYWAIT_NONCANCELABLE); break; }
    case 21: { int p = get_cali_value(); waits++; sysVar[0] = (uint16_t)keywait(p, KEYWAIT_CANCELABLE); break; }
    default: undeferr(); break;
    }
}

void Sys35Engine::Impl::cmd_zz(int sub) {
    switch (sub) {
    case 0: {
        int sw = get_cali_value();
        if (sw == 0) {
            sysVar[0] = 0;
            raise_exit();
        } else if (sw == 1) {
            while (!quit) sleep_ms(100);
        }
        break;
    }
    case 1: { uint16_t* v = cali_var(); if (v) *v = 1; break; }
    case 2: { int num = get_cali_value(); if (num > 0) svar_set(num, "Windows"); break; }
    case 3: { uint16_t* v = cali_var(); if (v) { v[0] = 1920; v[1] = 1080; v[2] = 32; } break; }
    case 4: { uint16_t* v = cali_var(); if (v) { v[0] = (uint16_t)world_w; v[1] = (uint16_t)world_h; v[2] = (uint16_t)world_depth; } break; }
    case 5: { uint16_t* v = cali_var(); if (v) { v[0] = (uint16_t)view_w; v[1] = (uint16_t)view_h; v[2] = 32; } break; }
    case 7: { uint16_t* v = cali_var(); if (v) *v = 65535; break; }
    case 8: { cali_var(); break; }
    case 9: { uint16_t* v = cali_var(); if (v) { v[0] = 1920; v[1] = 1080; v[2] = 32; } break; }
    case 10: { uint16_t* v = cali_var(); if (v) *v = 0; break; }
    case 13: { int num = get_cali_value(); if (num >= 0 && num < 8) font_type = num; break; }
    case 14: { int no = get_cali_value(); if (no > 0) svar_set(no, "xsys35_user"); break; }
    default:
        undeferr();
        break;
    }
}

void Sys35Engine::Impl::cmd_z(int sub) {
    switch (sub) {
    case 'C': {
        int m = get_cali_value(), n = get_cali_value();
        switch (m) {
        case 0: cg_vsp_pb = n; break;
        case 1: msg.font_color = n; break;
        case 2: sel.font_color = n; break;
        case 3: sel.frame_color = n; break;
        case 4: sel.bg_color = n; break;
        case 5: msg.frame_color = n; break;
        case 6: msg.bg_color = n; break;
        case 7: msg.hitany_color = n; break;
        case 10: sel.enclose_type = n; break;
        case 11: sel.selected_color = n; break;
        case 13: msg.bg_transparent = n; break;
        case 14: sel.bg_transparent = n; break;
        case 15: sel.default_element = n; break;
        default: break;
        }
        break;
    }
    case 'M': { int size = get_cali_value(); msg.font_size = std::min(size, 100); break; }
    case 'S': { int size = get_cali_value(); sel.font_size = size; break; }
    case 'B': { int weight = get_cali_value(); font_weight_bold = weight > 5 ? 1 : 0; break; }
    case 'H': { int sw = get_cali_value(); hankaku_mode = sw; break; }
    case 'W': {
        int sw = get_cali_value();
        if (sw < 256) {
            messagewait_enable = (sw & 0xff) > 1;
            messagewait_cancelled = false;
        } else {
            messagewait_time = sw & 0xff;
            messagewait_cancel = (sw & 0x200) != 0;
        }
        break;
    }
    case 'L': { int line = get_cali_value(); msg.line_increment = line; break; }
    case 'E': { int sw = get_cali_value(); sel.clear_msg = sw != 0; break; }
    case 'F': {
        int sw = get_cali_value();
        if (sw == 0) sel.resize_h = true;
        else if (sw == 1) sel.resize_h = false;
        else if (sw == 2) sel.resize_w = false;
        else if (sw == 3) sel.resize_w = true;
        break;
    }
    case 'D': cmd_zd(); break;
    case 'T': cmd_zt(sl_getc()); break;
    case 'U': { int sw = get_cali_value(); if (sw <= 2) encoding = sw; break; }
    case 'Z': cmd_zz(sl_getc()); break;
    case 'G': { cali_var(); break; }
    case 'I': { get_cali_value(); get_cali_value(); break; }
    case 'A': {
        int p1 = sl_getc();
        int p2 = get_cali_value();
        if (p1 == 0) text_deco_type = p2;
        else if (p1 == 1) text_deco_color = p2;
        else if (p1 == 2 || p1 == 3) msg.auto_page_change = p2 != 0;
        break;
    }
    case 'K': { get_cali_value(); get_cali_value(); sl_getstring(term_); break; }
    case 'R': {
        int num = get_cali_value();
        uint16_t* var = cali_var();
        if (var) {
            if (num == 0 || num == 1) *var = (uint16_t)num;
            else {
                uint32_t x = (uint32_t)(num * 1103515245u + 12345u);
                *var = (uint16_t)((x % (uint32_t)num) + 1);
            }
        }
        break;
    }
    default:
        undeferr();
        break;
    }
}

// ===========================================================================
// '/' prefixed commands
// ===========================================================================
void Sys35Engine::Impl::cmd_slash(int sub) {
    term_ = 0;
    switch (sub) {
    case 0x00: cmd_t(0x00); break;
    case 0x01: cmd_t(0x01); break;
    case 0x02: cmd_t(0x02); break;
    case 0x03: cmd_t(0x03); break;
    case 0x04: cmd_t(0x04); break;
    case 0x05: cmd_t(0x05); break;
    case 0x06: { uint16_t* v = cali_var(); if (v && *v < 65535) (*v)++; break; }
    case 0x07: { uint16_t* v = cali_var(); if (v && *v > 0) (*v)--; break; }
    case 0x08: cmd_t(0x08); break;
    case 0x09: cmd_t(0x09); break;
    case 0x0a: case 0x0b: case 0x0c: case 0x0d: case 0x0e: case 0x0f:
    case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15:
    case 0x16: case 0x17: case 0x18: case 0x19: case 0x1a: case 0x1b:
    case 0x1c: case 0x1d: case 0x1e: case 0x1f: case 0x20: case 0x21:
        cmd_2f(sub);
        break;
    case 0x22: cmd_h(false); break;
    case 0x23: {
        int x = get_cali_value(), y = get_cali_value();
        std::string fn = sl_getstring(0);
        for (char& c : fn) if (c == '\\') c = '/';
        std::vector<uint8_t> raw;
        sysVar[0] = 255;
        if (read_file_utf8(root + "/" + fn, raw)) {
            Sys35Cg cg;
            if (sys35_decode_cg(raw.data(), raw.size(), cg)) {
                std::lock_guard<std::mutex> lk(gfx_mu);
                if (cg.kind == Sys35Cg::Indexed && (cg_fflg & 4) && cg.fmt == 4)
                    set_palettes(cg.pal.data() + 10, 10, 236);
                if (cg_fflg & 1) draw_cg(cg, x, y, -1, false);
                sysVar[0] = 0;
            }
        }
        break;
    }
    case 0x24: cmd_l('E'); break;
    case 0x25: { get_cali_value(); sl_getstring(term_); sl_getstring(term_); break; }  // LXG
    case 0x26: cmd_m('I'); break;
    case 0x27: cmd_m('S'); break;
    case 0x28: cmd_m('T'); break;
    case 0x29: cmd_n('T'); break;
    case 0x2a: cmd_q('E'); break;
    case 0x2b: {
        int type = sl_getc();
        sl_getstring(0);
        sl_getstring(0);
        (void)type;
        break;
    }
    case 0x2c: cmd_f(); break;
    case 0x2d: case 0x2e: case 0x2f: case 0x30: case 0x31: case 0x32: case 0x33:
    case 0x34: case 0x35: case 0x36: case 0x37: case 0x38: case 0x39: case 0x3a:
    case 0x3b: case 0x3c: case 0x3d: case 0x3e: case 0x3f: case 0x40: case 0x41:
    case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47: case 0x48:
    case 0x49: case 0x4a: case 0x4b: case 0x4c:
        cmd_2f(sub);
        break;
    case 0x4d: { get_cali_value(); sl_getstring(0); break; }        // LXWT
    case 0x4e: { get_cali_value(); get_cali_value(); break; }      // LXWS
    case 0x4f: { get_cali_value(); get_cali_value(); break; }      // LXWE
    case 0x50: { get_cali_value(); sl_getc(); get_cali_value(); break; }   // LXWH
    case 0x51: { get_cali_value(); sl_getc(); get_cali_value(); break; }   // LXWHH
    case 0x52: case 0x53: case 0x54: case 0x55:
        cmd_2f(sub);
        break;
    case 0x56: { get_cali_value(); sl_getstring(0); sl_getstring(0); break; }  // LXF
    case 0x57: case 0x58: case 0x59: case 0x5a: case 0x5b: case 0x5c:
    case 0x5d: case 0x5e: case 0x5f: case 0x60: case 0x61: case 0x62:
    case 0x63: case 0x64: case 0x65: case 0x66: case 0x67: case 0x68:
    case 0x69: case 0x6a: case 0x6b: case 0x6c: case 0x6d: case 0x6e:
    case 0x6f: case 0x70: case 0x71: case 0x72: case 0x73: case 0x74:
    case 0x75: case 0x76: case 0x77: case 0x78: case 0x79: case 0x7a:
    case 0x7b: case 0x7c: case 0x7d: case 0x7e: case 0x7f: case 0x80:
    case 0x81: case 0x82: case 0x83: case 0x84: case 0x85: case 0x86:
    case 0x87: case 0x88: case 0x89: case 0x8a: case 0x8b: case 0x8c:
        cmd_2f(sub);
        break;
    default:
        undeferr();
        break;
    }
}

// 0x25 (/LXG) needs the ':' terminator semantics; handle it before generic l() call issue:
// (the generic path above decrements index so cmd_l('X') will read the 'G' itself)

// ===========================================================================
// 2F subsystem
// ===========================================================================
void Sys35Engine::Impl::cmd_2f60() {
    int type = (int)sl_getaddr();
    int fnum = (int)sl_getaddr();
    if (type < 0 || type >= (int)ain.dlls.size() || fnum < 0 || fnum >= (int)ain.dlls[type].fns.size()) {
        logf("[sys35] 2F60: no such DLL function type=%d fn=%d (dlls=%d)\n", type, fnum, (int)ain.dlls.size());
        return;
    }
    const auto& dll = ain.dlls[type];
    const auto& fn = dll.fns[fnum];
    {
        bool isSact = false;
        if (dll.name.size() == 4) {
            isSact = true;
            const char* b = "SACT";
            for (int i = 0; i < 4; i++)
                if (tolower((unsigned char)dll.name[i]) != tolower((unsigned char)b[i])) { isSact = false; break; }
        }
        if (isSact) {
            if (sact_call(*this, fnum, fn.name)) return;
            logf("[sys35] 2F60: SACT unknown function %s (%d)\n", fn.name.c_str(), fnum);
        }
    }
    // DLL modules (SACT / ShArray / ...) are not implemented in this build. To keep the
    // scenario stream in sync we still consume the call's arguments using the signature
    // recorded in System39.ain (0 = variable reference / result, 1|3|17 = cali value),
    // and zero out any result variables.
    static long long dll_calls = 0;
    if (dll_calls < 40) logf("[sys35] 2F60 stub: %s.%s(%d args)\n", dll.name.c_str(), fn.name.c_str(), (int)fn.argv.size());
    dll_calls++;
    for (uint32_t a : fn.argv) {
        if (a == 0) {
            uint16_t* v = cali_var();
            if (v) *v = 0;
        } else if (a == 1 || a == 3 || a == 17) {
            get_cali_value();
        } else {
            logf("[sys35] 2F60: unknown arg type %u for %s.%s; stop DLL stub\n", a, dll.name.c_str(), fn.name.c_str());
            return;
        }
    }
}

void Sys35Engine::Impl::cmd_2f(int sub) {
    auto cv = [&]() { return get_cali_value(); };
    switch (sub) {
    case 0x0a: {                                                    // wavLoad(ch, linknum): DR_WAVE linknum -> channel ch
        int ch = cv(), no = cv();
        auto snd = s39_wave_get(no);
        if (snd && audio && ch >= 0 && ch <= 128) audio->se_load(20000 + ch, snd);
        logf("[sys35] wavLoad ch=%d wave=%d -> %s\n", ch, no, snd ? "ok" : "missing");
        break;
    }
    case 0x0b: { int ch = cv(), loop = cv(); s39_wav_ch_play(ch, loop); break; }   // wavPlay
    case 0x0c: { int ch = cv(); s39_wav_ch_stop(ch); break; }                      // wavStop
    case 0x0d: { int ch = cv(); if (audio && ch >= 0 && ch <= 128) audio->se_unload(20000 + ch); break; }  // wavUnload
    case 0x0e: { int ch = cv(); uint16_t* v = cali_var(); if (v) *v = (audio && audio->se_is_playing(20000 + ch)) ? 1 : 0; break; }
    case 0x0f: {                                                    // wavFade(ch,time,vol,stop)
        int ch = cv(), time = cv(), vol = cv(), stop = cv();
        if (audio && vol == 0 && stop) audio->se_stop(20000 + ch, time);
        break;
    }
    case 0x10: { cv(); uint16_t* v = cali_var(); if (v) *v = 0; break; }
    case 0x11: { int ch = cv(); (void)ch; break; }
    case 0x12: { std::string s = sl_getstring(0); logf("[sys35] trace %s\n", s.c_str()); break; }
    case 0x13: cv(); cv(); cv(); cv(); break;
    case 0x14: break;
    case 0x15: { cv(); uint16_t* a = cali_var(); uint16_t* b = cali_var(); uint16_t* c = cali_var();
        if (a) *a = 0;
        if (b) *b = 0;
        if (c) *c = 0;
        break; }
    case 0x16: cv(); cv(); cv(); break;
    case 0x17: { uint16_t* a = cali_var(); uint16_t* b = cali_var(); uint16_t* c = cali_var();
        if (a) *a = 0;
        if (b) *b = 0;
        if (c) *c = 0;
        break; }
    case 0x18: cv(); cv(); cv(); cv(); cv(); break;
    case 0x19: { cv(); uint16_t* v = cali_var(); if (v) *v = 0; break; }
    case 0x1a: cv(); break;
    case 0x1b: cv(); cv(); cv(); cv(); break;
    case 0x1c: { uint16_t* v = cali_var(); if (v) *v = 0; break; }
    case 0x1d: break;
    case 0x1e: { int link = cv(), loop = cv(); if (link > 0) s39_pcm_play(link, loop); break; }  // sndPlay
    case 0x1f: s39_pcm_stop(0); break;                                                            // sndStop
    case 0x20: { uint16_t* v = cali_var(); if (v) *v = (uint16_t)s39_pcm_pos(); break; }          // sndIsPlay (position ms)
    case 0x21: { std::string s = sl_getstring(0); sys_add_msg(s); break; }
    case 0x2d: cv(); cv(); break;                                   // wavWaitTime
    case 0x2e: { int ch = cv(); uint16_t* v = cali_var(); if (v) *v = (uint16_t)(audio ? audio->se_pos_ms(20000 + ch) : 0); break; }  // wavGetPlayPos
    case 0x2f: {                                                    // wavWaitEnd
        int ch = cv();
        if (audio && !auto_click_on()) {
            long long guard = now_ms() + 5000;
            while (audio->se_is_playing(20000 + ch) && !quit && now_ms() < guard) sleep_ms(4);
        }
        break;
    }
    case 0x30: { int ch = cv(); uint16_t* v = cali_var(); if (v) *v = (uint16_t)(audio ? audio->se_len_ms(20000 + ch) : 0); break; }  // wavGetWavTime
    case 0x31: { int page = sl_getw(); int addr = sl_getaddr(); sel_set_callback(1, page, addr); break; }
    case 0x32: { int page = sl_getw(); int addr = sl_getaddr(); sel_set_callback(2, page, addr); break; }
    case 0x33: sel_set_callback(1, 0, 0); break;
    case 0x34: sel_set_callback(2, 0, 0); break;
    case 0x35: cv(); cv(); break;
    case 0x36: {
        int dx = cv(), dy = cv(), dw = cv(), dh = cv();
        int sx = cv(), sy = cv(), sw = cv(), sh = cv();
        cv();
        std::lock_guard<std::mutex> lk(gfx_mu);
        gfx_scaled_copy(sx, sy, sw, sh, dx, dy, dw, dh, 0);
        break;
    }
    case 0x37: cv(); cv(); cv(); cv(); cv(); break;
    case 0x38: break;
    case 0x39: { uint16_t* a = cali_var(); uint16_t* b = cali_var(); if (a) *a = 0; if (b) *b = 0; break; }
    case 0x3a: { uint16_t* v = cali_var(); if (v) *v = (uint16_t)sel.font_size; break; }
    case 0x3b: { uint16_t* v = cali_var(); if (v) *v = (uint16_t)msg.font_size; break; }
    case 0x3c: { int n = cv(); int pos = cv(); uint16_t* v = cali_var(); if (v) *v = (uint16_t)svar_chartype(n, pos); break; }
    case 0x3d: { int n = cv(); uint16_t* v = cali_var(); if (v) *v = (uint16_t)svar_width(n); break; }
    case 0x3e: case 0x3f: break;
    case 0x40: {
        uint16_t* ary = cali_var();
        int cnt = cv(), num = cv();
        uint16_t* res = cali_var();
        int hits = 0;
        if (ary) for (int i = 0; i < cnt; i++) if (ary[i] == (uint16_t)num) hits++;
        if (res) *res = (uint16_t)hits;
        break;
    }
    case 0x41: {
        uint16_t* ary = cali_var();
        int numof = cv(), num = cv(), trans = cv(), maxtrans = cv();
        uint16_t* res = cali_var();
        int hits = 0;
        if (ary) for (int i = 0; i < numof; i++) {
            if (ary[i] == (uint16_t)num) { ary[i] = (uint16_t)trans; hits++; if (hits >= maxtrans) break; }
        }
        if (res) *res = (uint16_t)hits;
        break;
    }
    case 0x42: for (int i = 0; i < 9; i++) cv(); break;
    case 0x43: {
        int x = cv(), y = cv(), len = cv(), color = cv();
        std::lock_guard<std::mutex> lk(gfx_mu);
        int r = len / 2;
        for (int yy = -r; yy <= r; yy++) {
            int span = (int)sqrt((double)(r * r - yy * yy));
            gfx_fill_rect(x + r - span, y + r + yy, 2 * span + 1, 1, (uint8_t)color);
        }
        break;
    }
    case 0x45: { int page = sl_getw(); int addr = sl_getaddr(); (void)page; (void)addr; break; }
    case 0x46: break;
    case 0x47: {
        // new ]: call init callback
        static int init_page = 0, init_addr = 0;
        // values are set by 0x45; we don't persist them across calls -> no-op
        (void)init_page; (void)init_addr;
        break;
    }
    case 0x48: sl_getstring(0); break;
    case 0x49: sl_getstring(0); sl_getstring(0); break;
    case 0x4a: cv(); break;
    case 0x4b: { uint16_t* v = cali_var(); if (v) *v = (uint16_t)cursor_move_time; break; }
    case 0x4c: for (int i = 0; i < 6; i++) cv(); break;
    case 0x52: { int num = cv(); if (num > 0) svar_set(num, "Windows"); break; }
    case 0x53: { int flag = cv(); patch_ec = flag == 1; break; }
    case 0x54: { clip_x = cv(); clip_y = cv(); clip_w = cv(); clip_h = cv(); break; }
    case 0x55: {
        uint16_t* dx = cali_var(); uint16_t* dy = cali_var();
        uint16_t* sx = cali_var(); uint16_t* sy = cali_var();
        uint16_t* w = cali_var(); uint16_t* h = cali_var();
        if (dx && dy && w && h) {
            int rx0 = *dx, ry0 = *dy, rw = *w, rh = *h;
            int x0 = std::max(rx0, clip_x), y0 = std::max(ry0, clip_y);
            int x1 = std::min(rx0 + rw, clip_x + clip_w), y1 = std::min(ry0 + rh, clip_y + clip_h);
            if (x1 <= x0 || y1 <= y0) { *w = 0; *h = 0; }
            else {
                if (sx) *sx = (uint16_t)(*sx + (x0 - rx0));
                if (sy) *sy = (uint16_t)(*sy + (y0 - ry0));
                *dx = (uint16_t)x0; *dy = (uint16_t)y0;
                *w = (uint16_t)(x1 - x0); *h = (uint16_t)(y1 - y0);
            }
        }
        break;
    }
    case 0x57: { sl_getstring(0); cv(); cv(); uint16_t* v = cali_var(); if (v) *v = 65535; break; }
    case 0x58: { cv(); uint16_t* v = cali_var(); if (v) *v = 0; break; }
    case 0x59: { cv(); uint16_t* v = cali_var(); if (v) *v = 0; break; }
    case 0x5a: sl_getstring(0); break;
    case 0x5b: cv(); break;
    case 0x5c: for (int i = 0; i < 7; i++) cv(); break;
    case 0x5d: for (int i = 0; i < 2; i++) cv(); break;
    case 0x5e: { int x = cv(), y = cv(); cv(); cv(); set_view_area(x, y, view_w, view_h); break; }
    case 0x5f: cv(); break;
    case 0x60: cmd_2f60(); break;
    case 0x61: cv(); cv(); break;
    case 0x62: break;
    case 0x63: { uint16_t* v = cali_var(); if (v) *v = (uint16_t)sel.last_selected; break; }
    case 0x64: case 0x65: {
        int type = cv(), num = cv();
        uint16_t* v = cali_var();
        int t = -1;
        switch (type) {
        case 0: t = DR_DATA; break; case 1: t = DR_CG; break; case 2: t = DR_MIDI; break;
        case 3: t = DR_SCO; break; case 4: t = DR_WAVE; break; case 5: t = DR_RSC; break;
        default: break;
        }
        if (v) *v = (t >= 0 && ald_open[t] && ald[t].exists(num - 1)) ? 1 : 0;
        break;
    }
    case 0x66: {
        int num = cv();
        int page = sl_getw();
        int addr = sl_getaddr();
        if (num >= 0 && num < (int)fnctbl_page.size()) { fnctbl_page[num] = page; fnctbl_index[num] = addr; }
        break;
    }
    case 0x67: {
        int num = cv(), strnum = cv();
        uint16_t* v = cali_var();
        bool found = false;
        const std::string& name = svar_c(strnum);
        for (auto& f : ain.fnc) {
            if (f.name == name) {
                if (num >= 0 && num < (int)fnctbl_page.size()) { fnctbl_page[num] = f.page; fnctbl_index[num] = (int)f.index; }
                found = true;
                break;
            }
        }
        if (v) *v = found ? 1 : 0;
        break;
    }
    case 0x68: { int num = cv(); if (num >= 0 && num < (int)fnctbl_page.size()) { fnctbl_page[num] = 0; fnctbl_index[num] = 0; } break; }
    case 0x69: {
        int num = cv();
        if (num < 0 || num >= (int)fnctbl_page.size()) break;
        if (fnctbl_page[num] == 0 && fnctbl_index[num] == 0) break;
        sl_call_far2(fnctbl_page[num] - 1, fnctbl_index[num]);
        break;
    }
    case 0x6a: { fnc_return_value = cv(); break; }
    case 0x6b: { uint16_t* v = cali_var(); if (v) *v = (uint16_t)fnc_return_value; break; }
    case 0x6c: { int flag = cv(); is_msg_out = flag != 0; break; }
    case 0x6d: { cv(); uint16_t* v = cali_var(); if (v) *v = 255; break; }
    case 0x6e: cv(); break;
    case 0x6f: cv(); cv(); cv(); cv(); break;
    case 0x70: { int flag = cv(); patch_emen = flag == 1; break; }
    case 0x71: cv(); break;
    case 0x72: { cali_var(); break; }
    case 0x73: { uint16_t* v = cali_var(); if (v) *v = 0; break; }
    case 0x74: { sl_getstring(0); uint16_t* v = cali_var(); if (v) *v = 0; break; }
    case 0x75: { int n = cv(); sel_reduce(n); break; }
    case 0x76: { uint16_t* v = cali_var(); if (v) *v = (uint16_t)sel.elm.size(); break; }
    case 0x77: {
        int strnum = cv(), selnum = cv();
        if (selnum >= 1 && selnum <= (int)sel.elm.size()) svar_set(strnum, sel.elm[selnum - 1]);
        break;
    }
    case 0x78: { int n = cv(); int flag = cv(); sel_goto(n, flag); break; }
    case 0x79: { int n = cv(); int flag = cv(); sel_returengoto(n, flag); break; }
    case 0x7a: case 0x7b: break;
    case 0x7c: {
        int index = (int)sl_getaddr();
        if (index >= 0 && index < (int)ain.msgs.size()) sys_add_msg(ain.msgs[index]);
        else logf("[sys35] 2F7C message id out of bounds %d (msgs=%d)\n", index, (int)ain.msgs.size());
        break;
    }
    case 0x7d: { int index = (int)sl_getaddr(); cmd_h(true); (void)index; break; }
    case 0x7e: { int index = (int)sl_getaddr(); cmd_h(false); (void)index; break; }
    case 0x7f: { int index = (int)sl_getaddr(); int p1 = cv(); (void)index; sys_add_msg(svar_c(p1)); break; }
    case 0x80: {
        int page = sl_getw();
        int index = (int)sl_getaddr();
        sl_set_data_table(page - 1, index);
        break;
    }
    case 0x81: {
        uint16_t* var = cali_var();
        int numof = cv();
        if (var) for (int i = 0; i < numof; i++) {
            size_t p = datatbl_pos + (size_t)i * 2;
            if (p + 1 < datatbl.size()) var[i] = rd16le(datatbl.data() + p);
        }
        datatbl_pos += (size_t)numof * 2;
        break;
    }
    case 0x82: {
        int strnum = cv(), numof = cv();
        for (int i = 0; i < numof; i++) {
            std::string s;
            while (datatbl_pos < datatbl.size() && datatbl[datatbl_pos]) s.push_back((char)datatbl[datatbl_pos++]);
            if (datatbl_pos < datatbl.size()) datatbl_pos++;
            svar_set(strnum + i, s);
        }
        break;
    }
    case 0x83: { int numof = cv(); datatbl_pos += (size_t)numof * 2; break; }
    case 0x84: {
        int numof = cv();
        for (int i = 0; i < numof; i++) {
            while (datatbl_pos < datatbl.size() && datatbl[datatbl_pos]) datatbl_pos++;
            if (datatbl_pos < datatbl.size()) datatbl_pos++;
        }
        break;
    }
    case 0x85: { uint16_t* v = cali_var(); if (v) *v = (uint16_t)ain.vars.size(); break; }
    case 0x86: { int flag = cv(); patch_g0 = flag == 1; break; }
    case 0x87: {
        cv(); cv(); int res = cv();
        uint16_t* v = cali_var();
        svar_set(res, "*regReadString*");
        if (v) *v = 1;
        break;
    }
    case 0x88: {
        int strnum = cv();
        uint16_t* v = cali_var();
        std::string fn = svar_c(strnum);
        bool exists = fn == "*regReadString*" || path_exists_utf8(root + "/" + fn);
        if (v) *v = exists ? 1 : 0;
        break;
    }
    case 0x89: { cv(); cv(); cv(); uint16_t* v = cali_var(); if (v) *v = 0; break; }
    case 0x8a: { sl_getconststring(); sl_getconststring(); break; }
    case 0x8b: {
        sl_getconststring(); cv(); cv(); sl_getconststring();
        uint16_t* v = cali_var();
        if (v) *v = 1;
        break;
    }
    case 0x8c:
        logf("[sys35] sysReset requested\n");
        restart = true;
        raise_exit();
        break;
    default:
        undeferr();
        break;
    }
}

}  // namespace vgemu
