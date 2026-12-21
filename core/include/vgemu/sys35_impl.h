// VGEmu core — sys35 engine internals (shared between sys35_engine.cpp and sys35_vm.cpp).
// Private header; not part of the public engine API.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "vgemu/engine.h"
#include "vgemu/fsutil.h"
#include "vgemu/sys35.h"
#include "vgemu/game_config.h"
#include "vgemu/sys35_audio.h"
#include "vgemu/zip.h"

namespace vgemu {
namespace s35 {

constexpr int SYSVAR_MAX = 65537;
constexpr int STRVAR_MAX = 5000;
constexpr int SYSVARLONG_MAX = 128;
constexpr int PAGE_MAX = 256;

constexpr int SYS35KEY_UP = 1, SYS35KEY_DOWN = 2, SYS35KEY_LEFT = 4, SYS35KEY_RIGHT = 8;
constexpr int SYS35KEY_RET = 16, SYS35KEY_SPC = 32, SYS35KEY_ESC = 64, SYS35KEY_TAB = 128;
constexpr unsigned KEYWAIT_NONCANCELABLE = 0, KEYWAIT_CANCELABLE = 1, KEYWAIT_SKIPPABLE = 2;

constexpr uint8_t STACK_FARCALL = 0xFF, STACK_NEARCALL = 0xEE, STACK_VARIABLE = 0xDD;
constexpr uint8_t STACK_TEXTCOLOR = 0xCC, STACK_TEXTSIZE = 0xBB, STACK_TEXTLOC = 0xAA;

// archive types (ald_[type])
enum { DR_SCO = 0, DR_CG = 1, DR_WAVE = 2, DR_MIDI = 3, DR_DATA = 4, DR_RSC = 5, DR_BGM = 6, DR_MAX = 7 };

inline uint16_t rd16le(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
inline uint32_t rd32le(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

struct VarPage {
    int size = 0;
    bool saveflag = false;
    std::unique_ptr<uint16_t[]> value;
};

struct VarAttr {
    uint16_t* pointvar = nullptr;
    int page = 0;
    int offset = 0;
};

struct VarRef {
    int var = 0, page = 0, index = 0;
};

struct WinInfo {
    int x = 0, y = 0, width = 0, height = 0;
    bool save = false;
    int savedimg = -1;
};

struct EItem {
    int x = 0, y = 0, w = 0, h = 0, pal = 0;
};

struct Counter {
    uint32_t base = 0;
    int divisor = 1;
    int offset = 0;
};

}  // namespace s35

struct SactState;
struct Sys35S3;

// Thread-safe hand-off of log lines from background AMUS render workers to the engine log.
struct AmusLogBuf {
    std::mutex mu;
    std::string pending;
};

struct Sys35Engine::Impl {
    Sys35Engine* o = nullptr;
    std::string root;
    bool log_enabled = false;
    // External config (vgemu_config.json / VGEMU_TEXT_ENCODING / VGEMU_FONT_FILE), read per start().
    vgemu::VgemuConfig game_cfg;
    std::mutex log_mu;  // serialises logf() between the VM thread and AMUS render threads
    std::shared_ptr<AmusLogBuf> log_pending = std::make_shared<AmusLogBuf>();
    void flush_pending_log();
    long long cfg_text_decodes = 0, cfg_text_fallbacks = 0;
    std::string cfg_font_path, cfg_font_family;
    std::shared_ptr<SactState> sact;  // SACT sprite/CG/message module (Rance5D etc.)
    std::shared_ptr<Sys35S3> s3;      // System 3.0 .DAT VM + graphics (Rance 4.1/4.2)
    std::shared_ptr<Sys35Audio> audio; // shared PCM/MP3 mixer (BGM + SE), output pulled by step()
    std::thread s3_thread;

    long long now_ms() const {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    }
    bool sact_glyph(uint32_t cp, int size, SoftGlyph& g) const;
    void sact_on_input(int key, bool down);

    // ---------------- archives ----------------
    Sys35Ald ald[s35::DR_MAX];
    bool ald_open[s35::DR_MAX] = {false};
    Sys35Ain ain;
    bool has_ain = false;
    std::string variant;  // "s39" | "dat"

    // ---------------- variables ----------------
    std::unique_ptr<uint16_t[]> sysVar;
    std::unique_ptr<s35::VarAttr[]> attrs;
    s35::VarPage varPage[s35::PAGE_MAX];
    double longVar[s35::SYSVARLONG_MAX] = {0};
    std::vector<std::string> strVar;

    // ---------------- scenario ----------------
    std::vector<uint8_t> sco;
    int sl_page = -1;
    int sl_index = 0;
    std::vector<uint8_t> stack;
    bool is_s380 = false;
    std::vector<uint8_t> datatbl;
    size_t datatbl_pos = 0;
    int fnc_return_value = 0;
    int scenario_version = 0;
    bool patch_ec = true;
    bool patch_emen = false;
    bool patch_g0 = false;
    std::string strbuf;
    char term_ = 0;  // string terminator for the current command (':' for letter forms, 0 for slash forms)

    // ---------------- graphics (guarded by gfx_mu) ----------------
    std::mutex gfx_mu;
    int world_w = 640, world_h = 480, world_depth = 8;
    std::vector<uint8_t> dib;    // 8-bit indexed world (world_w * world_h)
    std::vector<uint8_t> alpha;  // alpha plane when depth > 8
    uint32_t pal[256] = {0};     // system palette: 0xRRGGBB
    int view_x = 0, view_y = 0, view_w = 640, view_h = 480;
    bool need_update = true;
    bool fade_outed = false;
    int font_weight_bold = 1;
    int font_type = 0;
    int text_deco_type = 0;
    int text_deco_color = 0;
    bool antialias = true;
    bool pal_changed = false;
    int cursor_move_time = 50;
    bool msgskip_active = false;

    // CG loader state
    int cg_vsp_pb = -1;
    int cg_fflg = 7;
    int cg_brightness = 255;
    int loc_policy = 0, loc_x = 0, loc_y = 0;
    int loc_policy0 = 0, loc_x0 = 0, loc_y0 = 0;
    std::vector<std::unique_ptr<Sys35Cg>> cg_cache;
    std::vector<uint8_t> cg_loaded;

    // saved regions (message window backups)
    struct Region {
        int w = 0, h = 0;
        std::vector<uint8_t> data;
    };
    std::vector<Region> regions;
    std::vector<uint8_t> region_used;

    // ---------------- message ----------------
    struct MsgState {
        int font_size = 16, font_color = 255, frame_color = 255, bg_color = 0;
        int hitany_color = 255, bg_transparent = 255, line_increment = 2, winno = 1;
        s35::WinInfo wininfo[8];
        bool mg_getstring = false, mg_dspmsg = true;
        int mg_start = 1, mg_cur = 1, mg_policyR = 0, mg_policyA = 0;
        bool auto_page_change = true;
    } msg;
    int msg_cur_x = 0, msg_cur_y = 0;
    int msg_frame_type = 0, msg_frame_dot = 0;
    bool nextline_after_break = false;
    bool is_msg_out = true;
    bool messagewait_enable = false, messagewait_cancelled = false;
    int messagewait_time = 0;
    bool messagewait_cancel = false;
    std::string game_title_utf8;
    int hankaku_mode = 0;
    int encoding = 0;  // 0=SJIS 1=UTF8 2=...

    // ---------------- selection ----------------
    struct SelState {
        int font_size = 16, font_color = 255, frame_color = 255, bg_color = 0, bg_transparent = 255;
        int enclose_color = 255, selected_color = 0, enclose_type = 0;
        int frame_type = 0, frame_cg_top = 0, frame_cg_mid = 0, frame_cg_bot = 0, frame_dot = 0;
        bool clear_msg = true, resize_w = false, resize_h = true;
        int winno = 1;
        s35::WinInfo wininfo[8];
        bool in_setting = false;
        std::vector<std::string> elm;
        std::vector<int> elmv;
        int max_elem_len = 0;
        int default_element = 1;
        int last_selected = 0;
        int cb_select_page = 0, cb_select_addr = 0, cb_cancel_page = 0, cb_cancel_addr = 0;
    } sel;

    // effect dialog table (ES/EC/EG/EM/EN)
    s35::EItem etbl[100];
    uint16_t* f6idx[256] = {nullptr};
    int clip_x = 0, clip_y = 0, clip_w = 0, clip_h = 0;

    // SLG unit map (VC/VP/VS/VG/VF/VR/VW/VE/VT/VH ...)
    int um_pages = 0, um_x0 = 0, um_y0 = 0, um_cx = 0, um_cy = 0, um_cxu = 0, um_cyu = 0;
    std::vector<uint16_t> unitmap;
    struct UmSrc { int x0 = 0, y0 = 0, nx = 0, ny = 0, spcol = 256; bool enable = false, use_ttp = false; int ttp = 0; };
    std::vector<UmSrc> um_src;
    uint16_t* um_at(int page, int type, int x, int y);
    int va_curx[20] = {0}, va_cury[20] = {0}, va_state[20] = {0}, va_cut[20] = {0};
    int va_startx[20] = {0}, va_starty[20] = {0}, va_endx[20] = {0}, va_endy[20] = {0};
    int va_w[20] = {0}, va_h[20] = {0}, va_pat[20] = {1}, va_srcx[20] = {0}, va_srcy[20] = {0};
    int va_savex[20] = {0}, va_savey[20] = {0}, va_sptype[20] = {0}, va_spcol[20] = {0};

    // ---------------- input / threading ----------------
    std::mutex in_mu;
    std::condition_variable in_cv;
    std::mutex snap_mu;
    int key_down = 0;   // held key bits
    int key_latch = 0;  // pressed since last keywait consumption
    int mouse_x = 0, mouse_y = 0;
    std::string text_input;         // pending text for the System3 Y27 input dialog (set_text_input)
    bool text_input_ready = false;
    bool auto_click_ext = false;
    std::atomic<bool> quit{false};
    std::atomic<bool> restart{false};
    std::atomic<bool> started{false};
    std::thread vm_thread;
    std::chrono::steady_clock::time_point t0;
    std::vector<int16_t> audio_pcm;  // unused (silent) - reserved
    bool audio_is_ogg = false;
    int last_input_info = 0;
    int waitcancel_key = 0;
    uint32_t rng_state = 0x12345678u;
    long long auto_tick = 0;
    s35::Counter counters[257];
    int cur_timer_id = 0;
    std::vector<int> fnctbl_page, fnctbl_index;

    // ---------------- stats / trace ----------------
    long long texts = 0, cg_loads = 0, cg_fail = 0, unknown = 0, waits = 0;
    long long scroll_abort = 0;
    std::string last_text, last_cmd;
    struct HistEnt { int page; int idx; int c; };
    HistEnt hist[16384];
    int hist_n = 0;
    int last_cg_w = 0, last_cg_h = 0;
    std::string errmsg;

    // ---------------- methods ----------------
    // logs
    void logf(const char* fmt, ...);
    void fatal(const std::string& m);
    void sync_stats();
    bool suppress_auto = false;  // self-test override: behave like manual mode even when auto_click is on
    bool auto_click_on() const { return !suppress_auto && (auto_click_ext || o->auto_click_); }

    // vars
    void init_vars();
    void reset_vars();
    uint16_t* var_ref_indexed(int var, int index, s35::VarRef* ref);
    uint16_t* var_ref(int var, s35::VarRef* ref) { return var_ref_indexed(var, -1, ref); }
    uint16_t* get_var(int c0, s35::VarRef* ref);
    uint16_t* cali_var();
    int get_cali_value();
    bool cali_array(s35::VarRef* ref);
    bool allocate_page(int page, int size, bool saveflag);
    bool bind_array(int datavar, uint16_t* pointvar, int offset, int page);
    void get_page_status(int page, uint16_t* in_use, uint16_t* size);
    int slice_size(s35::VarRef* ref);
    uint16_t* resolve_ref(s35::VarRef* ref);
    void svar_init(int max_index);
    std::string& svar(int no);
    const std::string& svar_c(int no) const;
    void svar_set(int no, const std::string& s);
    void svar_append(int no, const std::string& s);
    void svar_copy(int dstno, int dstpos, int srcno, int srcpos, int len);
    int svar_length(int no);
    int svar_find(int no, int start, const std::string& pat);
    int svar_width(int no);
    int svar_chartype(int no, int pos);
    int svar_to_vars(int no, uint16_t* vars);
    void svar_from_vars(int no, uint16_t* vars);

    // scenario
    void sl_load_page(int page);
    bool sl_jmp_far(int page);
    bool sl_jmp_far2(int page, int addr);
    int sl_getc();
    int sl_getw() { int c0 = sl_getc(); int c1 = sl_getc(); return (c0 & 0xff) | ((c1 & 0xff) << 8); }
    int sl_getaddr() { uint32_t lo = (uint32_t)(uint16_t)sl_getw(); uint32_t hi = (uint32_t)(uint16_t)sl_getw(); return (int)(lo | (hi << 16)); }
    int sl_getc_at(int a) { return (a >= 0 && a < (int)sco.size()) ? sco[a] : 0; }
    int sl_getw_at(int a) { return (int)(uint16_t)(sl_getc_at(a) | (sl_getc_at(a + 1) << 8)); }
    int sl_getd_at(int a) { uint32_t lo = (uint32_t)(uint16_t)sl_getw_at(a); uint32_t hi = (uint32_t)(uint16_t)sl_getw_at(a + 2); return (int)(lo | (hi << 16)); }
    void sl_ungetc() { sl_index--; }
    std::string sl_getstring(char term);
    std::string sl_getconststring();
    void sl_jmp_near(int addr) { sl_index = addr; }
    void stack_push_b(uint8_t v) { stack.push_back(v); }
    void stack_push_w(uint16_t v) { stack.push_back((uint8_t)(v & 255)); stack.push_back((uint8_t)(v >> 8)); }
    void stack_push_d(uint32_t v) { for (int i = 0; i < 4; i++) stack.push_back((uint8_t)(v >> (8 * i))); }
    uint8_t stack_pop_b();
    int stack_pop_w();
    uint32_t stack_pop_d();
    void stack_drop(int n);
    void sl_call_near(int addr);
    void sl_ret_near();
    void sl_call_far(int page);
    void sl_call_far2(int page, int addr);
    void sl_ret_far();
    void sl_clear_stack(bool restore);
    void sl_drop_label_calls(int cnt);
    void sl_drop_page_calls(int cnt);
    void sl_push_var(s35::VarRef* ref, int cnt);
    void sl_pop_var(s35::VarRef* ref, int cnt);
    void sl_push_textcolor(uint8_t type, uint8_t color);
    void sl_push_textsize(uint8_t type, int size);
    void sl_push_textloc(int x, int y);
    void sl_pop_state(uint8_t expected);
    void pop_state(uint8_t tag);
    void sl_get_stack_info(uint16_t* out6);
    uint8_t* sl_set_data_table(int page, int index);
    void sl_return_goto(int addr);
    void restore_text_color(uint8_t type, uint8_t color);
    void restore_text_size(uint8_t type, int size);

    // graphics
    void init_palette();
    void reset_gfx();
    void set_world_size(int w, int h, int depth);
    void set_view_area(int x, int y, int w, int h);
    bool check_param(int* x, int* y, int* w, int* h);
    bool check_param_xy(int* x, int* y);
    void gfx_fill_rect(int x, int y, int w, int h, uint8_t c);
    void gfx_draw_rect(int x, int y, int w, int h, uint8_t c);
    void gfx_draw_line(int x0, int y0, int x1, int y1, uint8_t c);
    void gfx_copy_area(int sx, int sy, int w, int h, int dx, int dy);
    void gfx_copy_area_sp(int sx, int sy, int w, int h, int dx, int dy, int sp);
    void gfx_scaled_copy(int sx, int sy, int sw, int sh, int dx, int dy, int dw, int dh, int mirror);
    void gfx_wrap_color(int x, int y, int w, int h, uint8_t c, int rate);
    void gfx_change_color_area(int sx, int sy, int w, int h, int dst, int src, int cnt);
    int gfx_flood_fill(int x, int y, uint8_t c);
    uint32_t get_pixel_rgb(int x, int y);
    uint8_t get_pixel(int x, int y) const;
    void put_pixel(int x, int y, uint8_t c);
    void set_palette(int no, int r, int g, int b);
    void set_palettes(const uint32_t* src, int dst, int cnt);
    void draw_cg(Sys35Cg& cg, int dx, int dy, int sprite_color, bool alpha_blend);
    Sys35Cg* cg_loader(int no);
    void cg_load(int no, int flg);
    void cg_get_info(int no, int* x, int* y, int* w, int* h);
    void cg_clear_display_loc();
    int set_display_loc(const Sys35Cg& cg, int* px, int* py);
    int save_region(int x, int y, int w, int h);
    void restore_region(int id, int x, int y, bool destroy);
    void put_region(int id, int x, int y);
    void del_region(int id);

    // text
    std::string to_utf8_text(const std::string& raw) const;
    int draw_string(int x, int y, const std::string& text, int col, int size, int* out_x = nullptr, int* out_y = nullptr,
                    int* out_w = nullptr, int* out_h = nullptr);
    int text_width(const std::string& utf8, int size) const;

    // message / selection
    void init_msg();
    void init_sel();
    void sys_add_msg(const std::string& s);
    void msg_put_message(const std::string& m);
    void msg_next_line();
    void msg_next_page(bool innerclear);
    void msg_open_window(int W, int C1, int C2, int N, int M);
    void msg_hit_any_key_prompt();
    void msg_set_location(int x, int y);
    void msg_get_location(int* x, int* y);
    void draw_line_frame_msg(s35::WinInfo& wi);
    void sel_add_element(const std::string& s);
    void sel_add_ret_value(int val);
    void sel_fix_element();
    void sel_reduce(int no);
    void sel_set_callback(int type, int page, int addr);
    void sel_goto(int no, int flag);
    void sel_returengoto(int no, int flag);
    void sel_select();
    void sel_draw_element(int idx, bool enclosed);
    std::string format_number_str(int n, int width, bool zenkaku) const;

    // input helpers
    void sleep_ms(int ms);
    int keywait(int msec, unsigned flags);
    void hit_any_key();
    void key_releasewait(int key, bool zi);
    int get_input_info();
    int get_mouse_info(int* x, int* y, bool dibgeo);
    int get_key_info();
    void push_key_bits(int bits);
    void set_key_bits(int bits, bool down);
    void raise_exit() { quit = true; in_cv.notify_all(); }

    // VM
    void exec_command();
    void vm_main();
    void undeferr();
    void cmd_letvar(int type);
    void cmd_data_table_addr();
    void cmd_loop_start();
    void cmd_b(int sub);
    void cmd_c(int sub);
    void cmd_d(int sub);
    void cmd_e(int sub);
    void cmd_f();
    void cmd_g(int sub);
    void cmd_h(bool zenkaku);
    void cmd_i(int sub);
    void cmd_j(int sub);
    void cmd_k(int sub);
    void cmd_l(int sub);
    void cmd_m(int sub);
    void cmd_n(int sub);
    void cmd_p(int sub);
    void cmd_q(int sub);
    void cmd_s(int sub);
    void cmd_t(int sub);
    void cmd_u(int sub);
    void cmd_v(int sub);
    void cmd_w(int sub);
    void cmd_y();
    void cmd_z(int sub);
    void cmd_slash(int sub);
    void cmd_2f(int sub);
    void cmd_2f60();
    void cmd_a();
    void command_message(int c0);
    void cmd_zd();
    void cmd_zt(int sub);
    void cmd_zz(int sub);
    void check_input_event_y3();

    // ---- s39 (System39/SACT) audio state: CD tracks from _inmm.ini, WAV archive DR_WAVE ----
    std::vector<std::string> s39_cd_tracks;  // _inmm.ini lines (0-based; CD track N -> [N-1])
    int s39_cd_cur = 0, s39_next_loop = 0;
    std::map<int, std::shared_ptr<const S35Sound>> s39_waves;  // DR_WAVE entry number (1-based) -> decoded
    long long s39_cd_plays = 0, s39_cd_fails = 0, s39_wav_plays = 0, s39_wav_decodes = 0, s39_wav_fails = 0;
    void s39_audio_init();
    void s39_cd_play(int track1, int loop);
    void s39_cd_stop();
    std::shared_ptr<const S35Sound> s39_wave_get(int no);
    void s39_pcm_play(int no, int loop);
    void s39_pcm_stop(int ms);
    int s39_pcm_pos();
    void s39_wav_ch_play(int ch, int loop);
    void s39_wav_ch_stop(int ch);
};

}  // namespace vgemu
