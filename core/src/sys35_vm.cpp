// VGEmu core — sys35 S380 command dispatch (part 1: main dispatcher + A-T commands).
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "vgemu/sys35.h"
#include "vgemu/sys35_impl.h"

namespace vgemu {
using namespace s35;

void Sys35Engine::Impl::undeferr() {
    unknown++;
    if (unknown <= 100) {
        char buf[64];
        snprintf(buf, sizeof(buf), "undefined command %02x at %d:%x", sl_getc_at(sl_index - 1), sl_page, sl_index - 1);
        last_cmd = buf;
        logf("[sys35] %s\n", buf);
    }
    if (unknown > 20000) fatal("too many undefined commands");
}

void Sys35Engine::Impl::command_message(int c0) {
    std::string buf;
    buf.reserve(256);
    if (encoding != 1 && (c0 == 0x20 || (c0 >= 0xC2 && c0 <= 0xF4))) {
        // Try UTF-8 first (some Chinese patches mix UTF-8 strings into the scenario).
        // Scan a full valid UTF-8 prefix ending at a command byte.
        int n = (int)sco.size();
        int p = sl_index;
        std::string u8;
        u8.push_back((char)c0);
        bool ok = true, nonascii = false;
        while (ok && p < n) {
            int b = sl_getc_at(p);
            if (b < 0x80) {
                if (b == 0x20) { u8.push_back(' '); p++; continue; }
                break;
            }
            int need = 0;
            if (b >= 0xC2 && b <= 0xDF) need = 1;
            else if (b >= 0xE0 && b <= 0xEF) need = 2;
            else if (b >= 0xF0 && b <= 0xF4) need = 3;
            else { ok = false; break; }
            if (p + need >= n) { ok = false; break; }
            for (int k = 1; k <= need; k++) {
                int t = sl_getc_at(p + k);
                if (t < 0x80 || t > 0xBF) { ok = false; break; }
            }
            if (!ok) break;
            nonascii = true;
            for (int k = 0; k <= need; k++) u8.push_back((char)sl_getc_at(p + k));
            p += need + 1;
        }
        if (ok && nonascii && is_valid_utf8(u8)) {
            sl_index = p;
            sys_add_msg(u8);
            return;
        }
    }
    while (c0 == 0x20 || c0 >= 0x80) {
        if (encoding == 1) {
            buf.push_back((char)c0);
        } else if (c0 == 0x20) {
            buf.push_back(' ');
        } else if (c0 >= 0xa0) {
            // Chinese patches store inline text as GBK: any byte 0xA1..0xFE is a lead byte
            // followed by a trail (0x40..0xFE). Consume the trail as a pair; otherwise an
            // ASCII-range trail (e.g. 0x7E/0x35/0x3F) would be mistaken for a command.
            int nx = sl_getc_at(sl_index);
            buf.push_back((char)c0);
            if (nx >= 0x40 && nx <= 0xfe && nx != 0x7f) buf.push_back((char)sl_getc());
        } else {
            buf.push_back((char)c0);
            buf.push_back((char)sl_getc());
        }
        c0 = sl_getc();
        if (quit) return;
    }
    sl_ungetc();
    if (!buf.empty()) sys_add_msg(buf);
}

void Sys35Engine::Impl::cmd_letvar(int type) {
    uint16_t* v = get_var(sl_getc(), nullptr);
    int val = get_cali_value();
    if (!v) { logf("[sys35] letVar: null variable\n"); return; }
    uint32_t result;
    switch (type) {
    case '!': *v = (uint16_t)val; break;
    case 0x10: result = (uint32_t)*v + (uint32_t)val; *v = result > 0xffff ? 0xffff : (uint16_t)result; break;
    case 0x11: *v = (uint16_t)(*v > val ? *v - val : 0); break;
    case 0x12: result = (uint32_t)*v * (uint32_t)val; *v = result > 0xffff ? 0xffff : (uint16_t)result; break;
    case 0x13: *v = val ? (uint16_t)(*v / val) : 0; break;
    case 0x14: *v = val ? (uint16_t)(*v % val) : 0; break;
    case 0x15: *v = (uint16_t)(*v & val); break;
    case 0x16: *v = (uint16_t)(*v | val); break;
    case 0x17: *v = (uint16_t)(*v ^ val); break;
    default: break;
    }
}

void Sys35Engine::Impl::cmd_data_table_addr() {
    int index = sl_getaddr();
    int offset = get_cali_value();
    if (offset) index = sl_getd_at(index + 4 * (offset - 1));
    if (!sl_set_data_table(sl_page, index)) logf("[sys35] data table address set failed (%d,%x)\n", sl_page, index);
}

void Sys35Engine::Impl::cmd_loop_start() {
    int p1 = sl_getc();
    if (p1 == 0) { sl_getc(); sl_getc(); }
    else if (p1 != 1) { undeferr(); }
    int exitadr = sl_getaddr();
    uint16_t* var = cali_var();
    int limit = get_cali_value();
    int direction = get_cali_value();
    int step = get_cali_value();
    if (!var) return;
    int value = *var;
    if (direction == 0) {
        if (p1 == 1) value -= step;
        if (value < limit) {
            if (p1 == 0) value -= step;
            sl_jmp_near(exitadr);
            *var = (uint16_t)(value < 0 ? 0 : value);
            return;
        }
    } else if (direction == 1) {
        if (p1 == 1) value += step;
        if (value > limit) {
            sl_jmp_near(exitadr);
            *var = (uint16_t)value;
            return;
        }
    } else {
        undeferr();
    }
    *var = (uint16_t)value;
}

void Sys35Engine::Impl::cmd_a() {
    waits++;
    hit_any_key();
    msg_next_page(true);
}

// ===========================================================================
// exec_command
// ===========================================================================
void Sys35Engine::Impl::exec_command() {
    if (quit) return;
    o->exec_count_++;
    int c0 = sl_getc();
    if (quit) return;
    hist[hist_n & 16383] = HistEnt{sl_page, sl_index - 1, c0};
    hist_n++;
    if (o->exec_count_ > 200000000LL) { fatal("command budget exhausted"); return; }
    if ((o->exec_count_ & 0xFFFF) == 0) sync_stats();

    if (c0 == 0x20 || c0 >= 0x80) { command_message(c0); return; }
    if (log_enabled && o->log_enabled_ && (o->exec_count_ < 4000 || (o->exec_count_ & 0xFFF) == 0)) {
        char b[64];
        snprintf(b, sizeof(b), "%03d:%05x cmd %02x", sl_page, sl_index - 1, c0);
        last_cmd = b;
    }
    switch (c0) {
    case 0:
        break;
    case '!': case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15: case 0x16: case 0x17:
        cmd_letvar(c0);
        break;
    case '#':
        cmd_data_table_addr();
        break;
    case '$':
        if (sel.in_setting) {
            sel_fix_element();
            sel.in_setting = false;
        } else {
            sel_add_ret_value(sl_getaddr());
            sel.in_setting = true;
        }
        break;
    case '%': {
        int page = get_cali_value();
        if (page == 0) sl_ret_far();
        else sl_call_far(page);
        break;
    }
    case '&': {
        int page = get_cali_value();
        sl_jmp_far(page);
        break;
    }
    case '@':
        sl_jmp_near(sl_getaddr());
        break;
    case '<':
        cmd_loop_start();
        break;
    case '>':
        sl_jmp_near(sl_getaddr());
        break;
    case '/':
        cmd_slash(sl_getc());
        break;
    case 'A':
        cmd_a();
        break;
    case 'B':
        cmd_b(sl_getc());
        break;
    case 'C':
        cmd_c(sl_getc());
        break;
    case 'D':
        cmd_d(sl_getc());
        break;
    case 'E':
        cmd_e(sl_getc());
        break;
    case 'F':
        cmd_f();
        break;
    case 'G':
        cmd_g(sl_getc());
        break;
    case 'H':
        cmd_h(true);
        break;
    case 'I':
        cmd_i(sl_getc());
        break;
    case 'J':
        cmd_j(sl_getc());
        break;
    case 'K':
        cmd_k(sl_getc());
        break;
    case 'L':
        term_ = ':';
        cmd_l(sl_getc());
        break;
    case 'M':
        term_ = ':';
        cmd_m(sl_getc());
        break;
    case 'N':
        term_ = ':';
        cmd_n(sl_getc());
        break;
    case 'O':
        break;  // no-op
    case 'P':
        cmd_p(sl_getc());
        break;
    case 'Q':
        term_ = ':';
        cmd_q(sl_getc());
        break;
    case 'R':
        msg_next_line();
        break;
    case 'S':
        cmd_s(sl_getc());
        break;
    case 'T':
        cmd_t(0x100);
        break;
    case 'U':
        cmd_u(sl_getc());
        break;
    case 'V':
        cmd_v(sl_getc());
        break;
    case 'W':
        cmd_w(sl_getc());
        break;
    case 'X': {
        int num = get_cali_value();
        sys_add_msg(svar_c(num));
        break;
    }
    case 'Y':
        cmd_y();
        break;
    case 'Z':
        cmd_z(sl_getc());
        break;
    case '\\': {
        int index = sl_getaddr();
        if (index == 0) sl_ret_near();
        else sl_call_near(index);
        break;
    }
    case ']':
        sel_select();
        break;
    case '{': {
        int cond = get_cali_value();
        int index = sl_getaddr();
        if (!cond) sl_jmp_near(index);
        break;
    }
    case '~': {
        int page = sl_getw();
        if (page == 0x0000) {
            fnc_return_value = get_cali_value();
            sl_ret_far();
        } else if (page == 0xffff) {
            uint16_t* v = cali_var();
            if (v) *v = (uint16_t)fnc_return_value;
        } else {
            int addr = sl_getaddr();
            sl_call_far2(page - 1, addr);
        }
        break;
    }
    default:
        undeferr();
        break;
    }
}

// ===========================================================================
// B commands
// ===========================================================================
void Sys35Engine::Impl::cmd_b(int sub) {
    switch (sub) {
    case 0: {
        int num = get_cali_value();
        if (num == 0) msg_next_page(true);
        else if (num == 1) msg_next_page(false);
        break;
    }
    case 1: {
        int num = get_cali_value(), X1 = get_cali_value(), Y1 = get_cali_value();
        int X2 = get_cali_value(), Y2 = get_cali_value(), V = get_cali_value();
        if (num < 0 || num >= 8) return;
        sel.wininfo[num].x = X1; sel.wininfo[num].y = Y1;
        sel.wininfo[num].width = X2; sel.wininfo[num].height = Y2;
        sel.wininfo[num].save = V != 0;
        break;
    }
    case 2: {
        int num = get_cali_value(), W = get_cali_value(), C1 = get_cali_value();
        int C2 = get_cali_value(), C3 = get_cali_value(), dot = get_cali_value();
        if (num < 0 || num >= 8) return;
        sel.winno = num;
        sel.frame_type = W; sel.frame_cg_top = C1; sel.frame_cg_mid = C2; sel.frame_cg_bot = C3;
        sel.frame_dot = W == 0 ? 0 : (W == 1 ? 8 : dot);
        break;
    }
    case 3: {
        int num = get_cali_value(), X1 = get_cali_value(), Y1 = get_cali_value();
        int X2 = get_cali_value(), Y2 = get_cali_value(), V = get_cali_value();
        if (num < 0 || num >= 8) return;
        msg.wininfo[num].x = X1; msg.wininfo[num].y = Y1;
        msg.wininfo[num].width = X2; msg.wininfo[num].height = Y2;
        msg.wininfo[num].save = V != 0;
        break;
    }
    case 4: {
        int num = get_cali_value(), W = get_cali_value(), C1 = get_cali_value();
        int C2 = get_cali_value(), N = get_cali_value(), M = get_cali_value();
        if (num < 0 || num >= 8) return;
        msg.winno = num;
        msg_open_window(W, C1, C2, N, M);
        break;
    }
    case 10: {
        uint16_t* xv = cali_var();
        uint16_t* yv = cali_var();
        int x, y; msg_get_location(&x, &y);
        if (xv) *xv = (uint16_t)x;
        if (yv) *yv = (uint16_t)y;
        break;
    }
    case 11: {
        uint16_t* sv = cali_var();
        uint16_t* mv = cali_var();
        if (sv) *sv = (uint16_t)sel.winno;
        if (mv) *mv = (uint16_t)msg.winno;
        break;
    }
    case 12: {
        uint16_t* v = cali_var(); if (v) *v = (uint16_t)sel.elm.size(); break;
    }
    case 13: {
        uint16_t* v = cali_var(); if (v) *v = (uint16_t)sel.max_elem_len; break;
    }
    case 14: {
        uint16_t* v = cali_var();
        int mx = 0;
        for (auto& e : sel.elm) mx = std::max(mx, (int)e.size());
        if (v) *v = (uint16_t)mx;
        break;
    }
    case 21: { get_cali_value(); uint16_t* x = cali_var(); uint16_t* y = cali_var();
        WinInfo& wi = sel.wininfo[sel.winno & 7];
        if (x) *x = (uint16_t)wi.x;
        if (y) *y = (uint16_t)wi.y;
        break; }
    case 22: { get_cali_value(); uint16_t* x = cali_var(); uint16_t* y = cali_var();
        WinInfo& wi = sel.wininfo[sel.winno & 7];
        if (x) *x = (uint16_t)wi.width;
        if (y) *y = (uint16_t)wi.height;
        break; }
    case 23: { get_cali_value(); uint16_t* x = cali_var(); uint16_t* y = cali_var();
        WinInfo& wi = msg.wininfo[msg.winno & 7];
        if (x) *x = (uint16_t)wi.x;
        if (y) *y = (uint16_t)wi.y;
        break; }
    case 24: { get_cali_value(); uint16_t* x = cali_var(); uint16_t* y = cali_var();
        WinInfo& wi = msg.wininfo[msg.winno & 7];
        if (x) *x = (uint16_t)wi.width;
        if (y) *y = (uint16_t)wi.height;
        break; }
    case 31: { int no = get_cali_value(); uint16_t* x = cali_var(); uint16_t* y = cali_var();
        if (no < 0 || no >= 8) break;
        if (x) *x = (uint16_t)sel.wininfo[no].x;
        if (y) *y = (uint16_t)sel.wininfo[no].y;
        break; }
    case 32: { int no = get_cali_value(); uint16_t* x = cali_var(); uint16_t* y = cali_var();
        if (no < 0 || no >= 8) break;
        if (x) *x = (uint16_t)sel.wininfo[no].width;
        if (y) *y = (uint16_t)sel.wininfo[no].height;
        break; }
    case 33: { int no = get_cali_value(); uint16_t* x = cali_var(); uint16_t* y = cali_var();
        if (no < 0 || no >= 8) break;
        if (x) *x = (uint16_t)msg.wininfo[no].x;
        if (y) *y = (uint16_t)msg.wininfo[no].y;
        break; }
    case 34: { int no = get_cali_value(); uint16_t* x = cali_var(); uint16_t* y = cali_var();
        if (no < 0 || no >= 8) break;
        if (x) *x = (uint16_t)msg.wininfo[no].width;
        if (y) *y = (uint16_t)msg.wininfo[no].height;
        break; }
    default:
        undeferr();
        break;
    }
}

// ===========================================================================
// C commands (graphics)
// ===========================================================================
void Sys35Engine::Impl::cmd_c(int sub) {
    std::lock_guard<std::mutex> lk(gfx_mu);
    switch (sub) {
    case 'B': {  // CB rect border
        int x = get_cali_value(), y = get_cali_value(), w = get_cali_value(), h = get_cali_value(), c = get_cali_value();
        gfx_draw_rect(x, y, w, h, (uint8_t)c);
        break;
    }
    case 'C': {  // CC copy
        int sx = get_cali_value(), sy = get_cali_value(), w = get_cali_value(), h = get_cali_value();
        int dx = get_cali_value(), dy = get_cali_value();
        gfx_copy_area(sx, sy, w, h, dx, dy);
        break;
    }
    case 'D': {  // CD sprite effect copy
        int sx = get_cali_value(), sy = get_cali_value(), w = get_cali_value(), h = get_cali_value();
        int dx = get_cali_value(), dy = get_cali_value();
        int effect = get_cali_value(), opt = get_cali_value(), waitf = get_cali_value(), color = get_cali_value();
        gfx_copy_area_sp(sx, sy, w, h, dx, dy, color);
        if (waitf == 1) sysVar[0] = (uint16_t)waitcancel_key;
        if (effect != 0 && effect != 1) logf("[sys35] CD effect %d approximated\n", effect);
        (void)opt;
        break;
    }
    case 'E': {  // CE copy with effect
        int sx = get_cali_value(), sy = get_cali_value(), w = get_cali_value(), h = get_cali_value();
        int dx = get_cali_value(), dy = get_cali_value();
        int effect = get_cali_value(), opt = get_cali_value(), waitf = get_cali_value();
        if (effect <= 1) gfx_copy_area(sx, sy, w, h, dx, dy);
        else gfx_copy_area_sp(sx, sy, w, h, dx, dy, opt);
        if (waitf == 1) sysVar[0] = (uint16_t)waitcancel_key;
        break;
    }
    case 'F': {  // CF fill
        int x = get_cali_value(), y = get_cali_value(), w = get_cali_value(), h = get_cali_value(), c = get_cali_value();
        gfx_fill_rect(x, y, w, h, (uint8_t)c);
        break;
    }
    case 'K': {  // CK color ops
        int no = sl_getc();
        int x = get_cali_value(), y = get_cali_value(), w = get_cali_value(), h = get_cali_value();
        int d1 = get_cali_value(), d2 = get_cali_value(), d3 = get_cali_value(), d4 = get_cali_value();
        (void)d4;
        if (no == 1) gfx_wrap_color(x, y, w, h, (uint8_t)d1, d2);
        else if (no == 3) gfx_change_color_area(x, y, w, h, d1, d2, d3);
        break;
    }
    case 'L': {  // CL line
        int x0 = get_cali_value(), y0 = get_cali_value(), x1 = get_cali_value(), y1 = get_cali_value(), c = get_cali_value();
        gfx_draw_line(x0, y0, x1, y1, (uint8_t)c);
        break;
    }
    case 'M': {  // CM scaled copy
        int sx = get_cali_value(), sy = get_cali_value(), sw = get_cali_value(), sh = get_cali_value();
        int dx = get_cali_value(), dy = get_cali_value(), dw = get_cali_value(), dh = get_cali_value();
        int mirror = get_cali_value();
        gfx_scaled_copy(sx, sy, sw, sh, dx, dy, dw, dh, mirror);
        break;
    }
    case 'P': {  // CP flood fill
        int x = get_cali_value(), y = get_cali_value(), c = get_cali_value();
        gfx_flood_fill(x, y, (uint8_t)c);
        break;
    }
    case 'S': {  // CS sprite copy
        int sx = get_cali_value(), sy = get_cali_value(), w = get_cali_value(), h = get_cali_value();
        int dx = get_cali_value(), dy = get_cali_value(), sp = get_cali_value();
        gfx_copy_area_sp(sx, sy, w, h, dx, dy, sp);
        break;
    }
    case 'T': {  // CT alpha get pixel (8bpp: no-op in reference)
        uint16_t* v = cali_var();
        int x = get_cali_value(), y = get_cali_value();
        if (v && world_depth == 8) *v = get_pixel(x, y);
        break;
    }
    case 'U': case 'V': case 'Y': case 'Z': {
        int n = (sub == 'U' || sub == 'V' || sub == 'Z') ? 6 : 5;
        for (int i = 0; i < n; i++) get_cali_value();
        break;
    }
    case 'X': {  // CX color/shadow copy
        int mode = get_cali_value(), sx = get_cali_value(), sy = get_cali_value(), w = get_cali_value(), h = get_cali_value();
        int dx = get_cali_value(), dy = get_cali_value(), col = get_cali_value();
        if (mode == 0) gfx_copy_area(sx, sy, w, h, dx, dy);
        else if (mode == 1) gfx_copy_area_sp(sx, sy, w, h, dx, dy, col);
        break;
    }
    default:
        undeferr();
        break;
    }
}

// ===========================================================================
// D commands (variable pages)
// ===========================================================================
void Sys35Engine::Impl::cmd_d(int sub) {
    switch (sub) {
    case 'C': {
        int page = get_cali_value(), maxindex = get_cali_value(), save = get_cali_value();
        if (!allocate_page(page, maxindex + 1, save != 0)) logf("[sys35] array allocation failed page=%d size=%d\n", page, maxindex);
        break;
    }
    case 'I': {
        int page = get_cali_value();
        uint16_t* use = cali_var();
        uint16_t* size = cali_var();
        uint16_t u = 0, s = 0;
        get_page_status(page, &u, &s);
        if (use) *use = u;
        if (size) *size = s;
        break;
    }
    case 'S': {
        uint16_t* point = cali_var();
        VarRef data;
        cali_array(&data);
        int offset = get_cali_value();
        int page = get_cali_value();
        if (!bind_array(data.var, point, offset, page)) logf("[sys35] DS array bind failed\n");
        break;
    }
    case 'R': {
        VarRef data;
        cali_array(&data);
        if (data.var >= 0 && data.var < SYSVAR_MAX) attrs[data.var].page = 0;
        break;
    }
    case 'F': {
        VarRef data;
        cali_array(&data);
        int cnt = get_cali_value();
        int value = get_cali_value();
        if (data.page) {
            int maxlen = slice_size(&data);
            if (cnt > maxlen) cnt = maxlen;
        }
        uint16_t* p = resolve_ref(&data);
        if (p) for (int i = 0; i < cnt; i++) p[i] = (uint16_t)value;
        break;
    }
    default:
        undeferr();
        break;
    }
}

// ===========================================================================
// E commands (effect table)
// ===========================================================================
void Sys35Engine::Impl::cmd_e(int sub) {
    switch (sub) {
    case 'S': {
        int num = get_cali_value(), pal = get_cali_value();
        int x = get_cali_value(), y = get_cali_value(), w = get_cali_value(), h = get_cali_value();
        if (num >= 1 && num <= 100) {
            EItem& e = etbl[num - 1];
            e.x = x; e.y = y; e.w = w; e.h = h; e.pal = pal;
        }
        break;
    }
    case 'C': {
        int num = get_cali_value();
        int adj = patch_ec ? 0 : -1;
        std::lock_guard<std::mutex> lk(gfx_mu);
        if (num == 0) {
            gfx_fill_rect(view_x, view_y, view_w + adj, view_h + adj, 0);
        } else if (num >= 1 && num <= 100) {
            EItem& e = etbl[num - 1];
            gfx_fill_rect(e.x, e.y, e.w + adj, e.h + adj, (uint8_t)e.pal);
        }
        break;
    }
    case 'G': {
        int num = get_cali_value();
        uint16_t* x = cali_var();
        uint16_t* y = cali_var();
        uint16_t* w = cali_var();
        uint16_t* h = cali_var();
        if (num >= 1 && num <= 100) {
            EItem& e = etbl[num - 1];
            if (x) *x = (uint16_t)e.x;
            if (y) *y = (uint16_t)e.y;
            if (w) *w = (uint16_t)e.w;
            if (h) *h = (uint16_t)e.h;
        }
        break;
    }
    case 'M': {
        int num = get_cali_value();
        uint16_t* var = cali_var();
        int x = get_cali_value(), y = get_cali_value();
        if (num >= 1 && num <= 100) {
            EItem& e = etbl[num - 1];
            int w = e.w - (patch_emen ? 0 : 1), h = e.h - (patch_emen ? 0 : 1);
            if (var) *var = (uint16_t)((x >= e.x && x < e.x + w && y >= e.y && y < e.y + h) ? 1 : 0);
        } else if (var) *var = 0;
        break;
    }
    case 'N': {
        uint16_t* var = cali_var();
        int mn = get_cali_value(), mx = get_cali_value();
        int x = get_cali_value(), y = get_cali_value();
        int hit = 0;
        for (int i = mn; i <= mx && i <= 100; i++) {
            if (i < 1) continue;
            EItem& e = etbl[i - 1];
            int w = e.w - (patch_emen ? 0 : 1), h = e.h - (patch_emen ? 0 : 1);
            if (x >= e.x && x < e.x + w && y >= e.y && y < e.y + h) hit = i;
        }
        if (var) *var = (uint16_t)hit;
        break;
    }
    default:
        undeferr();
        break;
    }
}

}  // namespace vgemu
