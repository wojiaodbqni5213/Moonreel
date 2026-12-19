// VGEmu core — AliceSoft System 3.x / System39 ("sys35") engine: runtime infrastructure.
// Archive opening, System39.ain metadata, variable/string store, S380 scenario stack,
// indexed-8bpp graphics + CG loading, message/selection windows, input/threading.
// S380 command dispatch lives in sys35_vm.cpp.
#include "vgemu/sys35.h"

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "vgemu/fsutil.h"
#include "vgemu/sys35_impl.h"
#include "vgemu/sys35_sact.h"
#include "vgemu/sys35_s3.h"

namespace vgemu {

using namespace s35;

bool Sys35Engine::Impl::sact_glyph(uint32_t cp, int size, SoftGlyph& g) const {
    if (!o->glyph_raster_) return false;
    return o->glyph_raster_(cp, size, g) && g.width > 0 && g.height > 0;
}

void Sys35Engine::Impl::sact_on_input(int key, bool down) {
    if (!sact || !sact->active) return;
    int mx = 0, my = 0;
    {
        std::lock_guard<std::mutex> lk(in_mu);
        mx = mouse_x; my = mouse_y;
    }
    SactEvent e;
    if (key == 0) {
        if (down) {
            SactEvent mv; mv.type = SactEvent::MOTION; mv.x = mx; mv.y = my;
            sact->push_event(mv);
            e.type = SactEvent::PRESS;
        } else {
            e.type = SactEvent::RELEASE;
        }
        e.x = mx; e.y = my;
        sact->push_event(e);
    } else {
        e.type = down ? SactEvent::KEYDOWN : SactEvent::KEYUP;
        switch (key) {
        case 1: e.code = SYS35KEY_ESC; break;
        case 2: e.code = SYS35KEY_UP; break;
        case 3: e.code = SYS35KEY_DOWN; break;
        case 4: e.code = SYS35KEY_LEFT; break;
        case 5: e.code = SYS35KEY_RIGHT; break;
        default: e.code = SYS35KEY_RET; break;
        }
        sact->push_event(e);
    }
    in_cv.notify_all();
}

// ===========================================================================
// Logging / diagnostics
// ===========================================================================
void Sys35Engine::Impl::logf(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (std::getenv("VG_SYS35_STDERR")) fputs(buf, stderr);
    if (log_enabled || o->log_enabled_) {
        o->logbuf_ += buf;
        if (o->logbuf_.size() > (1u << 20)) o->logbuf_.erase(0, o->logbuf_.size() - (1u << 19));
    }
}

void Sys35Engine::Impl::fatal(const std::string& m) {
    errmsg = m;
    o->error_ = m;
    logf("[sys35] fatal: %s\n", m.c_str());
    {
        std::string h = "[sys35] history (page:idx cmd):";
        char b[48];
        int n = std::min(hist_n, 80);
        for (int i = hist_n - n; i < hist_n; i++) {
            if (i < 0) continue;
            snprintf(b, sizeof(b), " %d:%x:%02x", hist[i & 16383].page, hist[i & 16383].idx, hist[i & 16383].c);
            h += b;
        }
        h += "\n";
        logf("%s", h.c_str());
    }
    quit = true;
    in_cv.notify_all();
}

void Sys35Engine::Impl::sync_stats() {
    Sys35Stats& st = o->st_;
    st.variant = variant;
    st.page = sl_page;
    st.index = sl_index;
    st.cmds = o->exec_count_;
    st.texts = texts;
    st.cg_loads = cg_loads;
    st.cg_fail = cg_fail;
    st.unknown = unknown;
    st.waits = waits;
    st.width = world_w;
    st.height = world_h;
    st.last_text = last_text;
    st.last_cmd = last_cmd;
    st.last_cg_w = last_cg_w;
    st.last_cg_h = last_cg_h;
    st.sco_pages = ald_open[DR_SCO] ? ald[DR_SCO].nr_files : 0;
    st.cg_entries = ald_open[DR_CG] ? ald[DR_CG].nr_files : 0;
    st.wav_entries = ald_open[DR_WAVE] ? ald[DR_WAVE].nr_files : 0;
    st.bgm_entries = ald_open[DR_BGM] ? ald[DR_BGM].nr_files : 0;
    st.data_entries = ald_open[DR_DATA] ? ald[DR_DATA].nr_files : 0;
    st.ain_vars = (int)ain.vars.size();
    st.ain_msgs = (int)ain.msgs.size();
    st.ain_dlls = (int)ain.dlls.size();
    st.ain_fnc = (int)ain.fnc.size();
    if (s3) {
        st.page = s3->page;
        st.index = s3->addr;
        st.cmds = s3->cmds;
        st.texts = s3->texts;
        st.cg_loads = s3->cg_loads;
        st.cg_fail = s3->cg_fail;
        st.unknown = s3->unknown;
        st.width = s3->screen_w;
        st.height = s3->screen_h;
        st.last_text = s3->last_text;
        st.last_cg_w = s3->last_cg_w;
        st.last_cg_h = s3->last_cg_h;
    }
    o->sl_page_ = s3 ? s3->page : sl_page;
    o->sl_index_ = s3 ? s3->addr : sl_index;
    
    o->quit_ = quit.load();
    o->restart_ = restart.load();
    o->title_ = game_title_utf8;
}

// ===========================================================================
// Variables
// ===========================================================================
void Sys35Engine::Impl::init_vars() {
    sysVar.reset(new uint16_t[SYSVAR_MAX]());
    attrs.reset(new VarAttr[SYSVAR_MAX]());
    for (int i = 0; i < PAGE_MAX; i++) {
        varPage[i].size = 0;
        varPage[i].saveflag = false;
        varPage[i].value.reset();
    }
    for (int i = 0; i < SYSVARLONG_MAX; i++) longVar[i] = 0;
    varPage[0].size = SYSVAR_MAX;
    varPage[0].saveflag = true;
    strVar.clear();
    svar_init(STRVAR_MAX - 1);
}

void Sys35Engine::Impl::reset_vars() {
    if (sysVar) memset(sysVar.get(), 0, sizeof(uint16_t) * SYSVAR_MAX);
    if (attrs) for (int i = 0; i < SYSVAR_MAX; i++) attrs[i] = VarAttr();
    for (int i = 0; i < SYSVARLONG_MAX; i++) longVar[i] = 0;
    for (int i = 1; i < PAGE_MAX; i++) {
        varPage[i].value.reset();
        varPage[i].size = 0;
    }
    for (auto& s : strVar) s.clear();
}

void Sys35Engine::Impl::svar_init(int max_index) {
    if (max_index < 0) max_index = 0;
    if ((int)strVar.size() > max_index + 1) strVar.resize(max_index + 1);
    else strVar.resize(max_index + 1);
}

std::string& Sys35Engine::Impl::svar(int no) {
    static std::string dummy;
    if (no < 0 || no >= 65536) { dummy.clear(); return dummy; }
    if (no >= (int)strVar.size()) strVar.resize(no + 1);
    return strVar[no];
}

const std::string& Sys35Engine::Impl::svar_c(int no) const {
    static const std::string empty;
    if (no < 0 || no >= (int)strVar.size()) return empty;
    return strVar[no];
}

void Sys35Engine::Impl::svar_set(int no, const std::string& s) {
    if (no < 0 || no >= 65536) { logf("[sys35] svar_set out of range %d\n", no); return; }
    if (no >= (int)strVar.size()) strVar.resize(no + 1);
    strVar[no] = s;
}

void Sys35Engine::Impl::svar_append(int no, const std::string& s) {
    if (no < 0 || no >= 65536) { logf("[sys35] svar_append out of range %d\n", no); return; }
    if (no >= (int)strVar.size()) strVar.resize(no + 1);
    strVar[no] += s;
}

int Sys35Engine::Impl::svar_length(int no) {
    const std::string& s = svar_c(no);
    // count UTF-8 codepoints
    int n = 0;
    for (unsigned char c : s) if ((c & 0xC0) != 0x80) n++;
    return n;
}

int Sys35Engine::Impl::svar_width(int no) {
    const std::string& s = svar_c(no);
    return (int)s.size();
}

int Sys35Engine::Impl::svar_chartype(int no, int pos) {
    const std::string& s = svar_c(no);
    if (pos < 0 || pos >= (int)s.size()) return 0;
    unsigned char c = (unsigned char)s[pos];
    if (c < 0x80) return 0;
    return 1;
}

// convert UTF-8 string to codepoint offset -> byte offset helper
static size_t utf8_advance(const std::string& s, int chars) {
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

void Sys35Engine::Impl::svar_copy(int dstno, int dstpos, int srcno, int srcpos, int len) {
    if (dstno < 0 || dstno >= 65536 || srcno < 0 || srcno >= 65536) return;
    std::string& dst = svar(dstno);
    std::string src = svar_c(srcno);
    size_t dpos = utf8_advance(dst, dstpos);
    size_t spos = utf8_advance(src, srcpos);
    size_t slen = utf8_advance(src.substr(spos), len);
    dst = dst.substr(0, dpos) + src.substr(spos, slen) + dst.substr(dpos);
}

int Sys35Engine::Impl::svar_find(int no, int start, const std::string& pat) {
    const std::string& s = svar_c(no);
    size_t sp = utf8_advance(s, start);
    size_t p = s.find(pat, sp);
    if (p == std::string::npos) return -1;
    // byte offset -> char index
    int idx = 0;
    for (size_t i = 0; i < p; i++) if (((unsigned char)s[i] & 0xC0) != 0x80) idx++;
    return idx;
}

int Sys35Engine::Impl::svar_to_vars(int no, uint16_t* vars) {
    const std::string& s = svar_c(no);
    int n = 0;
    for (size_t i = 0; i < s.size() && n < 1024; i++) vars[n++] = (unsigned char)s[i];
    return n;
}

void Sys35Engine::Impl::svar_from_vars(int no, uint16_t* vars) {
    std::string s;
    for (int i = 0; i < 1024 && vars[i]; i++) s.push_back((char)(vars[i] & 0xff));
    svar_set(no, s);
}

int Sys35Engine::Impl::slice_size(VarRef* ref) {
    if (ref->page == 0) return SYSVAR_MAX - ref->index;
    if (ref->page < 0 || ref->page >= PAGE_MAX) return 0;
    return std::max(0, varPage[ref->page].size - ref->index);
}

uint16_t* Sys35Engine::Impl::resolve_ref(VarRef* ref) {
    if (ref->page == 0) {
        if (ref->index < 0 || ref->index >= SYSVAR_MAX) return nullptr;
        return sysVar.get() + ref->index;
    }
    if (ref->page < 0 || ref->page >= PAGE_MAX) return nullptr;
    if (!varPage[ref->page].value || ref->index < 0 || ref->index >= varPage[ref->page].size) return nullptr;
    return varPage[ref->page].value.get() + ref->index;
}

uint16_t* Sys35Engine::Impl::var_ref_indexed(int var, int index, VarRef* ref) {
    if (var < 0 || var >= SYSVAR_MAX) return nullptr;
    VarAttr& attr = attrs[var];
    int page = attr.page;
    if (page == 0) {
        if (index < 0) index = 0;
        index += var;
        if (ref) { ref->var = var; ref->page = page; ref->index = index; }
        if (index >= SYSVAR_MAX) return nullptr;
        return sysVar.get() + index;
    }
    if (index < 0) index = attr.pointvar ? (int)*attr.pointvar : 0;
    index += attr.offset;
    if (ref) { ref->var = var; ref->page = page; ref->index = index; }
    if (page < 0 || page >= PAGE_MAX || !varPage[page].value) return nullptr;
    if (index < 0 || index >= varPage[page].size) return nullptr;
    return varPage[page].value.get() + index;
}

uint16_t* Sys35Engine::Impl::get_var(int c0, VarRef* ref) {
    int addr = sl_index;
    int var;
    if ((c0 & 0x40) == 0) {
        var = c0 & 0x3f;
    } else {
        int c1 = sl_getc();
        if (c0 != 0xc0) {
            var = ((c0 & 0x3f) << 8) | c1;
        } else if (c1 == 1) {
            int hi = sl_getc();
            int lo = sl_getc();
            var = (hi << 8) | lo;
            int index = get_cali_value();
            uint16_t* p = var_ref_indexed(var, index, ref);
            if (!p) logf("[sys35] %03d:%05x array var %d[%d] out of bounds\n", sl_page, addr, var, index);
            return p;
        } else if (c1 >= 0x40) {
            var = c1;
        } else {
            logf("[sys35] %03d:%05x invalid variable reference c0=%02x c1=%02x\n", sl_page, addr, c0, c1);
            return nullptr;
        }
    }
    uint16_t* p = var_ref(var, ref);
    if (!p) logf("[sys35] %03d:%05x var %d out of bounds\n", sl_page, addr, var);
    return p;
}

uint16_t* Sys35Engine::Impl::cali_var() {
    uint16_t* p = get_var(sl_getc(), nullptr);
    if (sl_getc() != 0x7f) logf("[sys35] %03d:%05x cali_var: missing terminator\n", sl_page, sl_index);
    return p;
}

bool Sys35Engine::Impl::cali_array(VarRef* ref) {
    bool ok = get_var(sl_getc(), ref) != nullptr;
    if (sl_getc() != 0x7f) logf("[sys35] %03d:%05x cali_array: missing terminator\n", sl_page, sl_index);
    return ok;
}

int Sys35Engine::Impl::get_cali_value() {
    uint16_t st[256];
    uint16_t* sp = st;
    int rhs, lhs, result;
    int c0;
    for (int guard = 0; guard < 4096; guard++) {
        c0 = sl_getc();
        if (c0 == 0x7f || c0 < 0) break;
        if (c0 & 0x80) {
            int c1 = sl_getc_at(sl_index);
            uint16_t* t;
            if (c0 == 0xc0) {
                if (c1 == 1 || c1 >= 0x34) goto l_var;
                c1 = sl_getc();
                if (c1 == 2) {  // mod
                    rhs = *--sp; lhs = *--sp; *sp++ = (uint16_t)(rhs ? lhs % rhs : 0);
                    continue;
                } else if (c1 == 3) {  // <=
                    rhs = *--sp; lhs = *--sp; *sp++ = (uint16_t)(lhs <= rhs);
                    continue;
                } else if (c1 == 4) {  // >=
                    rhs = *--sp; lhs = *--sp; *sp++ = (uint16_t)(lhs >= rhs);
                    continue;
                } else if (c1 < 0x34) {
                    logf("[sys35] %03d:%05x unknown operator c0=0xc0 c1=%02x\n", sl_page, sl_index, c1);
                    continue;
                }
            }
        l_var:
            t = get_var(c0, nullptr);
            *sp++ = t ? *t : 0;
        } else {
            switch (c0) {
            case 0x7e: rhs = *--sp; lhs = *--sp; *sp++ = (uint16_t)(lhs != rhs); break;
            case 0x7d: rhs = *--sp; lhs = *--sp; *sp++ = (uint16_t)(lhs > rhs); break;
            case 0x7c: rhs = *--sp; lhs = *--sp; *sp++ = (uint16_t)(lhs < rhs); break;
            case 0x7b: rhs = *--sp; lhs = *--sp; *sp++ = (uint16_t)(lhs == rhs); break;
            case 0x7a: rhs = *--sp; lhs = *--sp; result = lhs - rhs; *sp++ = (uint16_t)(result < 0 ? 0 : result); break;
            case 0x79: rhs = *--sp; lhs = *--sp; result = lhs + rhs; *sp++ = (uint16_t)(result > 0xffff ? 0xffff : result); break;
            case 0x78: rhs = *--sp; lhs = *--sp; *sp++ = (uint16_t)(rhs ? lhs / rhs : 0); break;
            case 0x77: rhs = *--sp; lhs = *--sp; result = lhs * rhs; *sp++ = (uint16_t)(result > 0xffff ? 0xffff : result); break;
            case 0x76: rhs = *--sp; lhs = *--sp; *sp++ = (uint16_t)(lhs ^ rhs); break;
            case 0x75: rhs = *--sp; lhs = *--sp; *sp++ = (uint16_t)(lhs | rhs); break;
            case 0x74: rhs = *--sp; lhs = *--sp; *sp++ = (uint16_t)(lhs & rhs); break;
            default:
                if (c0 & 0x40) {
                    *sp++ = (uint16_t)(c0 & 0x3f);
                } else {
                    int c1 = sl_getc();
                    if (c0 == 0 && c1 <= 0x33) logf("[sys35] %03d:%05x invalid cali immediate %02x %02x\n", sl_page, sl_index, c0, c1);
                    *sp++ = (uint16_t)(((c0 & 0x3f) << 8) | (c1 & 0xff));
                }
            }
        }
        if (sp - st >= 250) { logf("[sys35] cali stack overflow\n"); break; }
    }
    if (sp != st + 1) {
        logf("[sys35] %03d:%05x unexpected end of expression (depth=%d)\n", sl_page, sl_index, (int)(sp - st));
        if (sp < st + 1) return 0;
    }
    return *--sp;
}

bool Sys35Engine::Impl::allocate_page(int page, int size, bool saveflag) {
    if (page <= 0 || page >= PAGE_MAX) return false;
    if (size <= 0 || size > 65536) return false;
    std::unique_ptr<uint16_t[]> buf(new uint16_t[size]());
    if (varPage[page].value && varPage[page].size > 0) {
        int n = std::min(size, varPage[page].size);
        memcpy(buf.get(), varPage[page].value.get(), sizeof(uint16_t) * n);
    }
    varPage[page].value = std::move(buf);
    varPage[page].size = size;
    varPage[page].saveflag = saveflag;
    return true;
}

bool Sys35Engine::Impl::bind_array(int datavar, uint16_t* pointvar, int offset, int page) {
    if (datavar < 0 || datavar >= SYSVAR_MAX) return false;
    if (page <= 0 || page >= PAGE_MAX) return false;
    if (!varPage[page].value || offset < 0 || offset >= varPage[page].size) return false;
    attrs[datavar].pointvar = pointvar;
    attrs[datavar].page = page;
    attrs[datavar].offset = offset;
    return true;
}

void Sys35Engine::Impl::get_page_status(int page, uint16_t* in_use, uint16_t* size) {
    if (page == 0) { *in_use = 0; *size = 1; }
    else if (page < 0 || page >= PAGE_MAX) { *in_use = 0; *size = 0; }
    else { *in_use = varPage[page].value ? 1 : 0; *size = (uint16_t)(varPage[page].size & 0xffff); }
}

// ===========================================================================
// Scenario stack + pages
// ===========================================================================
void Sys35Engine::Impl::sl_load_page(int page) {
    if (page < 0 || !ald_open[DR_SCO] || !ald[DR_SCO].exists(page)) {
        sco.clear();
        return;
    }
    uint32_t sz = 0;
    const uint8_t* p = ald[DR_SCO].data(page, &sz);
    if (!p) { sco.clear(); return; }
    sco.assign(p, p + sz);
    sl_page = page;
}

bool Sys35Engine::Impl::sl_jmp_far(int page) {
    sl_load_page(page);
    if (sco.size() < 8) {
        logf("[sys35] scenario page %d missing or too small\n", page);
        return false;
    }
    sl_index = (int)rd32le(sco.data() + 4);
    return true;
}

bool Sys35Engine::Impl::sl_jmp_far2(int page, int addr) {
    sl_load_page(page);
    if (sco.size() < 8) {
        logf("[sys35] scenario page %d missing (jmpFar2)\n", page);
        return false;
    }
    sl_index = addr;
    return true;
}

int Sys35Engine::Impl::sl_getc() {
    if (sl_index < 0 || sl_index >= (int)sco.size()) {
        fatal("scenario overrun at page " + std::to_string(sl_page) + " index " + std::to_string(sl_index));
        return 0;
    }
    return sco[(size_t)sl_index++];
}

std::string Sys35Engine::Impl::sl_getstring(char term) {
    std::string s;
    for (int guard = 0; guard < 65536; guard++) {
        int c = sl_getc();
        if (c == (int)(unsigned char)term || quit) break;
        s.push_back((char)c);
    }
    return s;
}

std::string Sys35Engine::Impl::sl_getconststring() {
    std::string s;
    sl_getc();  // leading length byte (ignored)
    for (int guard = 0; guard < 65536; guard++) {
        int c = sl_getc();
        if (c == 0 || quit) break;
        s.push_back((char)(((c & 0xf0) >> 4) | ((c & 0x0f) << 4)));
    }
    return s;
}

void Sys35Engine::Impl::stack_drop(int n) {
    if (n < 0 || (int)stack.size() < n) {
        logf("[sys35] stack underflow (size=%d drop=%d)\n", (int)stack.size(), n);
        stack.clear();
        return;
    }
    stack.resize(stack.size() - (size_t)n);
}

uint8_t Sys35Engine::Impl::stack_pop_b() {
    if (stack.empty()) { logf("[sys35] stack_pop_b underflow\n"); return 0; }
    uint8_t v = stack.back();
    stack.pop_back();
    return v;
}

int Sys35Engine::Impl::stack_pop_w() {
    if (stack.size() < 2) { logf("[sys35] stack_pop_w underflow\n"); stack.clear(); return 0; }
    size_t n = stack.size() - 2;
    int v = stack[n] | (stack[n + 1] << 8);
    stack.resize(n);
    return v;
}

uint32_t Sys35Engine::Impl::stack_pop_d() {
    if (stack.size() < 4) { logf("[sys35] stack_pop_d underflow\n"); stack.clear(); return 0; }
    size_t n = stack.size() - 4;
    uint32_t v = (uint32_t)stack[n] | ((uint32_t)stack[n + 1] << 8) | ((uint32_t)stack[n + 2] << 16) | ((uint32_t)stack[n + 3] << 24);
    stack.resize(n);
    return v;
}

void Sys35Engine::Impl::sl_call_near(int addr) {
    stack_push_d((uint32_t)sl_index);
    stack_push_b(STACK_NEARCALL);
    sl_jmp_near(addr);
}

void Sys35Engine::Impl::sl_ret_near() {
    for (int guard = 0; guard < 100000; guard++) {
        uint8_t tag = stack_pop_b();
        if (quit) return;
        if (tag == STACK_NEARCALL) {
            int addr = (int)stack_pop_d();
            sl_jmp_near(addr);
            return;
        }
        if (tag == STACK_FARCALL) { logf("[sys35] label return from page call\n"); return; }
        pop_state(tag);
    }
}

void Sys35Engine::Impl::sl_call_far(int page) {
    stack_push_w((uint16_t)(sl_page + 1));
    stack_push_d((uint32_t)sl_index);
    stack_push_b(STACK_FARCALL);
    if (!sl_jmp_far(page)) sl_ret_far();
}

void Sys35Engine::Impl::sl_call_far2(int page, int addr) {
    stack_push_w((uint16_t)(sl_page + 1));
    stack_push_d((uint32_t)sl_index);
    stack_push_b(STACK_FARCALL);
    if (!sl_jmp_far2(page, addr)) sl_ret_far();
}

void Sys35Engine::Impl::sl_ret_far() {
    for (int guard = 0; guard < 100000; guard++) {
        uint8_t tag = stack_pop_b();
        if (quit) return;
        if (tag == STACK_FARCALL) {
            int addr = (int)stack_pop_d();
            int page = stack_pop_w() - 1;
            if (page < 0) { fatal("retFar with empty page stack"); return; }
            sl_jmp_far2(page, addr);
            return;
        }
        if (tag == STACK_NEARCALL) { stack_drop(4); continue; }
        pop_state(tag);
    }
}

void Sys35Engine::Impl::sl_clear_stack(bool restore) {
    if (!restore) { stack.clear(); return; }
    while (!stack.empty()) {
        uint8_t tag = stack_pop_b();
        if (tag == STACK_NEARCALL) stack_drop(4);
        else if (tag == STACK_FARCALL) stack_drop(6);
        else pop_state(tag);
    }
}

void Sys35Engine::Impl::sl_drop_page_calls(int cnt) {
    while (cnt > 0 && !stack.empty()) {
        uint8_t tag = stack_pop_b();
        if (tag == STACK_NEARCALL) stack_drop(4);
        else if (tag == STACK_FARCALL) { stack_drop(6); cnt--; }
        else pop_state(tag);
    }
}

void Sys35Engine::Impl::sl_drop_label_calls(int cnt) {
    while (cnt > 0 && !stack.empty()) {
        uint8_t tag = stack_pop_b();
        if (tag == STACK_NEARCALL) { stack_drop(4); cnt--; }
        else if (tag == STACK_FARCALL) { stack.push_back(tag); return; }
        else pop_state(tag);
    }
}

void Sys35Engine::Impl::sl_push_var(VarRef* ref, int cnt) {
    uint16_t* val = resolve_ref(ref);
    uint16_t* base = nullptr;
    if (ref->page == 0) base = sysVar.get() + ref->index;
    else base = varPage[ref->page].value.get() + ref->index;
    (void)val;
    for (int i = 0; i < cnt; i++) {
        stack_push_w((uint16_t)(ref->index + i));
        stack_push_w((uint16_t)ref->page);
        stack_push_w(base[i]);
        stack_push_b(STACK_VARIABLE);
    }
}

void Sys35Engine::Impl::sl_pop_var(VarRef* ref, int cnt) {
    uint16_t* base = nullptr;
    if (ref->page == 0) base = sysVar.get() + ref->index;
    else if (ref->page > 0 && ref->page < PAGE_MAX && varPage[ref->page].value) base = varPage[ref->page].value.get() + ref->index;
    else return;
    while (cnt-- > 0) {
        if (stack_pop_b() != STACK_VARIABLE) { logf("[sys35] stack top is not a variable push\n"); return; }
        base[cnt] = (uint16_t)stack_pop_w();
        stack_pop_w();
        stack_pop_w();
    }
}

void Sys35Engine::Impl::sl_push_textcolor(uint8_t type, uint8_t color) {
    stack_push_b(type);
    stack_push_b(color);
    stack_push_b(STACK_TEXTCOLOR);
}

void Sys35Engine::Impl::sl_push_textsize(uint8_t type, int size) {
    stack_push_b(type);
    stack_push_d((uint32_t)size);
    stack_push_b(STACK_TEXTSIZE);
}

void Sys35Engine::Impl::sl_push_textloc(int x, int y) {
    stack_push_d((uint32_t)x);
    stack_push_d((uint32_t)y);
    stack_push_b(STACK_TEXTLOC);
}

void Sys35Engine::Impl::sl_pop_state(uint8_t expected) {
    uint8_t tag = stack_pop_b();
    if (tag != expected) {
        stack.push_back(tag);
        logf("[sys35] pop_state: unexpected stack top type %02x (want %02x)\n", tag, expected);
        return;
    }
    pop_state(tag);
}

void Sys35Engine::Impl::restore_text_color(uint8_t type, uint8_t color) {
    if (type) sel.font_color = color;
    else msg.font_color = color;
}

void Sys35Engine::Impl::restore_text_size(uint8_t type, int size) {
    if (type) sel.font_size = size;
    else msg.font_size = size;
}

void Sys35Engine::Impl::pop_state(uint8_t tag) {
    switch (tag) {
    case STACK_VARIABLE: {
        int value = stack_pop_w();
        int page = stack_pop_w();
        int index = stack_pop_w();
        if (page == 0) {
            if (index >= 0 && index < SYSVAR_MAX) sysVar[index] = (uint16_t)value;
        } else if (page > 0 && page < PAGE_MAX && varPage[page].value && index >= 0 && index < varPage[page].size) {
            varPage[page].value[index] = (uint16_t)value;
        }
        break;
    }
    case STACK_TEXTCOLOR: {
        uint8_t color = stack_pop_b();
        uint8_t type = stack_pop_b();
        restore_text_color(type, color);
        break;
    }
    case STACK_TEXTSIZE: {
        int size = (int)stack_pop_d();
        uint8_t type = stack_pop_b();
        restore_text_size(type, size);
        break;
    }
    case STACK_TEXTLOC: {
        int x = (int)stack_pop_d();
        int y = (int)stack_pop_d();
        msg_set_location(x, y);
        break;
    }
    default:
        logf("[sys35] broken stack tag %02x\n", tag);
    }
}

void Sys35Engine::Impl::sl_get_stack_info(uint16_t* out6) {
    for (int i = 0; i < 6; i++) out6[i] = 0;
    int page_calls = 0, label_calls = 0, var_pushes = 0, label_after = 0, var_after = 0;
    size_t i = 0;
    while (i < stack.size()) {
        // frames from bottom: walk from top backwards
        break;
    }
    size_t p = stack.size();
    while (p > 0) {
        uint8_t tag = stack[p - 1];
        if (tag == STACK_NEARCALL) {
            label_calls++;
            if (!page_calls) label_after++;
            p -= 5;
        } else if (tag == STACK_FARCALL) {
            page_calls++;
            p -= 7;
        } else if (tag == STACK_VARIABLE) {
            var_pushes++;
            if (page_calls + label_calls == 0) var_after++;
            p -= 7;
        } else if (tag == STACK_TEXTCOLOR) {
            p -= 3;
        } else if (tag == STACK_TEXTSIZE) {
            p -= 6;
        } else if (tag == STACK_TEXTLOC) {
            p -= 9;
        } else {
            break;
        }
    }
    out6[0] = (uint16_t)(stack.empty() ? 0 : stack.back());
    out6[1] = (uint16_t)page_calls;
    out6[2] = (uint16_t)label_calls;
    out6[3] = (uint16_t)var_pushes;
    out6[4] = (uint16_t)label_after;
    out6[5] = (uint16_t)var_after;
}

uint8_t* Sys35Engine::Impl::sl_set_data_table(int page, int index) {
    datatbl.clear();
    datatbl_pos = 0;
    if (page < 0 || !ald_open[DR_SCO] || !ald[DR_SCO].exists(page)) return nullptr;
    uint32_t sz = 0;
    const uint8_t* p = ald[DR_SCO].data(page, &sz);
    if (!p) return nullptr;
    datatbl.assign(p, p + sz);
    if (index < 0) index = 0;
    datatbl_pos = (size_t)index;
    if (datatbl_pos > datatbl.size()) return nullptr;
    return datatbl.data() + datatbl_pos;
}

void Sys35Engine::Impl::sl_return_goto(int addr) {
    for (int guard = 0; guard < 100000; guard++) {
        uint8_t tag = stack_pop_b();
        if (quit) return;
        if (tag == STACK_FARCALL) {
            stack_drop(4);
            int page = stack_pop_w() - 1;
            sl_jmp_far2(page, addr);
            return;
        }
        if (tag == STACK_NEARCALL) {
            stack_drop(4);
            sl_jmp_near(addr);
            return;
        }
        pop_state(tag);
    }
}

// ===========================================================================
// Graphics core (8-bit indexed world)
// ===========================================================================
void Sys35Engine::Impl::init_palette() {
    static const uint32_t init_pal[256] = {
        0x000000, 0x800000, 0x008000, 0x808000, 0x000080, 0x800080, 0x008080, 0xC0C0C0,
        0xC0DCC0, 0xA6CAF0,
    };
    std::lock_guard<std::mutex> lk(gfx_mu);
    for (int i = 0; i < 256; i++) pal[i] = 0;
    for (int i = 0; i < 10; i++) pal[i] = init_pal[i];
    pal[15] = 0xFFFFFF; pal[246] = 0xFFFBF0; pal[247] = 0xA0A0A4; pal[248] = 0x808080;
    pal[249] = 0xFF0000; pal[250] = 0x00FF00; pal[251] = 0xFFFF00; pal[252] = 0x0000FF;
    pal[253] = 0xFF00FF; pal[254] = 0x00FFFF; pal[255] = 0xFFFFFF;
    pal_changed = true;
}

void Sys35Engine::Impl::reset_gfx() {
    std::lock_guard<std::mutex> lk(gfx_mu);
    world_w = 640;
    world_h = 480;
    world_depth = 8;
    view_x = view_y = 0;
    view_w = 640;
    view_h = 480;
    dib.assign((size_t)world_w * world_h, 0);
    alpha.clear();
    need_update = true;
    fade_outed = false;
    pal_changed = true;
    font_weight_bold = 1;
    font_type = 0;
    text_deco_type = 0;
    text_deco_color = 0;
    antialias = true;
    cursor_move_time = 50;
    cg_vsp_pb = -1;
    cg_fflg = 7;
    cg_brightness = 255;
    cg_cache.clear();
    cg_loaded.clear();
    regions.clear();
    region_used.clear();
}

void Sys35Engine::Impl::set_world_size(int w, int h, int depth) {
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) return;
    std::lock_guard<std::mutex> lk(gfx_mu);
    world_w = w;
    world_h = h;
    world_depth = depth;
    dib.assign((size_t)w * h, 0);
    if (depth > 8) alpha.assign((size_t)w * h, 255);
    else alpha.clear();
    view_w = w;
    view_h = h;
    view_x = view_y = 0;
    fade_outed = false;
    pal_changed = true;
}

void Sys35Engine::Impl::set_view_area(int x, int y, int w, int h) {
    std::lock_guard<std::mutex> lk(gfx_mu);
    view_x = x; view_y = y;
    if (w > 0) view_w = w;
    if (h > 0) view_h = h;
}

bool Sys35Engine::Impl::check_param(int* x, int* y, int* w, int* h) {
    if (*x >= world_w || *y >= world_h) return false;
    if (*x < 0) { *w += *x; *x = 0; }
    if (*y < 0) { *h += *y; *y = 0; }
    if (*x + *w > world_w) *w = world_w - *x;
    if (*y + *h > world_h) *h = world_h - *y;
    if (*w <= 0 || *h <= 0) return false;
    return true;
}

bool Sys35Engine::Impl::check_param_xy(int* x, int* y) {
    if (*x >= world_w || *y >= world_h) return false;
    if (*x < 0) *x = 0;
    if (*y < 0) *y = 0;
    return true;
}

uint8_t Sys35Engine::Impl::get_pixel(int x, int y) const {
    if (x < 0 || y < 0 || x >= world_w || y >= world_h || dib.empty()) return 0;
    return dib[(size_t)y * world_w + x];
}

void Sys35Engine::Impl::put_pixel(int x, int y, uint8_t c) {
    if (x < 0 || y < 0 || x >= world_w || y >= world_h || dib.empty()) return;
    dib[(size_t)y * world_w + x] = c;
}

uint32_t Sys35Engine::Impl::get_pixel_rgb(int x, int y) {
    std::lock_guard<std::mutex> lk(gfx_mu);
    if (x < 0 || y < 0 || x >= world_w || y >= world_h || dib.empty()) return 0;
    return pal[dib[(size_t)y * world_w + x] & 255];
}

void Sys35Engine::Impl::set_palette(int no, int r, int g, int b) {
    if (no < 0 || no > 255) return;
    std::lock_guard<std::mutex> lk(gfx_mu);
    pal[no] = ((uint32_t)(r & 255) << 16) | ((uint32_t)(g & 255) << 8) | (uint32_t)(b & 255);
    pal_changed = true;
}

void Sys35Engine::Impl::set_palettes(const uint32_t* src, int dst, int cnt) {
    std::lock_guard<std::mutex> lk(gfx_mu);
    for (int i = 0; i < cnt; i++) {
        int d = dst + i;
        if (d >= 0 && d < 256) pal[d] = src[i] & 0xffffff;
    }
    pal_changed = true;
}

void Sys35Engine::Impl::gfx_fill_rect(int x, int y, int w, int h, uint8_t c) {
    if (!check_param(&x, &y, &w, &h)) return;
    for (int yy = y; yy < y + h; yy++) {
        if (yy < 0 || yy >= world_h) continue;
        uint8_t* row = dib.data() + (size_t)yy * world_w;
        memset(row + x, c, (size_t)w);
    }
}

void Sys35Engine::Impl::gfx_draw_rect(int x, int y, int w, int h, uint8_t c) {
    if (!check_param(&x, &y, &w, &h)) return;
    for (int xx = x; xx < x + w; xx++) { put_pixel(xx, y, c); put_pixel(xx, y + h - 1, c); }
    for (int yy = y; yy < y + h; yy++) { put_pixel(x, yy, c); put_pixel(x + w - 1, yy, c); }
}

void Sys35Engine::Impl::gfx_draw_line(int x0, int y0, int x1, int y1, uint8_t c) {
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (int guard = 0; guard < 100000; guard++) {
        put_pixel(x0, y0, c);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

void Sys35Engine::Impl::gfx_copy_area(int sx, int sy, int w, int h, int dx, int dy) {
    if (sx == dx && sy == dy) return;
    int sw = w, sh = h;
    if (!check_param(&sx, &sy, &w, &h)) return;
    (void)sw; (void)sh;
    int dw = w, dh = h;
    // note: reference clips source and destination with same w/h (ags_check_param twice)
    if (!check_param(&dx, &dy, &dw, &dh)) return;
    int cw = std::min(w, dw), ch = std::min(h, dh);
    std::vector<uint8_t> tmp((size_t)cw * ch);
    for (int yy = 0; yy < ch; yy++) memcpy(&tmp[(size_t)yy * cw], dib.data() + (size_t)(sy + yy) * world_w + sx, (size_t)cw);
    for (int yy = 0; yy < ch; yy++) memcpy(dib.data() + (size_t)(dy + yy) * world_w + dx, &tmp[(size_t)yy * cw], (size_t)cw);
}

void Sys35Engine::Impl::gfx_copy_area_sp(int sx, int sy, int w, int h, int dx, int dy, int sp) {
    int sw = w, sh = h;
    if (!check_param(&sx, &sy, &w, &h)) return;
    (void)sw; (void)sh;
    int dw = w, dh = h;
    if (!check_param(&dx, &dy, &dw, &dh)) return;
    int cw = std::min(w, dw), ch = std::min(h, dh);
    uint8_t spb = (uint8_t)sp;
    std::vector<uint8_t> tmp((size_t)cw * ch);
    for (int yy = 0; yy < ch; yy++) memcpy(&tmp[(size_t)yy * cw], dib.data() + (size_t)(sy + yy) * world_w + sx, (size_t)cw);
    for (int yy = 0; yy < ch; yy++)
        for (int xx = 0; xx < cw; xx++)
            if (tmp[(size_t)yy * cw + xx] != spb) dib[(size_t)(dy + yy) * world_w + dx + xx] = tmp[(size_t)yy * cw + xx];
}

void Sys35Engine::Impl::gfx_scaled_copy(int sx, int sy, int sw, int sh, int dx, int dy, int dw, int dh, int mirror) {
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    // clip destination
    int ddx = dx, ddy = dy, ddw = dw, ddh = dh;
    if (!check_param(&ddx, &ddy, &ddw, &ddh)) return;
    std::vector<uint8_t> tmp((size_t)ddw * ddh);
    for (int yy = 0; yy < ddh; yy++) {
        int syy = sy + (int)((long long)(ddy - dy + yy) * sh / dh);
        for (int xx = 0; xx < ddw; xx++) {
            int sxx = sx + (int)((long long)(ddx - dx + xx) * sw / dw);
            tmp[(size_t)yy * ddw + xx] = get_pixel(sxx, syy);
        }
    }
    for (int yy = 0; yy < ddh; yy++) memcpy(dib.data() + (size_t)(ddy + yy) * world_w + ddx, &tmp[(size_t)yy * ddw], (size_t)ddw);
    if (mirror) {
        // flip within destination rect
        if (mirror & 1) {
            for (int yy = 0; yy < ddh / 2; yy++)
                for (int xx = 0; xx < ddw; xx++) std::swap(dib[(size_t)(ddy + yy) * world_w + ddx + xx], dib[(size_t)(ddy + ddh - 1 - yy) * world_w + ddx + xx]);
        }
        if (mirror & 2) {
            for (int yy = 0; yy < ddh; yy++)
                for (int xx = 0; xx < ddw / 2; xx++) std::swap(dib[(size_t)(ddy + yy) * world_w + ddx + xx], dib[(size_t)(ddy + yy) * world_w + ddx + ddw - 1 - xx]);
        }
    }
}

void Sys35Engine::Impl::gfx_wrap_color(int x, int y, int w, int h, uint8_t c, int rate) {
    if (world_depth == 8 || rate <= 0) return;
    if (!check_param(&x, &y, &w, &h)) return;
    // approximate: blend palette index toward c proportionally (only meaningful for 16/24 bit worlds)
    uint8_t r = (uint8_t)((pal[c] >> 16) & 255), g = (uint8_t)((pal[c] >> 8) & 255), b = (uint8_t)(pal[c] & 255);
    int lr = (r * rate) / 255, lg = (g * rate) / 255, lb = (b * rate) / 255;
    for (int yy = y; yy < y + h; yy++) {
        for (int xx = x; xx < x + w; xx++) {
            uint8_t old = dib[(size_t)yy * world_w + xx];
            int orr = (pal[old] >> 16) & 255, og = (pal[old] >> 8) & 255, ob = pal[old] & 255;
            int nr = (orr * (255 - rate) + lr * 255) / 255, ng = (og * (255 - rate) + lg * 255) / 255, nb = (ob * (255 - rate) + lb * 255) / 255;
            int best = 0, bd = 1 << 30;
            for (int i = 0; i < 256; i++) {
                int dr = nr - (int)((pal[i] >> 16) & 255), dg = ng - (int)((pal[i] >> 8) & 255), db = nb - (int)(pal[i] & 255);
                int d = dr * dr * 30 + dg * dg * 59 + db * db * 11;
                if (d < bd) { bd = d; best = i; }
            }
            dib[(size_t)yy * world_w + xx] = (uint8_t)best;
        }
    }
}

void Sys35Engine::Impl::gfx_change_color_area(int sx, int sy, int w, int h, int dst, int src, int cnt) {
    if (world_depth != 8) return;
    if (!check_param(&sx, &sy, &w, &h)) return;
    int src_last = src + cnt, dif = dst - src;
    for (int yy = sy; yy < sy + h; yy++) {
        uint8_t* p = dib.data() + (size_t)yy * world_w + sx;
        for (int xx = 0; xx < w; xx++, p++)
            if (*p >= src && *p < src_last) *p = (uint8_t)(*p + dif);
    }
}

int Sys35Engine::Impl::gfx_flood_fill(int x, int y, uint8_t c) {
    if (!check_param_xy(&x, &y)) return -1;
    uint8_t old = get_pixel(x, y);
    if (old == c) return -1;
    std::vector<std::pair<int, int>> stk;
    stk.emplace_back(x, y);
    int minx = x, maxx = x, miny = y, maxy = y;
    while (!stk.empty()) {
        auto [px, py] = stk.back();
        stk.pop_back();
        if (px < 0 || py < 0 || px >= world_w || py >= world_h) continue;
        if (dib[(size_t)py * world_w + px] != old) continue;
        dib[(size_t)py * world_w + px] = c;
        minx = std::min(minx, px); maxx = std::max(maxx, px);
        miny = std::min(miny, py); maxy = std::max(maxy, py);
        stk.emplace_back(px + 1, py); stk.emplace_back(px - 1, py);
        stk.emplace_back(px, py + 1); stk.emplace_back(px, py - 1);
        if (stk.size() > 4000000) break;
    }
    return ((maxy - miny) * world_w + (maxx - minx));
}

int Sys35Engine::Impl::save_region(int x, int y, int w, int h) {
    if (!check_param(&x, &y, &w, &h)) return -1;
    Region r;
    r.w = w; r.h = h;
    r.data.resize((size_t)w * h);
    for (int yy = 0; yy < h; yy++) memcpy(&r.data[(size_t)yy * w], dib.data() + (size_t)(y + yy) * world_w + x, (size_t)w);
    int id = -1;
    for (int i = 0; i < (int)region_used.size(); i++) if (!region_used[i]) { id = i; break; }
    if (id < 0) { id = (int)regions.size(); regions.push_back({}); region_used.push_back(1); }
    regions[id] = std::move(r);
    region_used[id] = 1;
    return id;
}

void Sys35Engine::Impl::put_region(int id, int x, int y) {
    if (id < 0 || id >= (int)regions.size() || !region_used[id]) return;
    if (!check_param_xy(&x, &y)) return;
    Region& r = regions[id];
    for (int yy = 0; yy < r.h; yy++) {
        int dy = y + yy;
        if (dy < 0 || dy >= world_h) continue;
        for (int xx = 0; xx < r.w; xx++) {
            int dx = x + xx;
            if (dx < 0 || dx >= world_w) continue;
            dib[(size_t)dy * world_w + dx] = r.data[(size_t)yy * r.w + xx];
        }
    }
}

void Sys35Engine::Impl::restore_region(int id, int x, int y, bool destroy) {
    put_region(id, x, y);
    if (destroy) del_region(id);
}

void Sys35Engine::Impl::del_region(int id) {
    if (id < 0 || id >= (int)region_used.size()) return;
    region_used[id] = 0;
    regions[id].data.clear();
}

// ===========================================================================
// Text rendering
// ===========================================================================
std::string Sys35Engine::Impl::to_utf8_text(const std::string& raw) const {
    if (raw.empty()) return raw;
    bool ok = false;
    if (is_valid_utf8(raw)) return raw;
    std::string u = cp932_to_utf8(raw, &ok);
    if (ok) return u;
    u = gbk_to_utf8(raw, &ok);
    if (ok) return u;
    // last resort: keep as-is
    return raw;
}

int Sys35Engine::Impl::text_width(const std::string& utf8, int size) const {
    int w = 0;
    for (uint32_t cp : utf8_codepoints(utf8)) {
        if (cp == '\n' || cp == '\r') continue;
        w += (cp < 0x80) ? std::max(1, size / 2) : size;
    }
    return w;
}

// Draw UTF-8 text using the platform glyph rasterizer at palette index `col`.
int Sys35Engine::Impl::draw_string(int x, int y, const std::string& in_text, int col, int size,
                                   int* out_x, int* out_y, int* out_w, int* out_h) {
    int cx = x, cy = y;
    int start_x = x, start_y = y;
    int max_h = 0;
    if (size <= 0) size = 16;
    std::string text = to_utf8_text(in_text);
    uint8_t color = (uint8_t)col;
    bool aa = antialias;
    for (uint32_t cp : utf8_codepoints(text)) {
        if (cp == '\r') continue;
        int adv = (cp < 0x80) ? std::max(1, size / 2) : size;
        if (cp == '\t') { cx += adv * 4; continue; }
        SoftGlyph gl;
        bool have = false;
        if (o->glyph_raster_) have = o->glyph_raster_(cp, size, gl) && gl.width > 0 && gl.height > 0;
        if (have) {
            int gx = cx;
            for (int yy = 0; yy < gl.height; yy++) {
                int dy = cy + yy;
                if (dy < 0 || dy >= world_h) continue;
                for (int xx = 0; xx < gl.width; xx++) {
                    uint8_t a = gl.alpha[(size_t)yy * gl.width + xx];
                    if (a == 0) continue;
                    int dx = gx + xx;
                    if (dx < 0 || dx >= world_w) continue;
                    if (!aa || a >= 128) dib[(size_t)dy * world_w + dx] = color;
                    else if (a >= 48) {
                        // crude 8bpp blend: replace only where background is darker palette? keep simple: draw mid-alpha too
                        dib[(size_t)dy * world_w + dx] = color;
                    }
                }
            }
            if (gl.height > max_h) max_h = gl.height;
        } else {
            max_h = std::max(max_h, size);
        }
        cx += adv;
    }
    int tw = cx - start_x;
    int th = max_h > 0 ? max_h : size;
    if (out_x) *out_x = start_x;
    if (out_y) *out_y = start_y;
    if (out_w) *out_w = tw;
    if (out_h) *out_h = th;
    return tw;
}

// ===========================================================================
// CG loading / display
// ===========================================================================
int Sys35Engine::Impl::set_display_loc(const Sys35Cg& cg, int* px, int* py) {
    enum { POLICY_NOMOVE = 0, ABS_GC = 1, ABS_JC = 2, REL_GC = 3, REL_JC = 4 };
    switch (loc_policy) {
    case ABS_GC: case ABS_JC: *px = loc_x; *py = loc_y; break;
    case REL_GC: case REL_JC: *px = cg.x + loc_x; *py = cg.y + loc_y; break;
    default: *px = cg.x; *py = cg.y; break;
    }
    return 0;
}

void Sys35Engine::Impl::cg_clear_display_loc() {
    if ((loc_policy == 1 || loc_policy == 3) && (loc_policy0 == 2 || loc_policy0 == 4)) {
        loc_policy = loc_policy0;
        loc_x = loc_x0; loc_y = loc_y0;
        loc_policy0 = 0;
    } else if (loc_policy == 1 || loc_policy == 3) {
        loc_policy = 0;
    }
}

Sys35Cg* Sys35Engine::Impl::cg_loader(int no) {
    if (no < 0 || no > 65535) return nullptr;
    if (no >= (int)cg_loaded.size()) { cg_loaded.resize((size_t)no + 1, 0); cg_cache.resize((size_t)no + 1); }
    if (cg_loaded[no]) return cg_cache[no].get();
    if (!ald_open[DR_CG] || !ald[DR_CG].exists(no)) { cg_fail++; return nullptr; }
    uint32_t sz = 0;
    const uint8_t* p = ald[DR_CG].data(no, &sz);
    if (!p) { cg_fail++; return nullptr; }
    auto cg = std::make_unique<Sys35Cg>();
    if (!sys35_decode_cg(p, sz, *cg)) {
        cg_fail++;
        logf("[sys35] CG #%d decode failed (%u bytes, fmt=%d)\n", no, sz, cg->fmt);
        return nullptr;
    }
    cg_loaded[no] = 1;
    cg_cache[no] = std::move(cg);
    return cg_cache[no].get();
}

void Sys35Engine::Impl::draw_cg(Sys35Cg& cg, int dx, int dy, int sprite_color, bool alpha_blend) {
    std::lock_guard<std::mutex> lk(gfx_mu);
    if (cg.kind == Sys35Cg::Indexed) {
        for (int yy = 0; yy < cg.h; yy++) {
            int dyy = dy + yy;
            if (dyy < 0 || dyy >= world_h) continue;
            for (int xx = 0; xx < cg.w; xx++) {
                uint8_t px = cg.pic[(size_t)yy * cg.w + xx];
                if (sprite_color != -1 && (int)px == (sprite_color & 0xff)) continue;
                if (cg.has_alpha() && alpha_blend) {
                    uint8_t a = cg.alpha[(size_t)yy * cg.w + xx];
                    if (a < 128) continue;
                }
                int dxx = dx + xx;
                if (dxx < 0 || dxx >= world_w) continue;
                dib[(size_t)dyy * world_w + dxx] = px;
            }
        }
    } else {
        // true-color CG onto indexed world: nearest palette color
        for (int yy = 0; yy < cg.h; yy++) {
            int dyy = dy + yy;
            if (dyy < 0 || dyy >= world_h) continue;
            for (int xx = 0; xx < cg.w; xx++) {
                int dxx = dx + xx;
                if (dxx < 0 || dxx >= world_w) continue;
                int r, g, b;
                if (cg.kind == Sys35Cg::RGB565) {
                    uint16_t v = (uint16_t)(cg.pic[((size_t)yy * cg.w + xx) * 2] | (cg.pic[((size_t)yy * cg.w + xx) * 2 + 1] << 8));
                    r = ((v >> 11) & 31) * 255 / 31; g = ((v >> 5) & 63) * 255 / 63; b = (v & 31) * 255 / 31;
                } else {
                    r = cg.pic[((size_t)yy * cg.w + xx) * 3 + 0];
                    g = cg.pic[((size_t)yy * cg.w + xx) * 3 + 1];
                    b = cg.pic[((size_t)yy * cg.w + xx) * 3 + 2];
                }
                int best = 0, bd = 1 << 30;
                for (int i = 0; i < 256; i++) {
                    int dr = r - (int)((pal[i] >> 16) & 255), dg = g - (int)((pal[i] >> 8) & 255), db = b - (int)(pal[i] & 255);
                    int d = dr * dr * 30 + dg * dg * 59 + db * db * 11;
                    if (d < bd) { bd = d; best = i; }
                }
                dib[(size_t)dyy * world_w + dxx] = (uint8_t)best;
            }
        }
    }
}

void Sys35Engine::Impl::cg_load(int no, int flg) {
    Sys35Cg* cgp = cg_loader(no);
    if (!cgp) { logf("[sys35] cg_load(%d) failed\n", no); return; }
    Sys35Cg& cg = *cgp;
    cg_loads++;
    last_cg_w = cg.w; last_cg_h = cg.h;
    int bank = cg_vsp_pb;
    if ((cg_fflg & 1) && cg.fmt == 1) {  // VSP
        bank = (cg_vsp_pb == -1) ? cg.vsp_bank : cg_vsp_pb;
        for (size_t i = 0; i < cg.pic.size(); i++) cg.pic[i] = (uint8_t)((cg.pic[i] & 0x0f) | (bank << 4));
        if (bank != 0) {
            for (int i = 0; i < 16; i++) {
                int di = bank * 16 + i;
                if (di < 256) cg.pal[di] = cg.pal[i];
            }
        }
        if (flg != -1) flg |= (bank << 4);
    }
    if (cg_fflg & 4) {  // LOAD_PALETTE
        if (cg.fmt == 1) {
            if (bank >= 0 && bank < 16) set_palettes(cg.pal.data(), bank << 4, 16);
        } else if (cg.fmt == 2) {
            // PMS8 bank flags
            if (cg.pms_bank & 1) set_palettes(cg.pal.data() + 10, 10, 6);
            if (cg.pms_bank & (1 << 15)) set_palettes(cg.pal.data() + 240, 240, 6);
            for (int i = 1; i < 15; i++) if (cg.pms_bank & (1 << i)) set_palettes(cg.pal.data() + i * 16, i * 16, 16);
        } else if (cg.fmt == 4) {  // BMP8
            set_palettes(cg.pal.data() + 10, 10, 236);
        }
    }
    if (cg_fflg & 1) {
        int px = cg.x, py = cg.y;
        set_display_loc(cg, &px, &py);
        draw_cg(cg, px, py, flg, flg != -1);
    }
    cg_clear_display_loc();
}

void Sys35Engine::Impl::cg_get_info(int no, int* x, int* y, int* w, int* h) {
    Sys35Cg* cgp = cg_loader(no);
    if (!cgp) { *x = *y = *w = *h = 0; return; }
    int px = cgp->x, py = cgp->y;
    set_display_loc(*cgp, &px, &py);
    *x = px; *y = py; *w = cgp->w; *h = cgp->h;
}

// ===========================================================================
// Message window
// ===========================================================================
void Sys35Engine::Impl::init_msg() {
    msg = MsgState();
    for (int i = 0; i < 8; i++) {
        msg.wininfo[i].x = 100; msg.wininfo[i].y = 300; msg.wininfo[i].width = 400; msg.wininfo[i].height = 90;
        msg.wininfo[i].save = false; msg.wininfo[i].savedimg = -1;
    }
    msg.winno = 1;
    msg.wininfo[1].save = true;
    msg_cur_x = 0; msg_cur_y = 0;
    nextline_after_break = false;
    msg_frame_type = 0; msg_frame_dot = 0;
}

void Sys35Engine::Impl::draw_line_frame_msg(WinInfo& i) {
    uint8_t fc = (uint8_t)msg.frame_color, bc = (uint8_t)msg.bg_color;
    gfx_draw_rect(i.x - 8, i.y - 8, i.width + 16, i.height + 16, fc);
    gfx_draw_rect(i.x - 7, i.y - 7, i.width + 14, i.height + 14, fc);
    gfx_draw_rect(i.x - 6, i.y - 6, i.width + 12, i.height + 12, fc);
    gfx_draw_rect(i.x - 5, i.y - 5, i.width + 10, i.height + 10, bc);
    gfx_draw_rect(i.x - 4, i.y - 4, i.width + 8, i.height + 8, bc);
    gfx_draw_rect(i.x - 3, i.y - 3, i.width + 6, i.height + 6, fc);
    gfx_draw_rect(i.x - 2, i.y - 2, i.width + 4, i.height + 4, bc);
    gfx_draw_rect(i.x - 1, i.y - 1, i.width + 2, i.height + 2, bc);
}

void Sys35Engine::Impl::msg_set_location(int x, int y) {
    msg_cur_x = x; msg_cur_y = y;
    nextline_after_break = false;
}

void Sys35Engine::Impl::msg_get_location(int* x, int* y) { *x = msg_cur_x; *y = msg_cur_y; }

void Sys35Engine::Impl::msg_hit_any_key_prompt() {
    WinInfo& w = msg.wininfo[msg.winno & 7];
    int x = w.x + w.width - msg.font_size;
    int y = w.y + w.height - msg.font_size;
    draw_string(x, y, "\xE2\x96\xBC", msg.hitany_color, msg.font_size);
}

void Sys35Engine::Impl::msg_put_message(const std::string& m) {
    if (nextline_after_break) {
        hit_any_key();
        msg_next_page(true);
    }
    std::string disp = m;
    if (encoding == 0) disp = to_utf8_text(m);
    if (msg.mg_getstring) {
        if (svar_length(msg.mg_cur) == 0) svar_set(msg.mg_cur, m);
        else svar_append(msg.mg_cur, m);
    }
    texts++;
    last_text = disp;
    logf("[sys35] msg %03d:%05x %s\n", sl_page, sl_index, disp.c_str());
    if (!msg.mg_dspmsg) return;
    int drawn_w = 0;
    int w = draw_string(msg_cur_x, msg_cur_y, disp, msg.font_color, msg.font_size, nullptr, nullptr, &drawn_w, nullptr);
    msg_cur_x += w;
}

void Sys35Engine::Impl::msg_next_line() {
    if (msg.mg_getstring) {
        if (msg.mg_policyR != 1) msg.mg_cur++;
        return;
    }
    WinInfo& w = msg.wininfo[msg.winno & 7];
    msg_cur_x = w.x;
    msg_cur_y += msg.font_size + msg.line_increment;
    if (msg_cur_y + msg.font_size > w.y + w.height) nextline_after_break = true;
}

void Sys35Engine::Impl::msg_next_page(bool innerclear) {
    WinInfo& w = msg.wininfo[msg.winno & 7];
    if (innerclear) {
        if (msg.bg_transparent == 255) {
            gfx_fill_rect(w.x, w.y, w.width, w.height, (uint8_t)msg.bg_color);
        } else {
            if (w.savedimg >= 0) {
                if (msg_frame_type != 1) put_region(w.savedimg, w.x, w.y);
                else put_region(w.savedimg, w.x - 8, w.y - 8);
            }
            gfx_wrap_color(w.x, w.y, w.width, w.height, (uint8_t)msg.bg_color, msg.bg_transparent);
        }
    }
    if (msg_frame_type == 1) draw_line_frame_msg(w);
    msg_cur_x = w.x;
    msg_cur_y = w.y + msg.line_increment;
    if (nextline_after_break && msg.mg_getstring) {
        if (msg.mg_policyA == 0) msg.mg_cur = msg.mg_start;
        else if (msg.mg_policyA == 1) { msg.mg_cur++; svar_set(msg.mg_cur, ""); }
        else if (msg.mg_policyA == 2) { svar_set(msg.mg_cur, ""); msg.mg_cur++; }
    }
    nextline_after_break = false;
}

void Sys35Engine::Impl::msg_open_window(int W, int C1, int C2, int N, int M) {
    (void)C1; (void)C2;
    WinInfo& w = msg.wininfo[msg.winno & 7];
    msg_frame_type = W;
    switch (W) {
    case 0:  // EMPTY
        if (M == 0) {
            if (w.savedimg >= 0) del_region(w.savedimg);
            w.savedimg = w.save ? save_region(w.x, w.y, w.width, w.height) : -1;
        } else if (w.savedimg >= 0) put_region(w.savedimg, w.x, w.y);
        msg_frame_dot = 0;
        break;
    case 1:  // LINE
        if (M == 0) {
            if (w.savedimg >= 0) del_region(w.savedimg);
            w.savedimg = w.save ? save_region(w.x - 8, w.y - 8, w.width + 16, w.height + 16) : -1;
        } else if (w.savedimg >= 0) put_region(w.savedimg, w.x - 8, w.y - 8);
        msg_frame_dot = 8;
        break;
    case 2:  // CG
        msg_frame_dot = M;
        break;
    default:
        break;
    }
    if (M == 0) msg_next_page(N == 0);
}

void Sys35Engine::Impl::sys_add_msg(const std::string& s) {
    if (sel.in_setting) {
        if (!sel.elm.empty()) sel.elm.back() += s;
        return;
    }
    if (sact && sact->active) {
        sact->msgbuf_add(s);
        return;
    }
    if (!is_msg_out) { logf("[sys35] msg(suppressed) %s\n", s.c_str()); return; }
    msg_put_message(s);
}

std::string Sys35Engine::Impl::format_number_str(int n, int width, bool zenkaku) const {
    char buf[256];
    if (width > 0) snprintf(buf, sizeof(buf), "%*d", width, n);
    else snprintf(buf, sizeof(buf), "%d", n);
    std::string s = buf;
    if (!zenkaku) return s;
    // full-width digits (UTF-8)
    std::string out;
    for (char c : s) {
        if (c >= '0' && c <= '9') { out += (char)(0xEF); out += (char)(0xBC); out += (char)(0x90 + (c - '0')); }
        else if (c == ' ') out += "\xE3\x80\x80";
        else out.push_back(c);
    }
    return out;
}

// ===========================================================================
// Selection
// ===========================================================================
void Sys35Engine::Impl::init_sel() {
    sel = SelState();
    for (int i = 0; i < 8; i++) {
        sel.wininfo[i].x = 450; sel.wininfo[i].y = 100; sel.wininfo[i].width = 150; sel.wininfo[i].height = 100;
        sel.wininfo[i].save = false; sel.wininfo[i].savedimg = -1;
    }
    sel.winno = 1;
    sel.wininfo[1].save = true;
}

void Sys35Engine::Impl::sel_add_element(const std::string& s) {
    if (!sel.elm.empty()) sel.elm.back() += s;
}

void Sys35Engine::Impl::sel_add_ret_value(int val) {
    sel.elm.push_back(std::string());
    sel.elmv.push_back(val);
}

void Sys35Engine::Impl::sel_fix_element() {
    if (sel.elm.empty()) return;
    int len = svar_length(0);
    (void)len;
    // approximate display width in full-width units
    int w = text_width(sel.elm.back(), sel.font_size) / std::max(1, sel.font_size);
    sel.max_elem_len = std::max(sel.max_elem_len, std::max(1, w / 2));
    (void)msg_cur_x;
}

void Sys35Engine::Impl::sel_reduce(int no) {
    if ((int)sel.elm.size() > no && no >= 0) {
        sel.elm.resize(no);
        sel.elmv.resize(no);
    }
}

void Sys35Engine::Impl::sel_set_callback(int type, int page, int addr) {
    if (type == 1) { sel.cb_select_page = page; sel.cb_select_addr = addr; }
    else { sel.cb_cancel_page = page; sel.cb_cancel_addr = addr; }
}

void Sys35Engine::Impl::sel_goto(int no, int flag) {
    if (no < 1 || no > (int)sel.elmv.size()) return;
    sl_jmp_near(sel.elmv[no - 1]);
    if (flag) { sel.in_setting = false; sel.elm.clear(); sel.elmv.clear(); sel.max_elem_len = 0; }
}

void Sys35Engine::Impl::sel_returengoto(int no, int flag) {
    if (no < 1 || no > (int)sel.elmv.size()) return;
    sl_return_goto(sel.elmv[no - 1]);
    if (flag) { sel.in_setting = false; sel.elm.clear(); sel.elmv.clear(); sel.max_elem_len = 0; }
}

// selection window drawing helpers
struct SelGeom { int x, y, w, h, elem_w, elem_h, n; };

void Sys35Engine::Impl::sel_draw_element(int idx, bool enclosed) {
    // handled inline in sel_select via saved snapshot
    (void)idx; (void)enclosed;
}

void Sys35Engine::Impl::sel_select() {
    int n = (int)sel.elm.size();
    WinInfo& wi = sel.wininfo[sel.winno & 7];
    int elem_h = sel.font_size + 2;
    int rw = 4 + (sel.resize_w ? sel.font_size * sel.max_elem_len : wi.width);
    int rw_elems = 2 + (sel.resize_w ? sel.font_size * sel.max_elem_len : wi.width);
    int rh = 2 + (sel.resize_h ? elem_h * n : std::max(elem_h * n, wi.height));
    int rx = wi.x, ry = wi.y;
    // draw window
    if (sel.bg_transparent == 255) gfx_fill_rect(rx, ry, rw, rh, (uint8_t)sel.bg_color);
    else gfx_wrap_color(rx, ry, rw, rh, (uint8_t)sel.bg_color, sel.bg_transparent);
    if (sel.frame_type == 1) {
        uint8_t fc = (uint8_t)sel.frame_color, bc = (uint8_t)sel.bg_color;
        gfx_draw_rect(rx - 8, ry - 8, rw + 16, rh + 16, fc);
        gfx_draw_rect(rx - 7, ry - 7, rw + 14, rh + 14, fc);
        gfx_draw_rect(rx - 6, ry - 6, rw + 12, rh + 12, fc);
        gfx_draw_rect(rx - 5, ry - 5, rw + 10, rh + 10, bc);
        gfx_draw_rect(rx - 4, ry - 4, rw + 8, rh + 8, bc);
        gfx_draw_rect(rx - 3, ry - 3, rw + 6, rh + 6, fc);
        gfx_draw_rect(rx - 2, ry - 2, rw + 4, rh + 4, bc);
        gfx_draw_rect(rx - 1, ry - 1, rw + 2, rh + 2, bc);
    }
    for (int i = 0; i < n; i++) {
        logf("[sys35] sel[%d] %s\n", i + 1, sel.elm[i].c_str());
        draw_string(rx + 2, ry + i * elem_h + 2, sel.elm[i], sel.font_color, sel.font_size);
    }
    waits++;
    int chosen = -1;
    if (auto_click_on()) {
        sleep_ms(20);
        chosen = (sel.default_element >= 1 && sel.default_element <= n) ? sel.default_element - 1 : 0;
    } else {
        // interactive loop: keyboard or pointer
        int cur = -1, prev_key = 0;
        while (!quit) {
            int key = keywait(25, KEYWAIT_CANCELABLE);
            if (key & SYS35KEY_SPC) { cur = -1; break; }
            if (!key && prev_key == SYS35KEY_RET && cur != -1) break;
            prev_key = key;
            if (key & 0xF) {
#if 0
                if (key & 1) ...
#endif
                // use up/down only for simplicity
                if (key & SYS35KEY_DOWN) cur = (cur < 0) ? 0 : std::min(n - 1, cur + 1);
                else if (key & SYS35KEY_UP) cur = (cur < 0) ? 0 : std::max(0, cur - 1);
                if (cur >= 0) {
                    // enclose highlight
                    if (sel.enclose_type == 0) {
                        gfx_draw_rect(rx, ry + cur * elem_h, rw_elems, elem_h, (uint8_t)sel.frame_color);
                        gfx_draw_rect(rx + 1, ry + cur * elem_h + 1, rw_elems, elem_h, (uint8_t)sel.frame_color);
                    } else if (sel.enclose_type == 1) {
                        gfx_draw_rect(rx, ry + cur * elem_h, rw_elems, elem_h, 255);
                    } else if (sel.enclose_type == 2) {
                        gfx_fill_rect(rx, ry + cur * elem_h, rw_elems, elem_h, (uint8_t)sel.font_color);
                        draw_string(rx + 2, ry + cur * elem_h + 2, sel.elm[cur], sel.bg_color, sel.font_size);
                    }
                }
            } else {
                int mx = mouse_x, my = mouse_y;
                if (my >= ry && my < ry + n * elem_h && mx >= rx && mx < rx + rw_elems) {
                    cur = (my - ry) / elem_h;
                    if (cur >= 0 && cur < n) {
                        if (sel.enclose_type == 0) {
                            gfx_draw_rect(rx, ry + cur * elem_h, rw_elems, elem_h, (uint8_t)sel.frame_color);
                            gfx_draw_rect(rx + 1, ry + cur * elem_h + 1, rw_elems, elem_h, (uint8_t)sel.frame_color);
                        } else if (sel.enclose_type == 1) {
                            gfx_draw_rect(rx, ry + cur * elem_h, rw_elems, elem_h, 255);
                        } else if (sel.enclose_type == 2) {
                            gfx_fill_rect(rx, ry + cur * elem_h, rw_elems, elem_h, (uint8_t)sel.font_color);
                            draw_string(rx + 2, ry + cur * elem_h + 2, sel.elm[cur], sel.bg_color, sel.font_size);
                        }
                    }
                }
            }
            sleep_ms(10);
        }
        chosen = cur;
    }
    int target = (chosen >= 0 && chosen < n) ? sel.elmv[chosen] : -1;
    int cb_sel_page = sel.cb_select_page, cb_sel_addr = sel.cb_select_addr;
    int cb_can_page = sel.cb_cancel_page, cb_can_addr = sel.cb_cancel_addr;
    sel.elm.clear();
    sel.elmv.clear();
    sel.max_elem_len = 0;
    sel.in_setting = false;
    if (sel.clear_msg) msg_next_page(true);
    if (target >= 0) {
        sl_jmp_near(target);
        if (cb_sel_page != 0) sl_call_far2(cb_sel_page - 1, cb_sel_addr);
        sel.last_selected = chosen + 1;
    } else {
        sl_jmp_near(sl_index);
        if (cb_can_page != 0) sl_call_far2(cb_can_page - 1, cb_can_addr);
        sel.last_selected = 0;
    }
    logf("[sys35] select done -> %d\n", chosen >= 0 ? chosen + 1 : 0);
}

// ===========================================================================
// Input helpers (called from VM thread)
// ===========================================================================
void Sys35Engine::Impl::sleep_ms(int ms) {
    if (ms < 0) ms = 0;
    if (ms == 0) { std::this_thread::yield(); return; }
    std::unique_lock<std::mutex> lk(in_mu);
    in_cv.wait_for(lk, std::chrono::milliseconds(ms), [&] { return quit.load(); });
}

void Sys35Engine::Impl::push_key_bits(int bits) {
    std::lock_guard<std::mutex> lk(in_mu);
    key_latch |= bits;
    in_cv.notify_all();
}

void Sys35Engine::Impl::set_key_bits(int bits, bool down) {
    std::lock_guard<std::mutex> lk(in_mu);
    if (down) { key_down |= bits; key_latch |= bits; }
    else key_down &= ~bits;
    in_cv.notify_all();
}

int Sys35Engine::Impl::get_input_info() {
    std::lock_guard<std::mutex> lk(in_mu);
    return key_down & 0xff;
}

int Sys35Engine::Impl::get_key_info() {
    std::lock_guard<std::mutex> lk(in_mu);
    return key_down & 0xff;
}

int Sys35Engine::Impl::get_mouse_info(int* x, int* y, bool dibgeo) {
    std::lock_guard<std::mutex> lk(in_mu);
    if (x) *x = mouse_x + (dibgeo ? view_x : 0);
    if (y) *y = mouse_y + (dibgeo ? view_y : 0);
    int m = 0;
    if (key_down & SYS35KEY_RET) m |= SYS35KEY_RET;
    if (key_down & SYS35KEY_SPC) m |= SYS35KEY_SPC;
    return m;
}

int Sys35Engine::Impl::keywait(int msec, unsigned flags) {
    if (quit) return 0;
    if (auto_click_on()) {
        // Autoplay emulates a periodic click: alternate press/release so that polling
        // loops ("wait for press", "wait for release", "wait until timeout") all make progress.
        long long n = auto_tick++;
        if (msec < 2000) sleep_ms(std::min(std::max(msec, 4), 12));
        else sleep_ms(6);
        if (n & 1) return 0;
        if (flags & KEYWAIT_CANCELABLE) return SYS35KEY_RET;
        if (msec >= 600000 || msec < 0) return SYS35KEY_RET;
        return 0;
    }
    std::unique_lock<std::mutex> lk(in_mu);
    auto ready = [&] { return quit.load() || key_down != 0 || key_latch != 0; };
    if (msec >= 600000 || msec < 0) in_cv.wait(lk, ready);
    else in_cv.wait_for(lk, std::chrono::milliseconds(msec), ready);
    if (quit) return 0;
    int k = (key_down | key_latch) & 0xff;
    key_latch = 0;
    return k;
}

void Sys35Engine::Impl::hit_any_key() {
    msg_hit_any_key_prompt();
    if (auto_click_on()) { sleep_ms(8); return; }
    int key = 0;
    const int ignore_mask = 0xffffffff;
    const int release_mask = SYS35KEY_RET;
    while (!quit && !(key & ignore_mask)) key = keywait(100, KEYWAIT_CANCELABLE | KEYWAIT_SKIPPABLE);
    while (!quit && (key & release_mask)) key = keywait(100, KEYWAIT_CANCELABLE | KEYWAIT_SKIPPABLE);
}

void Sys35Engine::Impl::key_releasewait(int key, bool zi) {
    if (auto_click_on()) return;
    int mask = zi ? SYS35KEY_RET : 0xffffffff;
    while (!quit && (key & mask)) key = keywait(50, KEYWAIT_NONCANCELABLE);
}

// ===========================================================================
// VM thread
// ===========================================================================
void Sys35Engine::Impl::vm_main() {
    t0 = std::chrono::steady_clock::now();
    logf("[sys35] VM start: variant=%s page=%d index=%x s380=%d\n", variant.c_str(), sl_page, sl_index, (int)is_s380);
    try {
        while (!quit.load()) {
            exec_command();
            if ((o->exec_count_ & 0x3ff) == 0) sync_stats();
        }
    } catch (const std::exception& e) {
        fatal(std::string("VM exception: ") + e.what());
    } catch (...) {
        fatal("VM unknown exception");
    }
    sync_stats();
    o->quit_ = true;
    quit = true;
    in_cv.notify_all();
}

// ===========================================================================
// File discovery helpers
// ===========================================================================
struct DirFiles {
    std::vector<std::string> names;  // actual names
    std::string find_ci(const std::string& lower_wanted) const {
        for (const auto& n : names) {
            std::string l = n;
            for (char& c : l) c = (char)tolower((unsigned char)c);
            if (l == lower_wanted) return n;
        }
        return std::string();
    }
    bool any_ci(const std::string& suffix, std::string* out = nullptr) const {
        for (const auto& n : names) {
            std::string l = n;
            for (char& c : l) c = (char)tolower((unsigned char)c);
            if (l.size() >= suffix.size() && l.compare(l.size() - suffix.size(), suffix.size(), suffix) == 0) {
                if (out) *out = n;
                return true;
            }
        }
        return false;
    }
};

static void scan_dir_files(const std::string& root, DirFiles& out) {
    std::vector<DirEntry> ents;
    if (!list_dir_utf8(root, ents)) return;
    for (const auto& e : ents) if (!e.is_dir) out.names.push_back(e.name);
}

int Sys35Engine::probe(const GameSource& src) const {
    DirFiles df;
    scan_dir_files(src.root, df);
    if (df.names.empty()) return 0;
    std::string dummy;
    // System 3.0 ".dat" flavor (Rance 4.1 / 4.2): ACG.DAT + ADISK.DAT + BCG/CCG.DAT
    bool acg = !df.find_ci("acg.dat").empty();
    bool adisk = !df.find_ci("adisk.dat").empty();
    bool bcg = !df.find_ci("bcg.dat").empty();
    bool ccg = !df.find_ci("ccg.dat").empty();
    if (acg && adisk && (bcg || ccg)) {
        int score = 80;
        if (!df.find_ci("amus.dat").empty()) score += 5;
        if (!df.find_ci("gaiji.dat").empty()) score += 5;
        if (!df.find_ci("msgskip.dat").empty()) score += 3;
        return std::min(score, 95);
    }
    // System 3.9 ALD flavor (Rance 4 / 5D): System39.ain + *SA.ALD (or ADISK.ALD).
    // System4 (AI2) titles also ship .ain/.ald/.asd but have no System39.ain, so requiring it
    // keeps this engine from claiming them.
    bool has_sys39 = !df.find_ci("system39.ain").empty();
    bool sa_ald = df.any_ci("sa.ald") || !df.find_ci("adisk.ald").empty();
    if (has_sys39 && (sa_ald || df.any_ci(".ald"))) {
        int score = sa_ald ? 70 : 55;
        score += 15;
        if (df.any_ci("ga.ald")) score += 5;
        if (df.any_ci("wa.ald")) score += 2;
        if (!df.find_ci(".xsys35rc").empty()) score += 3;
        if (df.any_ci("sleep.asd")) score += 2;
        return std::min(score, 97);
    }
    return 0;
}

// Load the static resources of the s39 variant. Returns false with err on failure.
bool Sys35Engine::load_resources(const std::string& dir, std::string* err) {
    return start(GameSource{dir, nullptr, nullptr}, err) || (err && !err->empty());
}

bool Sys35Engine::start(const GameSource& src, std::string* err) {
    Impl& I = *impl_;
    I.root = src.root;
    root_ = src.root;
    I.errmsg.clear();
    error_.clear();
    logbuf_.clear();
    I.quit = false;
    I.restart = false;
    I.started = false;
    if (I.s3_thread.joinable()) {
        I.quit = true;
        I.s3_thread.join();
        I.quit = false;
    }
    I.s3.reset();
    I.sact.reset();
    I.sl_page = -1;
    I.sl_index = 0;
    I.sco.clear();
    I.stack.clear();
    exec_count_ = 0;
    I.texts = I.cg_loads = I.cg_fail = I.unknown = I.waits = 0;
    I.last_text.clear();

    DirFiles df;
    scan_dir_files(root_, df);
    if (df.names.empty()) {
        error_ = "sys35: empty or unreadable directory";
        if (err) *err = error_;
        return false;
    }
    bool acg = !df.find_ci("acg.dat").empty();
    bool adisk = !df.find_ci("adisk.dat").empty();
    bool bcg = !df.find_ci("bcg.dat").empty();
    bool ccg = !df.find_ci("ccg.dat").empty();

    if (acg && adisk && (bcg || ccg)) {
        // ---- System 3.0 ".dat" flavor (Rance 4.1 / 4.2) ----
        I.variant = "dat";
        I.has_ain = false;
        // Load the flat archives into memory for inspection (no VM for this flavor yet).
        I.ald_open[DR_SCO] = false;
        std::string acgname = df.find_ci("acg.dat"), bcgname = df.find_ci("bcg.dat"), ccgname = df.find_ci("ccg.dat");
        std::string adiskname = df.find_ci("adisk.dat");
        std::vector<uint8_t> raw;
        int acg_entries = 0, bcg_entries = 0, ccg_entries = 0, adisk_entries = 0;
        auto count_offsets = [](const std::string& name, int skip0) -> int {
            // old ACG/ADISK format: u16 offset table terminated by 0 entry
            (void)name; (void)skip0; return 0;
        };
        (void)count_offsets;
        // ACG/BCG/CCG: uint16 LE offset table (byte offset / 2?), terminated by 0000
        auto count_dat = [&](const std::string& nm) -> int {
            if (nm.empty()) return 0;
            std::vector<uint8_t> d;
            if (!read_file_utf8(root_ + "/" + nm, d) || d.size() < 4) return 0;
            int n = 0;
            for (size_t p = 0; p + 1 < d.size() && p < 0x10000; p += 2) {
                if (d[p] == 0 && d[p + 1] == 0) break;
                if ((d[p] | (d[p + 1] << 8)) == 0) break;
                n++;
            }
            return n;
        };
        acg_entries = count_dat(acgname);
        bcg_entries = count_dat(bcgname);
        ccg_entries = count_dat(ccgname);
        if (!adiskname.empty()) {
            std::vector<uint8_t> d;
            if (read_file_utf8(root_ + "/" + adiskname, d)) adisk_entries = (int)std::min<size_t>(d.size(), 9999);
        }
        I.logf("[sys35] dat-flavor (System3.0 .DAT): ACG=%s entries=%d BCG=%d(%d) CCG=%d(%d) ADISK=%d(%d bytes)\n",
             acgname.c_str(), acg_entries, bcg ? 1 : 0, bcg_entries, ccg ? 1 : 0, ccg_entries, !adiskname.empty(), adisk_entries);
        // System 3.0 VM + graphics (Rance 4.1 / 4.2)
        std::string ininame = df.find_ci("system3.ini");
        if (!ininame.empty()) {
            std::vector<uint8_t> raw;
            if (read_file_utf8(root_ + "/" + ininame, raw)) {
                std::string s((const char*)raw.data(), raw.size());
                size_t tp = s.find("title");
                if (tp != std::string::npos) {
                    size_t eq = s.find('=', tp);
                    if (eq != std::string::npos) {
                        size_t e = s.find_first_of("\r\n", eq);
                        std::string t = s.substr(eq + 1, e == std::string::npos ? std::string::npos : e - eq - 1);
                        size_t a = t.find_first_not_of(" \t");
                        if (a != std::string::npos) t.erase(0, a);
                        while (!t.empty() && (t.back() == ' ' || t.back() == '\t')) t.pop_back();
                        I.game_title_utf8 = t;
                    }
                }
            }
        }
        st_.sco_pages = adisk_entries;
        st_.cg_entries = acg_entries + bcg_entries + ccg_entries;
        I.s3 = std::make_shared<Sys35S3>(&I, root_);
        if (!I.s3->init()) {
            error_ = "sys35: System 3.0 ADISK.DAT initialization failed";
            if (err) *err = error_;
            I.s3.reset();
            return false;
        }
        I.sync_stats();
        started_ = true;
        if (err) err->clear();
        I.s3_thread = std::thread([&I]() { I.s3->vm_main(); });
        return true;
    }

    // ---- System 3.9 ALD flavor (S380 scenario + System39.ain) ----
    I.variant = "s39";
    std::vector<std::string> by_type[DR_MAX];
    for (const auto& n : df.names) {
        std::string l = n;
        for (char& c : l) c = (char)tolower((unsigned char)c);
        if (l.size() < 6 || l.compare(l.size() - 4, 4, ".ald") != 0) continue;
        char ct = (char)toupper((unsigned char)l[l.size() - 6]);
        char cv = (char)toupper((unsigned char)l[l.size() - 5]);
        int t = -1;
        switch (ct) {
        case 'S': t = DR_SCO; break;
        case 'G': t = DR_CG; break;
        case 'W': t = DR_WAVE; break;
        case 'M': t = DR_MIDI; break;
        case 'D': t = DR_DATA; break;
        case 'R': t = DR_RSC; break;
        case 'B': t = DR_BGM; break;
        default: break;
        }
        if (t < 0 || cv < 'A' || cv > 'G') continue;
        by_type[t].push_back(root_ + "/" + n);
    }
    // volumes are already sorted by directory listing; sort by name to be safe (vol letters)
    for (int t = 0; t < DR_MAX; t++) {
        std::sort(by_type[t].begin(), by_type[t].end());
        I.ald_open[t] = false;
        if (!by_type[t].empty()) {
            I.ald[t].open(by_type[t]);
            I.ald_open[t] = I.ald[t].nr_files > 0;
        }
    }
    if (!I.ald_open[DR_SCO]) {
        error_ = "sys35: no scenario ALD (*SA.ALD) found";
        if (err) *err = error_;
        return false;
    }
    // System39.ain
    I.has_ain = false;
    std::string ainname = df.find_ci("system39.ain");
    if (ainname.empty()) ainname = df.find_ci("system39.ain");
    if (!ainname.empty()) {
        std::string aerr;
        I.has_ain = I.ain.parse_file(root_ + "/" + ainname, &aerr);
        if (!I.has_ain) I.logf("[sys35] System39.ain parse failed: %s\n", aerr.c_str());
    }
    I.init_vars();
    I.reset_gfx();
    I.init_palette();
    I.init_msg();
    I.init_sel();
    I.is_s380 = false;
    I.patch_ec = true;
    I.fnctbl_page.assign(1024, 0);
    I.fnctbl_index.assign(1024, 0);
    for (int i = 0; i < 257; i++) I.counters[i] = Counter();
    I.encoding = 0;
    I.hankaku_mode = 0;
    I.is_msg_out = true;
    I.game_title_utf8.clear();
    I.datatbl.clear();
    I.datatbl_pos = 0;
    I.fnc_return_value = 0;
    I.scenario_version = 0;
    I.rng_state = 0x12345678u;
    I.loc_policy = I.loc_policy0 = 0;
    I.loc_x = I.loc_y = I.loc_x0 = I.loc_y0 = 0;
    I.key_down = 0;
    I.key_latch = 0;
    {
        std::lock_guard<std::mutex> lk(I.in_mu);
        I.key_down = 0;
        I.key_latch = 0;
        I.mouse_x = 320;
        I.mouse_y = 240;
    }
    I.waitcancel_key = 0;

    if (!I.sl_jmp_far(0)) {
        error_ = "sys35: cannot load scenario page 0";
        if (err) *err = error_;
        return false;
    }
    I.is_s380 = I.sco.size() >= 4 && memcmp(I.sco.data(), "S380", 4) == 0;
    I.logf("[sys35] s39 variant: novas=%d pages=%d cg=%d wav=%d bgm=%d ain=%d (vars=%d msgs=%d dlls=%d fnc=%d) magic=%.4s s380=%d entry=%x\n",
         I.ald_open[DR_SCO] ? I.ald[DR_SCO].nr_files : 0, I.ald_open[DR_SCO] ? I.ald[DR_SCO].nr_files : 0,
         I.ald_open[DR_CG] ? I.ald[DR_CG].nr_files : 0, I.ald_open[DR_WAVE] ? I.ald[DR_WAVE].nr_files : 0,
         I.ald_open[DR_BGM] ? I.ald[DR_BGM].nr_files : 0, (int)I.has_ain, (int)I.ain.vars.size(), (int)I.ain.msgs.size(),
         (int)I.ain.dlls.size(), (int)I.ain.fnc.size(), I.sco.size() >= 4 ? (const char*)I.sco.data() : "????", (int)I.is_s380,
         I.sl_index);
    I.sync_stats();
    I.started = true;
    started_ = true;
    if (err) err->clear();
    I.vm_thread = std::thread([&I]() { I.vm_main(); });
    return true;
}

void Sys35Engine::set_auto_click(bool v) {
    auto_click_ = v;
    if (impl_) impl_->auto_click_ext = v;
}

bool Sys35Engine::step(Frame& frame, AudioChunk& audio) {
    Impl& I = *impl_;
    if (!started_) return false;
    if (I.variant == "dat") {
        if (I.s3 && I.s3->capture(frame.rgba, &frame.width, &frame.height, nullptr, nullptr)) {
            audio.sample_rate = 0;
            audio.channels = 2;
            audio.pcm.clear();
            I.sync_stats();
            return true;
        }
        return false;
    }
    if (I.sact && I.sact->active) {
        int vw = I.view_w > 0 ? I.view_w : I.world_w;
        int vh = I.view_h > 0 ? I.view_h : I.world_h;
        if (vw > 0 && vh > 0 && I.sact->capture(I.view_x, I.view_y, vw, vh, frame.rgba)) {
            frame.width = vw;
            frame.height = vh;
            audio.sample_rate = 0;
            audio.channels = 2;
            audio.pcm.clear();
            I.sync_stats();
            return true;
        }
    }
    std::lock_guard<std::mutex> lk(I.gfx_mu);
    int vw = I.view_w > 0 ? I.view_w : I.world_w;
    int vh = I.view_h > 0 ? I.view_h : I.world_h;
    if (vw <= 0 || vh <= 0) return false;
    frame.width = vw;
    frame.height = vh;
    frame.rgba.assign((size_t)vw * vh * 4, 0);
    for (int y = 0; y < vh; y++) {
        int sy = I.view_y + y;
        if (sy < 0 || sy >= I.world_h) continue;
        uint8_t* dst = frame.rgba.data() + (size_t)y * vw * 4;
        const uint8_t* row = I.dib.data() + (size_t)sy * I.world_w;
        for (int x = 0; x < vw; x++) {
            int sx = I.view_x + x;
            uint8_t idx = (sx >= 0 && sx < I.world_w) ? row[sx] : 0;
            uint32_t c = I.pal[idx];
            dst[x * 4 + 0] = (uint8_t)((c >> 16) & 255);
            dst[x * 4 + 1] = (uint8_t)((c >> 8) & 255);
            dst[x * 4 + 2] = (uint8_t)(c & 255);
            dst[x * 4 + 3] = 255;
        }
    }
    audio.sample_rate = 0;
    audio.channels = 2;
    audio.pcm.clear();
    I.sync_stats();
    return true;
}

bool Sys35Engine::snapshot_rgba(std::vector<uint8_t>& rgba, int* w, int* h) const {
    Impl& I = *impl_;
    if (!started_) return false;
    if (I.variant == "dat" && I.s3) {
        int vw = 0, vh = 0;
        if (I.s3->capture(rgba, &vw, &vh, nullptr, nullptr)) {
            if (w) *w = vw;
            if (h) *h = vh;
            return true;
        }
    }
    if (I.sact && I.sact->active) {
        int vw = I.view_w > 0 ? I.view_w : I.world_w;
        int vh = I.view_h > 0 ? I.view_h : I.world_h;
        if (vw > 0 && vh > 0 && I.sact->capture(I.view_x, I.view_y, vw, vh, rgba)) {
            if (w) *w = vw;
            if (h) *h = vh;
            return true;
        }
    }
    std::lock_guard<std::mutex> lk(const_cast<Impl&>(I).gfx_mu);
    int vw = I.view_w > 0 ? I.view_w : I.world_w;
    int vh = I.view_h > 0 ? I.view_h : I.world_h;
    rgba.assign((size_t)vw * vh * 4, 0);
    for (int y = 0; y < vh; y++) {
        int sy = I.view_y + y;
        if (sy < 0 || sy >= I.world_h) continue;
        uint8_t* dst = rgba.data() + (size_t)y * vw * 4;
        const uint8_t* row = I.dib.data() + (size_t)sy * I.world_w;
        for (int x = 0; x < vw; x++) {
            int sx = I.view_x + x;
            uint8_t idx = (sx >= 0 && sx < I.world_w) ? row[sx] : 0;
            uint32_t c = I.pal[idx];
            dst[x * 4 + 0] = (uint8_t)((c >> 16) & 255);
            dst[x * 4 + 1] = (uint8_t)((c >> 8) & 255);
            dst[x * 4 + 2] = (uint8_t)(c & 255);
            dst[x * 4 + 3] = 255;
        }
    }
    if (w) *w = vw;
    if (h) *h = vh;
    return true;
}

void Sys35Engine::input(int key, bool down) {
    Impl& I = *impl_;
    I.sact_on_input(key, down);
    if (I.s3) I.s3->on_input(key, down);
    if (!down) {
        int bit = 0;
        switch (key) {
        case 0: bit = SYS35KEY_RET; break;
        case 1: bit = SYS35KEY_ESC | SYS35KEY_SPC; break;
        case 2: bit = SYS35KEY_UP; break;
        case 3: bit = SYS35KEY_DOWN; break;
        case 4: bit = SYS35KEY_LEFT; break;
        case 5: bit = SYS35KEY_RIGHT; break;
        case 6: bit = SYS35KEY_TAB; break;
        case 8: I.auto_click_ext = false; return;
        default: return;
        }
        I.set_key_bits(bit, false);
        return;
    }
    switch (key) {
    case 0: I.set_key_bits(SYS35KEY_RET, true); break;
    case 1: I.set_key_bits(SYS35KEY_ESC | SYS35KEY_SPC, true); break;
    case 2: I.set_key_bits(SYS35KEY_UP, true); break;
    case 3: I.set_key_bits(SYS35KEY_DOWN, true); break;
    case 4: I.set_key_bits(SYS35KEY_LEFT, true); break;
    case 5: I.set_key_bits(SYS35KEY_RIGHT, true); break;
    case 6: I.set_key_bits(SYS35KEY_TAB, true); break;
    case 8: I.auto_click_ext = true; I.in_cv.notify_all(); break;
    default: break;
    }
}

void Sys35Engine::set_pointer(int x, int y) {
    Impl& I = *impl_;
    {
        std::lock_guard<std::mutex> lk(I.in_mu);
        I.mouse_x = x;
        I.mouse_y = y;
    }
    if (I.s3) { I.s3->mouse_x = x; I.s3->mouse_y = y; }
    if (I.sact && I.sact->active) {
        SactEvent e;
        e.type = SactEvent::MOTION;
        e.x = x; e.y = y;
        I.sact->push_event(e);
        I.in_cv.notify_all();
    }
}

void Sys35Engine::run_slice(int max_cmds) {
    (void)max_cmds;
}

std::string Sys35Engine::debug_history(int n) const {
    const Impl& I = *impl_;
    std::string h;
    char b[48];
    if (n > 16384) n = 16384;
    int cnt = std::min(I.hist_n, n);
    for (int i = I.hist_n - cnt; i < I.hist_n; i++) {
        if (i < 0) continue;
        snprintf(b, sizeof(b), "%d:%x:%02x ", I.hist[i & 16383].page, I.hist[i & 16383].idx, I.hist[i & 16383].c);
        h += b;
    }
    return h;
}

Sys35Engine::Sys35Engine() : impl_(new Impl()) {
    impl_->o = this;
    impl_->t0 = std::chrono::steady_clock::now();
    impl_->sysVar.reset(new uint16_t[SYSVAR_MAX]());
    impl_->attrs.reset(new VarAttr[SYSVAR_MAX]());
    impl_->svar_init(STRVAR_MAX - 1);
}

Sys35Engine::~Sys35Engine() {
    if (impl_) {
        impl_->quit = true;
        impl_->in_cv.notify_all();
        if (impl_->s3_thread.joinable()) impl_->s3_thread.join();
        if (impl_->vm_thread.joinable()) impl_->vm_thread.join();
    }
}

// Static registration (id "sys35")
REGISTER_ENGINE(Sys35Engine, "sys35", "AliceSoft System35/39");

}  // namespace vgemu
