// VGEmu core — sys35 S380 command dispatch (part 2: F-Z, slash and 2F subsystems).
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "vgemu/sys35.h"
#include "vgemu/sys35_impl.h"

namespace vgemu {
using namespace s35;

size_t utf8_advance_local(const std::string& s, int chars);

// ===========================================================================
// unit map helper
// ===========================================================================
uint16_t* Sys35Engine::Impl::um_at(int page, int type, int x, int y) {
    if (page < 0 || page >= um_pages || type < 1 || type > 4) return nullptr;
    if (x < 0 || y < 0 || x >= um_cx || y >= um_cy) return nullptr;
    size_t idx = ((size_t)page * 4 + (size_t)(type - 1)) * (size_t)um_cx * um_cy + (size_t)y * um_cx + x;
    if (idx >= unitmap.size()) return nullptr;
    return &unitmap[idx];
}

// ===========================================================================
// F commands (data table access)
// ===========================================================================
void Sys35Engine::Impl::cmd_f() {
    int sub = sl_getc();
    auto read_str_at = [&](size_t pos) -> std::string {
        std::string s;
        while (pos < datatbl.size() && datatbl[pos]) s.push_back((char)datatbl[pos++]);
        return s;
    };
    switch (sub) {
    case 1: {
        int strno = get_cali_value(), skip = get_cali_value();
        size_t p = datatbl_pos;
        for (int i = 0; i < skip && p < datatbl.size(); i++) p += strlen((const char*)datatbl.data() + p) + 1;
        svar_set(strno, read_str_at(p));
        if (p < datatbl.size()) p += strlen((const char*)datatbl.data() + p) + 1;
        datatbl_pos = p;
        break;
    }
    case 2: {
        uint16_t* var = cali_var();
        int skip = get_cali_value();
        size_t p = datatbl_pos + (size_t)skip * 2;
        if (var && p + 1 < datatbl.size()) *var = rd16le(datatbl.data() + p);
        datatbl_pos = p + 2;
        break;
    }
    case 3: {
        uint16_t* var = cali_var();
        int skip = get_cali_value();
        size_t p = datatbl_pos + (size_t)skip * 2;
        if (var && p + 1 < datatbl.size()) *var = rd16le(datatbl.data() + p);
        break;
    }
    case 4: {
        uint16_t* var = cali_var();
        int cnt = get_cali_value();
        size_t p = datatbl_pos;
        for (int i = 0; i < cnt; i++, p += 2) {
            if (!var) continue;
            if (p + 1 < datatbl.size()) var[i] = rd16le(datatbl.data() + p);
        }
        datatbl_pos = p;
        break;
    }
    case 5: {
        uint16_t* var = cali_var();
        int cnt = get_cali_value();
        size_t p = datatbl_pos;
        for (int i = 0; i < cnt; i++) {
            if (!var) continue;
            if (p + (size_t)i * 2 + 1 < datatbl.size()) var[i] = rd16le(datatbl.data() + p + (size_t)i * 2);
        }
        break;
    }
    case 6: {
        uint16_t* var = cali_var();
        int idx = get_cali_value();
        if (idx >= 0 && idx < 256) f6idx[idx] = var;
        break;
    }
    case 7: {
        int data_width = get_cali_value(), cnt = get_cali_value();
        size_t p = datatbl_pos;
        for (int i = 0; i < cnt; i++) {
            for (int j = 0; j < data_width; j++, p += 2) {
                if (j >= 256 || !f6idx[j]) continue;
                if (p + 1 < datatbl.size()) f6idx[j][i] = rd16le(datatbl.data() + p);
            }
        }
        datatbl_pos = p;
        break;
    }
    case 8: case 9: case 10: case 11: {
        get_cali_value();
        get_cali_value();
        break;
    }
    default:
        undeferr();
        break;
    }
}

// ===========================================================================
// G commands (CG)
// ===========================================================================
void Sys35Engine::Impl::cmd_g(int sub) {
    switch (sub) {
    case 0: {
        int num = get_cali_value();
        if (num == 0) { cg_clear_display_loc(); return; }
        cg_load(num - 1, -1);
        break;
    }
    case 1: {
        int num = get_cali_value(), sprite = get_cali_value();
        if (num == 0) { cg_clear_display_loc(); return; }
        cg_load(num - 1, sprite);
        break;
    }
    case 'S': {
        int num = get_cali_value();
        uint16_t* var = cali_var();
        if (num == 0 || !var) return;
        int x = 0, y = 0, w = 0, h = 0;
        cg_get_info(num - 1, &x, &y, &w, &h);
        var[0] = (uint16_t)x; var[1] = (uint16_t)y; var[2] = (uint16_t)w; var[3] = (uint16_t)h;
        break;
    }
    case 'X': {
        int cgno = get_cali_value(), shadowno = get_cali_value();
        logf("[sys35] GX alpha composite %d/%d approximated\n", cgno, shadowno);
        if (cgno > 0) cg_load(cgno - 1, -1);
        break;
    }
    default:
        undeferr();
        break;
    }
}

// ===========================================================================
// H
// ===========================================================================
void Sys35Engine::Impl::cmd_h(bool zenkaku) {
    int fig = sl_getc();
    int num = get_cali_value();
    std::string s = format_number_str(num, fig, zenkaku);
    sys_add_msg(s);
}

// ===========================================================================
// I commands (input)
// ===========================================================================
void Sys35Engine::Impl::cmd_i(int sub) {
    switch (sub) {
    case 'K': {
        int mode = sl_getc();
        switch (mode) {
        case 0: case 1: {
            sysVar[0] = (uint16_t)get_input_info();
            waits++;
            int key = keywait(1000000, KEYWAIT_CANCELABLE | KEYWAIT_SKIPPABLE);
            if (auto_click_on()) key = SYS35KEY_RET;
            else { key_releasewait(key, true); }
            sysVar[0] = (uint16_t)key;
            break;
        }
        case 2: { int x, y; sysVar[0] = (uint16_t)get_mouse_info(&x, &y, true); break; }
        case 3: sysVar[0] = (uint16_t)get_key_info(); break;
        case 4: sysVar[0] = 0; break;
        case 5: sysVar[0] = 0; break;
        case 6: sysVar[0] = (uint16_t)get_input_info(); break;
        default: logf("[sys35] IK unknown mode %d\n", mode); break;
        }
        break;
    }
    case 'M': {
        uint16_t* xv = cali_var();
        uint16_t* yv = cali_var();
        int x = 0, y = 0;
        sysVar[0] = (uint16_t)get_mouse_info(&x, &y, false);
        if (xv) *xv = (uint16_t)x;
        if (yv) *yv = (uint16_t)y;
        break;
    }
    case 'C': {
        static int pre = 1;
        int num = get_cali_value();
        uint16_t* old = cali_var();
        if (old) *old = (uint16_t)pre;
        pre = num;
        break;
    }
    case 'Z': { get_cali_value(); get_cali_value(); break; }
    case 'X': { uint16_t* v = cali_var(); if (v) *v = msgskip_active ? 1 : 0; break; }
    case 'Y': {
        int p = get_cali_value();
        if (p == 0) msgskip_active = false;
        else if (p == 1) msgskip_active = true;
        break;
    }
    case 'G': {
        uint16_t* var = cali_var();
        int code = get_cali_value(), cnt = get_cali_value(), rsv = get_cali_value();
        (void)code; (void)rsv;
        if (var) for (int i = 0; i < cnt; i++) var[i] = 0;
        break;
    }
    case 'E': { get_cali_value(); get_cali_value(); break; }
    default:
        undeferr();
        break;
    }
}

// ===========================================================================
// J commands (CG display location)
// ===========================================================================
void Sys35Engine::Impl::cmd_j(int sub) {
    auto set_loc = [&](int policy, int x, int y) {
        if ((policy == 1 || policy == 3) && (loc_policy == 2 || loc_policy == 4)) {
            loc_policy0 = loc_policy;
            loc_x0 = loc_x; loc_y0 = loc_y;
        }
        loc_policy = policy;
        loc_x = x; loc_y = y;
    };
    switch (sub) {
    case 0: { int x = get_cali_value(), y = get_cali_value(); set_loc(1, x, y); break; }
    case 1: { int x = get_cali_value(), y = get_cali_value(); set_loc(3, x, y); break; }
    case 2: { int x = get_cali_value(), y = get_cali_value(); set_loc(2, x, y); break; }
    case 3: { int x = get_cali_value(), y = get_cali_value(); set_loc(4, x, y); break; }
    case 4: loc_policy = 0; break;
    default: undeferr(); break;
    }
}

// ===========================================================================
// K commands (network; all zero results)
// ===========================================================================
void Sys35Engine::Impl::cmd_k(int sub) {
    switch (sub) {
    case 'I': { uint16_t* v = cali_var(); get_cali_value(); get_cali_value(); if (v) *v = 0; break; }
    case 'K': { get_cali_value(); break; }
    case 'N': { uint16_t* v = cali_var(); if (v) *v = 0; break; }
    case 'P': { uint16_t* v = cali_var(); if (v) *v = 0; break; }
    case 'Q': { uint16_t* v = cali_var(); get_cali_value(); if (v) *v = 0; break; }
    case 'R': { uint16_t* v = cali_var(); if (v) *v = 0; break; }
    case 'W': { uint16_t* v = cali_var(); get_cali_value(); if (v) *v = 0; break; }
    default: undeferr(); break;
    }
}

// ===========================================================================
// L commands (files / saves / CG from file)
// ===========================================================================
void Sys35Engine::Impl::cmd_l(int sub) {
    switch (sub) {
    case 'C': {
        int x = get_cali_value(), y = get_cali_value();
        std::string filename = sl_getstring(term_);
        std::string fn = filename;
        for (char& c : fn) if (c == '\\') c = '/';
        std::vector<uint8_t> raw;
        bool ok = read_file_utf8(root + "/" + fn, raw);
        if (!ok) ok = read_file_utf8(root + "/" + filename, raw);
        sysVar[0] = 255;
        if (ok) {
            Sys35Cg cg;
            if (sys35_decode_cg(raw.data(), raw.size(), cg)) {
                std::lock_guard<std::mutex> lk(gfx_mu);
                if (cg.kind == Sys35Cg::Indexed && (cg_fflg & 4)) {
                    if (cg.fmt == 4) set_palettes(cg.pal.data() + 10, 10, 236);
                }
                if (cg_fflg & 1) draw_cg(cg, x, y, -1, false);
                sysVar[0] = 0;
            }
        }
        break;
    }
    case 'D': get_cali_value(); sysVar[0] = 255; break;
    case 'P': { get_cali_value(); VarRef r; cali_array(&r); get_cali_value(); sysVar[0] = 255; break; }
    case 'T': {
        get_cali_value();
        uint16_t* var = cali_var();
        if (var) for (int i = 0; i < 6; i++) var[i] = 0;
        sysVar[0] = 255;
        break;
    }
    case 'E': {
        int type = sl_getc();
        sl_getstring(':');
        if (type == 0) { VarRef r; cali_array(&r); get_cali_value(); }
        else { get_cali_value(); get_cali_value(); }
        sysVar[0] = 255;
        break;
    }
    case 'L': {
        int type = sl_getc();
        int link_no = get_cali_value();
        uint16_t* var = nullptr;
        int num = 0;
        if (type == 0) { var = cali_var(); num = get_cali_value(); }
        else { get_cali_value(); num = get_cali_value(); }
        if (type == 0) {
            if (ald_open[DR_DATA] && ald[DR_DATA].exists(link_no - 1)) {
                uint32_t sz = 0;
                const uint8_t* p = ald[DR_DATA].data(link_no - 1, &sz);
                int avail = p ? (int)(sz / 2) : 0;
                if (num > avail) num = avail;
                if (var && p) for (int i = 0; i < num; i++) var[i] = rd16le(p + i * 2);
                sysVar[0] = 0;
            } else {
                sysVar[0] = 255;
            }
        } else {
            sysVar[0] = 255;
        }
        break;
    }
    case 'H': {
        int p1 = sl_getc();
        if (p1 == 'G') {
            int mode = sl_getc();
            int no = get_cali_value();
            static int last_registered = -1;
            if (mode == 1) last_registered = no;
            else if (mode == 2) last_registered = -1;
            else if (mode == 3) sysVar[0] = (no == last_registered) ? 1 : 0;
        } else if (p1 == 'D') {
            get_cali_value(); sysVar[0] = 255;
        } else {
            get_cali_value(); sysVar[0] = 255;
        }
        break;
    }
    case 'X': {
        int n2 = sl_getc();
        switch (n2) {
        case 'G': { get_cali_value(); sl_getstring(term_); sl_getstring(term_); break; }
        case 'O': { get_cali_value(); get_cali_value(); get_cali_value(); sysVar[0] = 255; break; }
        case 'C': { get_cali_value(); break; }
        case 'L': { get_cali_value(); get_cali_value(); get_cali_value(); break; }
        case 'S': { get_cali_value(); cali_var(); cali_var(); break; }
        case 'P': { get_cali_value(); get_cali_value(); get_cali_value(); break; }
        case 'R': { get_cali_value(); cali_var(); get_cali_value(); break; }
        case 'W': { get_cali_value(); cali_var(); get_cali_value(); break; }
        case 'X': {
            int type = get_cali_value();
            int num = get_cali_value();
            uint16_t* var = cali_var();
            if (var && type == 5) {
                std::lock_guard<std::mutex> lk(in_mu);
                (void)num;
                var[0] = 2026; var[1] = 1; var[2] = 1; var[3] = 0; var[4] = 0; var[5] = 0; var[6] = 4;
            }
            sysVar[0] = 255;
            break;
        }
        default: undeferr(); break;
        }
        break;
    }
    default:
        undeferr();
        break;
    }
}

// ===========================================================================
// M commands (strings)
// ===========================================================================
void Sys35Engine::Impl::cmd_m(int sub) {
    switch (sub) {
    case 'A': {
        int n1 = get_cali_value(), n2 = get_cali_value();
        if (n1 == n2) {
            std::string s = svar_c(n1);
            svar_append(n1, s);
        } else {
            svar_append(n1, svar_c(n2));
        }
        break;
    }
    case 'C': {
        int n1 = get_cali_value(), n2 = get_cali_value();
        sysVar[0] = (uint16_t)(svar_c(n1) == svar_c(n2) ? 1 : 0);
        break;
    }
    case 'D': {
        int dst = get_cali_value(), src = get_cali_value(), len = get_cali_value();
        svar_copy(dst, 0, src, 0, len);
        break;
    }
    case 'E': {
        int dst = get_cali_value(), dpos = get_cali_value(), src = get_cali_value();
        int spos = get_cali_value(), len = get_cali_value();
        svar_copy(dst, dpos, src, spos, len);
        break;
    }
    case 'F': {
        uint16_t* var = cali_var();
        int dst = get_cali_value(), key = get_cali_value(), start = get_cali_value();
        int pos = svar_find(dst, start, svar_c(key));
        if (pos < 0) {
            sysVar[0] = 255;
        } else {
            if (var) *var = (uint16_t)pos;
            sysVar[0] = 0;
        }
        break;
    }
    case 'G': {
        int no = sl_getc();
        switch (no) {
        case 0: { int sw = get_cali_value(); msg.mg_getstring = sw == 1; break; }
        case 1: { int sw = get_cali_value(); msg.mg_start = sw; break; }
        case 2: { int sw = get_cali_value(); msg.mg_policyR = sw; break; }
        case 3: { int sw = get_cali_value(); msg.mg_policyA = sw; break; }
        case 4: { int sw = get_cali_value(); msg.mg_cur = msg.mg_start + sw; svar_set(msg.mg_cur, ""); break; }
        case 5: { uint16_t* var = cali_var(); if (var) *var = (uint16_t)msg.mg_cur; break; }
        case 6: {
            int sw = get_cali_value();
            if (sw == 0) msg.mg_cur--;
            else if (sw == 1) msg.mg_cur++;
            break;
        }
        case 7: { uint16_t* var = cali_var(); if (var) *var = (uint16_t)svar_length(msg.mg_cur); break; }
        case 100: { int sw = get_cali_value(); msg.mg_dspmsg = sw == 1; break; }
        default: { int sw = get_cali_value(); logf("[sys35] unknown MG %d,%d\n", no, sw); break; }
        }
        break;
    }
    case 'H': {
        int n1 = get_cali_value(), fig = get_cali_value(), n2 = get_cali_value();
        svar_set(n1, format_number_str(n2, fig, true));
        break;
    }
    case 'I': {
        int dst = get_cali_value(), maxlen = get_cali_value();
        sl_getstring(term_);
        (void)dst; (void)maxlen;  // modal input not available; keep old value
        break;
    }
    case 'J': {
        get_cali_value(); get_cali_value(); get_cali_value(); get_cali_value(); get_cali_value();
        break;
    }
    case 'L': {
        uint16_t* var = cali_var();
        int strno = get_cali_value();
        if (var) *var = (uint16_t)svar_length(strno);
        break;
    }
    case 'M': {
        int n1 = get_cali_value(), n2 = get_cali_value();
        if (n1 != n2) svar_set(n1, svar_c(n2));
        break;
    }
    case 'N': {
        int no = sl_getc();
        int num = get_cali_value();
        uint16_t* var = cali_var();
        if (no == 0) {
            if (var) *var = (uint16_t)svar_to_vars(num, var);
        } else if (no == 1) {
            if (var) svar_from_vars(num, var);
        }
        break;
    }
    case 'P': {
        int n1 = get_cali_value(), num2 = get_cali_value();
        std::string src = svar_c(n1);
        std::string out;
        int chars = num2;
        if (chars < 0) chars = 0;
        if (chars > 0) {
            if (variant == "s39") {
                out = src;
                for (int i = 0; i < chars; i++) out += (encoding == 1 ? "\xE3\x80\x80" : "\x81\x40");
            } else {
                out = src.substr(0, utf8_advance_local(src, chars));
                for (int i = 0; i < chars; i++) out += (encoding == 1 ? "\xE3\x80\x80" : "\x81\x40");
            }
        } else {
            out = src;
        }
        sys_add_msg(out);
        break;
    }
    case 'S': {
        int num = get_cali_value();
        std::string s = sl_getstring(term_);
        svar_set(num, s);
        break;
    }
    case 'T': {
        std::string s = sl_getstring(term_);
        game_title_utf8 = to_utf8_text(s);
        last_cmd = "MT " + game_title_utf8;
        logf("[sys35] title: %s\n", game_title_utf8.c_str());
        break;
    }
    case 'V': {
        int v = get_cali_value();
        scenario_version = v;
        break;
    }
    case 'Z': {
        int n2 = sl_getc();
        if (n2 == 0) {
            get_cali_value(); get_cali_value(); get_cali_value();
            int max_num = get_cali_value();
            get_cali_value();
            svar_init(max_num);
        } else {
            undeferr();
        }
        break;
    }
    default:
        undeferr();
        break;
    }
}

// ===========================================================================
// N commands (arithmetic)
// ===========================================================================
void Sys35Engine::Impl::cmd_n(int sub) {
    auto clamp_cnt = [&](uint16_t* p, int cnt) -> int {
        if (!p) return 0;
        // conservative bound: stay in the owning page
        size_t used = (size_t)(p - (p < sysVar.get() ? sysVar.get() : p));  // unused
        (void)used;
        return std::min(cnt, 65536);
    };
    (void)clamp_cnt;
    switch (sub) {
    case 'B': { uint16_t* v1 = cali_var(); uint16_t* v2 = cali_var(); int cnt = get_cali_value();
        if (v1 && v2) for (int i = 0; i < cnt; i++) v1[i] = v2[i];
        break; }
    case 'C': { uint16_t* v1 = cali_var(); int cnt = get_cali_value();
        if (v1) for (int i = 0; i < cnt; i++) v1[i] = 0;
        break; }
    case 'R': { int num = get_cali_value(); uint16_t* v = cali_var();
        if (v) *v = (uint16_t)(num > 0 ? (int)sqrtf((float)num) : 0);
        break; }
    case '+': { uint16_t* v = cali_var(); int num = get_cali_value(), cnt = get_cali_value();
        if (v) for (int i = 0; i < cnt; i++) v[i] = (uint16_t)(v[i] + num);
        break; }
    case '-': { uint16_t* v = cali_var(); int num = get_cali_value(), cnt = get_cali_value();
        if (v) for (int i = 0; i < cnt; i++) v[i] = (uint16_t)(v[i] > num ? v[i] - num : 0);
        break; }
    case '*': { uint16_t* v = cali_var(); int num = get_cali_value(), cnt = get_cali_value();
        if (v) for (int i = 0; i < cnt; i++) v[i] = (uint16_t)(v[i] * num);
        break; }
    case '/': { uint16_t* v = cali_var(); int num = get_cali_value(), cnt = get_cali_value();
        if (v && num) for (int i = 0; i < cnt; i++) v[i] = (uint16_t)(v[i] / num);
        break; }
    case '>': { uint16_t* v1 = cali_var(); int num = get_cali_value(), cnt = get_cali_value(); uint16_t* v2 = cali_var();
        if (v1 && v2) for (int i = 0; i < cnt; i++) v2[i] = (uint16_t)(v1[i] > num ? 1 : 0);
        break; }
    case '<': { uint16_t* v1 = cali_var(); int num = get_cali_value(), cnt = get_cali_value(); uint16_t* v2 = cali_var();
        if (v1 && v2) for (int i = 0; i < cnt; i++) v2[i] = (uint16_t)(v1[i] < num ? 1 : 0);
        break; }
    case '=': { uint16_t* v1 = cali_var(); int num = get_cali_value(), cnt = get_cali_value(); uint16_t* v2 = cali_var();
        if (v1 && v2) for (int i = 0; i < cnt; i++) v2[i] = (uint16_t)(v1[i] == num ? 1 : 0);
        break; }
    case '\\': { uint16_t* v = cali_var(); int cnt = get_cali_value();
        if (v) for (int i = 0; i < cnt; i++) v[i] ^= 1;
        break; }
    case '&': { uint16_t* v1 = cali_var(); int cnt = get_cali_value(); uint16_t* v2 = cali_var();
        if (v1 && v2) for (int i = 0; i < cnt; i++) v2[i] &= v1[i];
        break; }
    case '|': { uint16_t* v1 = cali_var(); int cnt = get_cali_value(); uint16_t* v2 = cali_var();
        if (v1 && v2) for (int i = 0; i < cnt; i++) v2[i] |= v1[i];
        break; }
    case '^': { uint16_t* v1 = cali_var(); int cnt = get_cali_value(); uint16_t* v2 = cali_var();
        if (v1 && v2) for (int i = 0; i < cnt; i++) v2[i] ^= v1[i];
        break; }
    case '~': { uint16_t* v = cali_var(); int cnt = get_cali_value();
        if (v) for (int i = 0; i < cnt; i++) v[i] ^= 0xffff;
        break; }
    case 'O': {
        int p1 = sl_getc();
        uint16_t* dst = cali_var();
        uint16_t* src = cali_var();
        int cnt = get_cali_value();
        if (!dst || !src) break;
        if (p1 == 0) {
            int tmp = 0, di = 0;
            for (int i = 0; i < cnt; i++) {
                tmp |= ((src[i] & 1) << (15 - (i % 16)));
                if ((i % 16) == 15) { dst[di++] = (uint16_t)tmp; tmp = 0; }
            }
            dst[di] = (uint16_t)tmp;
        } else if (p1 == 1) {
            int tmp = 0;
            for (int i = 0; i < cnt; i++) {
                if ((i % 16) == 0) tmp = src[i / 16];
                dst[i] = (tmp & (1 << (15 - (i % 16)))) ? 1 : 0;
            }
        }
        break;
    }
    case 'D': {
        int n2 = sl_getc();
        switch (n2) {
        case 'C': { int w = get_cali_value(), num = get_cali_value(); if (w >= 0 && w < SYSVARLONG_MAX) longVar[w] = num; break; }
        case 'D': { uint16_t* v = cali_var(); int w = get_cali_value(); if (v && w >= 0 && w < SYSVARLONG_MAX) *v = (uint16_t)(int)longVar[w]; break; }
        case 'M': case 'A': case 'H': { get_cali_value(); get_cali_value(); break; }
        case '+': case '-': case '*': case '/': {
            int a = get_cali_value(), b = get_cali_value(), c = get_cali_value();
            if (a < 0 || a >= SYSVARLONG_MAX || b < 0 || b >= SYSVARLONG_MAX || c < 0 || c >= SYSVARLONG_MAX) break;
            if (n2 == '+') longVar[a] = longVar[b] + longVar[c];
            else if (n2 == '-') longVar[a] = longVar[b] - longVar[c];
            else if (n2 == '*') longVar[a] = longVar[b] * longVar[c];
            else longVar[a] = longVar[c] != 0 ? longVar[b] / longVar[c] : 0;
            break;
        }
        default: undeferr(); break;
        }
        break;
    }
    case 'I': {
        uint16_t* var = cali_var();
        int def = get_cali_value(), mn = get_cali_value(), mx = get_cali_value();
        (void)mn; (void)mx;
        if (var) *var = (uint16_t)def;
        sysVar[0] = 0;
        break;
    }
    case 'T': {
        sl_getstring(term_);
        break;
    }
    case 'P': {
        uint16_t* v1 = cali_var();
        uint16_t* v2 = cali_var();
        int cnt = get_cali_value();
        uint16_t* res = cali_var();
        int equal = 1;
        if (v1 && v2) {
            for (int i = 0; i < cnt; i++) if (v1[i] != v2[i]) { equal = 0; break; }
        } else equal = 0;
        if (res) *res = (uint16_t)equal;
        break;
    }
    default:
        undeferr();
        break;
    }
}

// ===========================================================================
// P commands (palette, pixel, fade)
// ===========================================================================
void Sys35Engine::Impl::cmd_p(int sub) {
    switch (sub) {
    case 'C': { cg_fflg = get_cali_value(); break; }
    case 'D': { cg_brightness = get_cali_value(); break; }
    case 'G': {
        uint16_t* var = cali_var();
        int n1 = get_cali_value(), n2 = get_cali_value();
        if (!var) break;
        std::lock_guard<std::mutex> lk(gfx_mu);
        int k = 0;
        for (int i = 0; i < n2; i++) {
            int idx = n1 + i;
            if (idx < 0 || idx > 255) { k += 3; continue; }
            var[k++] = (uint16_t)((pal[idx] >> 16) & 255);
            var[k++] = (uint16_t)((pal[idx] >> 8) & 255);
            var[k++] = (uint16_t)(pal[idx] & 255);
        }
        break;
    }
    case 'P': {
        uint16_t* var = cali_var();
        int n1 = get_cali_value(), n2 = get_cali_value();
        if (!var) break;
        std::lock_guard<std::mutex> lk(gfx_mu);
        int k = 0;
        for (int i = 0; i < n2; i++) {
            int idx = n1 + i;
            int r = var[k++], g = var[k++], b = var[k++];
            if (idx >= 0 && idx <= 255) pal[idx] = ((uint32_t)(r & 255) << 16) | ((uint32_t)(g & 255) << 8) | (uint32_t)(b & 255);
        }
        pal_changed = true;
        break;
    }
    case 'S': {
        int plane = get_cali_value(), r = get_cali_value(), g = get_cali_value(), b = get_cali_value();
        set_palette(plane, r, g, b);
        break;
    }
    case 'T': {
        int n2 = sl_getc();
        if (n2 == 0) {
            uint16_t* var = cali_var();
            int x = get_cali_value(), y = get_cali_value();
            if (var) *var = get_pixel(x, y);
        } else if (n2 == 1) {
            uint16_t* rv = cali_var();
            uint16_t* gv = cali_var();
            uint16_t* bv = cali_var();
            int x = get_cali_value(), y = get_cali_value();
            uint8_t idx = get_pixel(x, y);
            uint32_t c = pal[idx];
            if (rv) *rv = (uint16_t)((c >> 16) & 255);
            if (gv) *gv = (uint16_t)((c >> 8) & 255);
            if (bv) *bv = (uint16_t)(c & 255);
        } else if (n2 == 2) {
            uint16_t* hi = cali_var();
            uint16_t* lo = cali_var();
            int x = get_cali_value(), y = get_cali_value();
            uint8_t idx = get_pixel(x, y);
            uint32_t c = pal[idx];
            int r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255;
            int pic = (r & 0xf8) | ((g & 0xfc) << 3) | (b >> 3);
            if (hi) *hi = (uint16_t)(pic >> 8);
            if (lo) *lo = (uint16_t)(pic & 0xff);
        } else {
            undeferr();
        }
        break;
    }
    case 'F': case 'W': {
        int p1 = sl_getc();
        int num = get_cali_value();
        if (p1 == 2 || p1 == 3) get_cali_value();
        if (p1 == 2 || p1 == 3) sysVar[0] = (uint16_t)waitcancel_key;
        (void)num;
        break;
    }
    case 'N': { get_cali_value(); break; }
    default:
        undeferr();
        break;
    }
}

// ===========================================================================
// Q commands (saves; unsupported -> 255)
// ===========================================================================
void Sys35Engine::Impl::cmd_q(int sub) {
    switch (sub) {
    case 'C': { get_cali_value(); get_cali_value(); sysVar[0] = 255; break; }
    case 'D': { get_cali_value(); sysVar[0] = 255; break; }
    case 'P': { get_cali_value(); VarRef r; cali_array(&r); get_cali_value(); sysVar[0] = 255; break; }
    case 'E': {
        int type = sl_getc();
        sl_getstring(term_);
        if (type == 0) { VarRef r; cali_array(&r); get_cali_value(); }
        else { get_cali_value(); get_cali_value(); }
        sysVar[0] = 255;
        break;
    }
    default: undeferr(); break;
    }
}

// ===========================================================================
// S commands — audio: CD music via _inmm.ini playlist (SS/SC/SR/SL), PCM via *WA.ALD (SP/ST/SU/SM/SQ),
// MIDI (SG/SI) and mixer (SV/SX/SW) arguments are consumed; MIDI is not rendered in the CN build
// (which uses CD audio through _inmm.ini / system3.ini playlist instead).
// ===========================================================================
void Sys35Engine::Impl::cmd_s(int sub) {
    switch (sub) {
    case 'C': {  // SC: CD position -> t-1,m,s,f or 999
        uint16_t* v = cali_var();
        int t = 999, m = 999, sec = 999, f = 999;
        if (audio && s39_cd_cur > 0 && audio->bgm_id_playing(s39_cd_cur)) {
            int cs = audio->bgm_pos_cs();
            t = s39_cd_cur - 1; m = cs / 6000; sec = (cs / 100) % 60; f = (cs % 100) * 75 / 100;
        }
        if (v) { v[0] = (uint16_t)t; v[1] = (uint16_t)m; v[2] = (uint16_t)sec; v[3] = (uint16_t)f; }
        break;
    }
    case 'D': { get_cali_value(); get_cali_value(); break; }
    case 'G': {
        int sw = sl_getc();
        switch (sw) {
        case 0: get_cali_value(); break;
        case 1: { int num = get_cali_value(); if (num) logf("[sys35] SG1 MIDI play %d (not rendered)\n", num); break; }
        case 2: { uint16_t* v = cali_var(); if (v) *v = 0; break; }
        case 3: get_cali_value(); break;
        case 4: get_cali_value(); break;
        case 5: case 6: { get_cali_value(); get_cali_value(); break; }
        case 7: case 8: { get_cali_value(); uint16_t* v = cali_var(); if (v) *v = 0; break; }
        default: undeferr(); break;
        }
        break;
    }
    case 'I': {  // SI: state query
        int type = sl_getc();
        uint16_t* v = cali_var();
        if (v) *v = (type == 0 || type == 1) ? 1 : ((!s39_cd_tracks.empty() || (ald_open[DR_BGM] && ald[DR_BGM].nr_files > 0)) ? 1 : 0);
        break;
    }
    case 'L': s39_next_loop = get_cali_value(); break;  // SL: loop count for next SS
    case 'M': {  // SM: PCM load (slot 0) from DR_WAVE
        int no = get_cali_value();
        auto snd = s39_wave_get(no);
        if (snd && audio) audio->se_load(20000, snd);
        logf("[sys35] SM pcm load wave=%d -> %s\n", no, snd ? "ok" : "missing");
        break;
    }
    case 'O': { uint16_t* v = cali_var(); (void)v; break; }
    case 'P': {  // SP: PCM start(no,loop) / stop if no==0
        int no = get_cali_value(), loop = get_cali_value();
        if (no == 0) s39_pcm_stop(0);
        else s39_pcm_play(no, loop);
        break;
    }
    case 'Q': {  // SQ: mix two WAVs left/right and play
        int noL = get_cali_value(), noR = get_cali_value(), loop = get_cali_value();
        if (noL < 1 || noR < 1) { s39_pcm_stop(0); break; }
        auto L = s39_wave_get(noL), R = s39_wave_get(noR);
        if (L && R && audio) {
            auto mix = std::make_shared<S35Sound>();
            mix->rate = std::max(L->rate, R->rate);
            mix->channels = 2;
            mix->kind = "mixlr";
            size_t nl = L->frames(), nr = R->frames();
            size_t n = std::max(nl, nr);
            mix->pcm.assign(n * 2, 0);
            for (size_t i = 0; i < n; i++) {
                int l = 0, r = 0;
                if (i < nl) { size_t k = (size_t)((double)i * L->rate / mix->rate); if (k < nl) l = L->channels == 1 ? L->pcm[k] : L->pcm[k * 2]; }
                if (i < nr) { size_t k = (size_t)((double)i * R->rate / mix->rate); if (k < nr) r = R->channels == 1 ? R->pcm[k] : R->pcm[k * 2 + (R->channels > 1 ? 1 : 0)]; }
                mix->pcm[i * 2] = (int16_t)l;
                mix->pcm[i * 2 + 1] = (int16_t)r;
            }
            audio->se_play(20000, mix, loop, 0, 100);
            s39_wav_plays++;
            logf("[sys35] SQ mix LR wave=%d,%d loop=%d\n", noL, noR, loop);
        }
        break;
    }
    case 'R': {  // SR: music position: num==0 CD -> track seconds; else MIDI play no (0)
        int c = sl_getc_at(sl_index);
        int num;
        if (c < 0x40) num = sl_getc();
        else num = get_cali_value();
        uint16_t* v = cali_var();
        if (v) {
            if (num == 0) *v = (audio && s39_cd_cur > 0 && audio->bgm_id_playing(s39_cd_cur)) ? (uint16_t)(audio->bgm_pos_cs() / 100) : 0;
            else *v = 0;
        }
        break;
    }
    case 'S': {  // SS: CD start(num+1) or stop
        int num = get_cali_value();
        logf("[sys35] SS num=%d loop=%d\n", num, s39_next_loop);
        if (num == 0) s39_cd_stop();
        else s39_cd_play(num + 1, s39_next_loop);
        s39_next_loop = 0;
        break;
    }
    case 'T': {  // ST: PCM stop with fade time (ms)
        int time = get_cali_value();
        s39_pcm_stop(time);
        break;
    }
    case 'U': {  // SU: PCM state + play position (ms)
        uint16_t* v1 = cali_var();
        uint16_t* v2 = cali_var();
        int pos = s39_pcm_pos();
        if (v2) *v2 = (uint16_t)pos;
        if (v1) *v1 = pos > 0 ? 1 : 0;
        break;
    }
    case 'V': { int device = get_cali_value(), volume = get_cali_value(); logf("[sys35] SV device=%d vol=%d\n", device, volume); break; }
    case 'W': {  // SW: audio state
        uint16_t* v = cali_var();
        get_cali_value(); get_cali_value(); get_cali_value();
        if (v) *v = audio ? 2 : 0;
        break;
    }
    case 'X': {  // SX: mixer fade / level
        int device = sl_getc();
        int sw = sl_getc();
        if (sw == 1) { get_cali_value(); get_cali_value(); get_cali_value(); }
        else if (sw == 2 || sw == 4) { uint16_t* v = cali_var(); if (v) *v = sw == 2 ? 1 : 255; }
        (void)device;
        break;
    }
    default:
        undeferr();
        break;
    }
}

// ===========================================================================
// T commands
// ===========================================================================
void Sys35Engine::Impl::cmd_t(int sub) {
    switch (sub) {
    case 0x100: {
        int x = get_cali_value(), y = get_cali_value();
        msg_set_location(x, y);
        break;
    }
    case 0x00: sl_pop_state(STACK_TEXTCOLOR); break;
    case 0x01: sl_pop_state(STACK_TEXTSIZE); break;
    case 0x02: {
        int type = get_cali_value();
        if (type == 0) sl_push_textcolor(0, (uint8_t)msg.font_color);
        else if (type == 1) sl_push_textcolor(1, (uint8_t)sel.font_color);
        break;
    }
    case 0x03: {
        int type = get_cali_value();
        if (type == 0) sl_push_textsize(0, msg.font_size);
        else if (type == 1) sl_push_textsize(1, sel.font_size);
        break;
    }
    case 0x04: sl_pop_state(STACK_TEXTLOC); break;
    case 0x05: { int x, y; msg_get_location(&x, &y); sl_push_textloc(x, y); break; }
    case 0x08: { int exp = get_cali_value(); antialias = exp == 1; break; }
    case 0x09: { uint16_t* v = cali_var(); if (v) *v = antialias ? 1 : 0; break; }
    default: undeferr(); break;
    }
}

// ===========================================================================
// U commands (stack control)
// ===========================================================================
void Sys35Engine::Impl::cmd_u(int sub) {
    switch (sub) {
    case 'C': {
        int mode = sl_getc();
        int num = get_cali_value();
        if (mode == 0) sl_clear_stack(true);
        else if (mode == 1) sl_drop_label_calls(num);
        else if (mode == 2) sl_drop_page_calls(num);
        else if (mode == 3) sl_clear_stack(false);
        break;
    }
    case 'D': {
        int mode = get_cali_value();
        if (mode == 0) {
            stack.clear();
            reset_vars();
            sl_jmp_far(0);
        } else if (mode == 1) {
            sl_ret_far();
        }
        break;
    }
    case 'R': {
        uint16_t* var = cali_var();
        uint16_t info[6];
        sl_get_stack_info(info);
        if (var) for (int i = 0; i < 6; i++) var[i] = info[i];
        break;
    }
    case 'S': { VarRef r; cali_array(&r); int cnt = get_cali_value(); sl_push_var(&r, cnt); break; }
    case 'G': { VarRef r; cali_array(&r); int cnt = get_cali_value(); sl_pop_var(&r, cnt); break; }
    case 'P': {
        int n2 = sl_getc();
        if (n2 == 0) { get_cali_value(); get_cali_value(); }
        else if (n2 == 1) { sl_getstring(':'); get_cali_value(); }
        else if (n2 == 2 || n2 == 3) { sl_getstring(':'); sl_getstring(':'); }
        else undeferr();
        break;
    }
    default:
        undeferr();
        break;
    }
}

// used by MP
size_t utf8_advance_local(const std::string& s, int chars) {
    size_t i = 0;
    while (i < s.size() && chars > 0) {
        unsigned char c = (unsigned char)s[i];
        int len = 1;
        if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        i += (size_t)len;
        chars--;
    }
    return std::min(i, s.size());
}

}  // namespace vgemu
