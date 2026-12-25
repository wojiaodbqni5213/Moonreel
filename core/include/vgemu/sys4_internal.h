// VGEmu core — System4 (AliceSoft AI2) engine internals
// Clean-room C++17 implementation. Format/semantics studied from public
// documentation and the open-source reimplementations kichikuou/libsys4 and
// kichikuou/xsystem4 (GPL, read only as references; no third-party code is
// linked or copied verbatim).
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "vgemu/engine.h"
#include "vgemu/game_config.h"
#include "vgemu/pb3.h"
#include "vgemu/sys4_opcodes.h"
#include "vgemu/soft_surface.h"

namespace vgemu {
namespace sys4 {

// ============================================================ AIN data model
struct Type {
    int32_t data = 0;
    int32_t struc = -1;
    int32_t rank = 0;
};

struct Var {
    std::string name;
    std::string name2;
    Type type;
    int32_t has_init = 0;
    int32_t init_i = 0;
    std::string init_s;
    int32_t group = 0;
};

struct Function {
    uint32_t address = 0;
    std::string name;
    bool is_label = false;
    Type ret;
    int32_t nr_args = 0;
    int32_t nr_vars = 0;
    int32_t is_lambda = 0;
    int32_t crc = 0;
    std::vector<Var> vars;
};

struct StructDef {
    std::string name;
    int32_t ctor = -1;
    int32_t dtor = -1;
    std::vector<Var> members;
    // AIN v11+: implemented interfaces as (interface struct no, vtable offset).
    std::vector<std::pair<int32_t, int32_t>> ifaces;
};

struct DelegateDef {
    std::string name;
    Type ret;
    int32_t nr_args = 0;
    int32_t nr_vars = 0;
    std::vector<Var> vars;
};

struct SwitchDef {
    int32_t type = 0;
    int32_t default_addr = 0;
    std::vector<std::pair<int32_t, int32_t>> cases;  // (value, address)
};

struct HllArg {
    std::string name;
    Type type;
};

struct HllFunc {
    std::string name;
    Type ret;
    std::vector<HllArg> args;
};

struct HllLib {
    std::string name;
    std::vector<HllFunc> funcs;
    std::unordered_map<std::string, int> index;
};

struct InitVal {
    int32_t gi = 0;
    int32_t dt = 0;
    int32_t iv = 0;
    std::string sv;
};

struct Ain {
    int32_t version = 0;
    int32_t keycode = 0;
    int32_t main = -1;
    int32_t msgf = -1;
    int32_t alloc = -1;
    int32_t ojmp = -1;
    int32_t gver = 0;
    std::vector<uint8_t> code;
    std::vector<Function> funcs;
    std::vector<Var> globals;
    std::vector<InitVal> gset;
    std::vector<StructDef> structs;
    std::vector<std::string> messages;
    std::vector<std::string> strings;
    std::vector<std::string> fnames;
    std::vector<HllLib> libs;
    std::vector<SwitchDef> switches;
    std::vector<DelegateDef> delegates;  // DELG section (delegate function types)
    std::vector<std::pair<std::string, int32_t>> scenario_labels;
    std::vector<std::string> enums;  // AIN v12+ ENUM section (enum type names)
    std::unordered_map<std::string, int> func_index;
    std::unordered_map<std::string, int> struct_index;
    std::unordered_map<std::string, int> lib_index;
    bool msg1 = false;
};

// MainEXFile data (.ex files: HEAD/EXTF/DATA container with typed blocks).
struct ExFile;
std::shared_ptr<ExFile> sys4_ex_load_file(const std::string& path);
std::shared_ptr<ExFile> sys4_ex_parse_bytes(const std::vector<uint8_t>& raw);

// AIN container decode: "AI2\0" zlib container or MT19937-XOR encrypted file.
bool ain_decode_container(const std::vector<uint8_t>& raw, std::vector<uint8_t>& plain, std::string* err);
bool ain_parse(const std::vector<uint8_t>& plain, Ain& out, std::string* err);
// zlib inflate helper (sys4_ain.cpp)
bool sys4_zlib_inflate_impl(const uint8_t* src, size_t n, std::vector<uint8_t>& out, size_t hint = 0);
inline bool sys4_zlib_inflate(const std::vector<uint8_t>& src, std::vector<uint8_t>& out, size_t hint = 0) {
    return sys4_zlib_inflate_impl(src.data(), src.size(), out, hint);
}

// Native <-> UTF-8 text conversion. enc: "gbk", "cp932", "utf-8".
std::string sys4_to_utf8(const std::string& raw, const std::string& enc);
std::string sys4_from_utf8(const std::string& utf8, const std::string& enc);
// Guess the main text encoding of an AIN's message table ("gbk"/"cp932"/"utf-8").
std::string ain_detect_encoding(const Ain& a);

// ============================================================ archives
struct AfaEntry {
    int no = 0;
    uint64_t off = 0;
    uint32_t size = 0;
    std::string name;      // UTF-8
    std::string name_raw;  // native (SJIS) bytes, for references
};

struct AldEntry {
    uint32_t disk = 0;   // data disk index (always 0 for single file)
    uint32_t no = 0;     // ALD logical file number
    uint64_t off = 0;    // absolute offset of inner payload
    uint32_t size = 0;
    uint32_t hdr_size = 0;
    std::string name;      // UTF-8 inner name
    std::string name_raw;  // native bytes
};

struct Archive {
    std::string path;
    int kind = 0;  // 0 = AFA, 1 = ALD
    int version = 0;
    uint64_t data_start = 0;
    uint64_t file_size = 0;
    std::vector<AfaEntry> afa;
    std::unordered_map<std::string, int> afa_name;
    std::unordered_map<int, int> afa_num;
    std::vector<AldEntry> ald;
    std::unordered_map<std::string, int> ald_name;
    std::unordered_map<int, int> ald_num;
};

// Case/width-normalized key for lookups ("／" -> "/", backslashes, ASCII lower).
std::string sys4_norm_name(const std::string& utf8);

class ArchiveSet {
public:
    bool scan_dir(const std::string& dir, std::string* err);
    // Look up by name (UTF-8 or native; normalized). Searches AFA entries,
    // ALD entries, then loose files in scan order. Returns payload bytes.
    bool read_file(const std::string& name, std::vector<uint8_t>& out);
    bool file_exists(const std::string& name);
    // Numeric lookups across archives (for engines that request by number).
    bool read_afa_number(const std::string& archive_base, int no, std::vector<uint8_t>& out);
    bool read_ald_number(const std::string& archive_base, int no, std::vector<uint8_t>& out);
    const Archive* find_archive(const std::string& base) const;
    std::string root;
    std::vector<Archive> archives;

private:
    bool read_loose(const std::string& name, std::vector<uint8_t>& out);
    bool read_range(const std::string& path, uint64_t off, uint32_t size, std::vector<uint8_t>& out) const;
    std::unordered_map<std::string, std::vector<std::string>> loose_;  // norm name -> actual relative paths
};

// ============================================================ image codecs
// Decode System4 CG data (PNG/JPEG/BMP/WebP passthrough, QNT). Output BGRA.
bool decode_sys4_image(const std::vector<uint8_t>& data, Image& out, std::string* err = nullptr);
bool decode_qnt(const uint8_t* data, size_t size, Image& out, std::string* err = nullptr);
bool decode_bgi_file(const std::vector<uint8_t>& data, Image& out);  // best effort

// ============================================================ VM
struct StrObj {
    std::string s;  // native bytes
};

struct Page {
    // kind: 0 global, 1 local, 2 struct, 3 array, 4 delegate
    int kind = 0;
    int32_t index = -1;      // function no / struct no
    int32_t a_type = 0;      // array: AIN_ARRAY_* type
    int32_t struct_type = -1;
    int32_t rank = 1;
    int32_t struct_ptr = -1; // local: `this` page slot
    std::vector<int32_t> v;
};

struct HeapSlot {
    uint8_t type = 0;  // 0 unused, 1 page, 2 string
    std::shared_ptr<Page> page;
    std::shared_ptr<StrObj> str;
};

struct CallFrame {
    int fno = 0;
    int64_t return_addr = -1;  // -1 = halt when returning
    int32_t page_slot = -1;
    int32_t struct_page = -1;
    uint32_t call_addr = 0;
    bool from_c = false;  // vm_call frame
};

enum : int32_t {
    T_VOID = 0,
    T_INT = 10,
    T_FLOAT = 11,
    T_STRING = 12,
    T_STRUCT = 13,
    T_ARRAY_INT = 14,
    T_ARRAY_FLOAT = 15,
    T_ARRAY_STRING = 16,
    T_ARRAY_STRUCT = 17,
    T_REF_INT = 18,
    T_REF_FLOAT = 19,
    T_REF_STRING = 20,
    T_REF_STRUCT = 21,
    T_REF_ARRAY_INT = 22,
    T_REF_ARRAY_FLOAT = 23,
    T_REF_ARRAY_STRING = 24,
    T_REF_ARRAY_STRUCT = 25,
    T_FUNC_TYPE = 27,
    T_ARRAY_FUNC_TYPE = 30,
    T_REF_FUNC_TYPE = 31,
    T_REF_ARRAY_FUNC_TYPE = 32,
    T_BOOL = 47,
    T_ARRAY_BOOL = 50,
    T_REF_BOOL = 51,
    T_REF_ARRAY_BOOL = 52,
    T_LONG_INT = 55,
    T_ARRAY_LONG_INT = 58,
    T_REF_LONG_INT = 59,
    T_REF_ARRAY_LONG_INT = 60,
    T_DELEGATE = 63,
    T_ARRAY_DELEGATE = 66,
    T_REF_DELEGATE = 67,
    T_REF_ARRAY_DELEGATE = 69,
    T_ARRAY = 79,
    T_REF_ARRAY = 80,
    T_WRAP = 82,
    T_OPTION = 86,
    T_IFACE = 89,
    T_HLL_FUNC_71 = 71,
    T_HLL_PARAM = 74,
    T_REF_HLL_PARAM = 75,
    T_UNKNOWN_87 = 87,
    T_ENUM2 = 91,
    T_ENUM = 92,
    T_REF_ENUM = 93,
    T_HLL_FUNC = 95,
    T_IFACE_WRAP = 100,
};

inline bool is_ref_type(int32_t t) {
    return (t >= 18 && t <= 25) || t == 31 || t == 32 || (t >= 51 && t <= 52) || (t >= 59 && t <= 60) ||
           t == 67 || t == 69 || t == 80 || t == 89;
}
inline bool is_array_type(int32_t t) {
    return (t >= 14 && t <= 17) || t == 30 || t == 50 || t == 58 || t == 66 || t == 79 || t == 80;
}
inline bool is_heap_ptr_type(int32_t t) {
    // Types whose values in pages/stack are heap slot indices.
    return t == T_STRING || t == T_STRUCT || t == T_DELEGATE || is_array_type(t) || is_ref_type(t) || t == 92 || t == 93 || t == 97;
}
inline float bits_to_float(int32_t i) {
    float f;
    std::memcpy(&f, &i, 4);
    return f;
}
inline int32_t float_to_bits(float f) {
    int32_t i;
    std::memcpy(&i, &f, 4);
    return i;
}

struct HArg {
    int32_t type = 0;
    int32_t raw = 0;       // scalar bits or heap slot
    int32_t aux = 0;       // AIN v11+: T_HLL_FUNC (95) second value (object/env page)
    int32_t ref_page = -1; // for REF_INT/REF_FLOAT/REF_BOOL/REF_LONG: page slot
    int32_t ref_var = -1;  // var index in that page
};

// Graphics state shared between HLL layer and renderer
struct SpriteState {
    int id = 0;
    bool exists = false;
    bool show = true;
    int32_t z = 0;
    int32_t x = 0, y = 0, w = 0, h = 0;
    int32_t origin_x = 0, origin_y = 0;
    int32_t alpha = 255;
    int32_t bright = 0;
    int cg_no = -1;
    int32_t surf_no = -1;
    std::shared_ptr<Image> img;
    std::string text;  // utf8
    int font_size = 24, font_color = 0xffffff, font_edge = 0, font_edge_w = 0, font_weight = 0, font_type = 0;
    int font_space = 0;
    int32_t blend_rate = 255;
    int32_t rate = 255;
    // SACT2 / Stoat text layer (SP_TextDraw family): separate RGBA layer the
    // size of the sprite, composited over the sprite image in engine step().
    std::shared_ptr<Image> text_img;
    int text_home_x = 0, text_home_y = 0;
    int text_pos_x = 0, text_pos_y = 0;
    int text_line_space = 0, text_char_space = 0;
    int text_line_height = 0;
    int draw_method = 0;
    // GUI parts (GUIEngine/GoatGUIEngine) additions:
    int32_t parent = -1;       // parent parts number for relative position
    bool text_overlay = false;  // img + text: rasterize text into text_img overlay
    int32_t add_r = 0, add_g = 0, add_b = 0;
    int32_t mul_r = 255, mul_g = 255, mul_b = 255;
};

// One queued operation of the PartsEngine "construction process" (Rance03/09/10):
// a list of draw commands applied to the part's build texture, incrementally, by
// BuildPartsConstructionProcess.
struct HllCpOp {
    enum Kind { CREATE, CREATE_CG, FILL, FILL_ALPHA, FILL_AMAP, FILL_WITH_ALPHA, DRAW_RECT, DRAW_LINE, DRAW_CUT_CG, COPY_CUT_CG, DRAW_TEXT, COPY_TEXT };
    Kind kind = CREATE;
    int32_t x = 0, y = 0, w = 0, h = 0, r = 255, g = 255, b = 255, a = 255;
    int32_t x2 = 0, y2 = 0;
    int32_t dx = 0, dy = 0, dw = 0, dh = 0, sx = 0, sy = 0, sw = 0, sh = 0;
    std::string str;  // CG name or UTF-8 text
    int32_t font_type = 0, font_size = 24, bold = 0, er = 0, eg = 0, eb = 0, edge_w = 0, char_space = 0, line_space = 0;
};

// A GUI part tracked by the legacy parts engine (GUIEngine.Parts_* / GoatGUIEngine.*)
struct HllPart {
    bool exists = false;
    int32_t x = 0, y = 0, z = 0, alpha = 255;
    bool show = true;
    int32_t parent = -1;
    int32_t origin_mode = 0;
    bool clickable = true, drag = false, pass_cursor = false;
    int32_t group = -1;
    std::string cg_name;
    std::vector<HllCpOp> cp_ops;   // construction process op list
    size_t cp_built = 0;           // number of ops already applied to build_img
    int32_t cp_area_x = 0, cp_area_y = 0, cp_area_w = 0, cp_area_h = 0;
    std::shared_ptr<Image> img;
    std::shared_ptr<Image> build_img;
    std::string text;
    bool dirty = true;
    int32_t font_type = 0, font_size = 24;
    int32_t font_r = 255, font_g = 255, font_b = 255;
    int32_t bold = 0;
    int32_t edge_r = 0, edge_g = 0, edge_b = 0, edge_w = 0;
    int32_t char_space = 0, line_space = 0;
    int32_t area_x = 0, area_y = 0, area_w = 0, area_h = 0;
    int32_t loop_start = 0, loop_n = 0, loop_time = 0, loop_base = 0;
    int32_t number = 0;
    float mag_x = 1.0f, mag_y = 1.0f;
    int32_t msg_link = 0;
    int32_t add_r = 0, add_g = 0, add_b = 0;
    int32_t mul_r = 255, mul_g = 255, mul_b = 255;
};

struct GfxState {
    std::recursive_mutex mu;
    int width = 800, height = 600;
    Image screen;  // main framebuffer (BGRA); may be empty until allocated
    std::map<int, std::shared_ptr<Image>> surfaces;  // CG number -> image
    std::map<int, SpriteState> sprites;
    std::atomic<int64_t> frame{0};
    // Text drawn directly by HLL (message overlays)
    struct TextItem { int x, y, size; uint32_t color; std::string utf8; };
    std::vector<TextItem> texts;
    std::string status;
};

class Vm {
public:
    Vm();
    ~Vm();

    Ain ain;
    ArchiveSet ars;
    std::string root_dir;
    std::string game_name;
    std::string encoding = "cp932";  // native script text encoding
    vgemu::VgemuConfig game_cfg;     // per-game external config (vgemu_config.json / env)
    std::shared_ptr<ExFile> exfile;  // MainEXFile (.ex) data, loaded in init()
    std::vector<std::shared_ptr<ExFile>> ex_extra;  // additional EX readers (AddEXReader)
    std::string last_error;
    bool trace_hll = false;
    int hll_log_limit = 4000;

    // ---- heap / stack
    std::vector<HeapSlot> heap;
    std::vector<int32_t> free_slots;
    std::vector<int32_t> gc_pinned;
    std::vector<int32_t> stack;
    std::vector<CallFrame> call_stack;
    int64_t ip = 0;
    uint64_t insn_count = 0;
    int64_t insn_limit = 0;  // 0 = unlimited
    std::atomic<bool> halted{false};
    bool exited_clean = false;
    int exit_code = 0;
    int64_t error_count = 0;

    bool vs(int32_t s) const { return s > 0 && s < (int32_t)heap.size(); }
    Page* page(int32_t slot) { return (slot >= 0 && slot < (int32_t)heap.size()) ? heap[slot].page.get() : nullptr; }
    StrObj* stro(int32_t slot) { return (slot >= 0 && slot < (int32_t)heap.size()) ? heap[slot].str.get() : nullptr; }
    const std::string& str(int32_t slot);
    int32_t alloc_slot(uint8_t type);
    int32_t new_page_slot(std::shared_ptr<Page> p) { int32_t s = alloc_slot(1); heap[s].page = std::move(p); return s; }
    int32_t new_string_slot(const std::string& raw);
    void set_str(int32_t slot, const std::string& raw);

    // frame accessors
    Page* local_page();
    Page* struct_page();
    int32_t local_slot();
    int32_t struct_slot();
    int32_t local_get(int v) {
        Page* p = local_page();
        return (p && v >= 0 && v < (int32_t)p->v.size()) ? p->v[v] : 0;
    }
    void local_set(int v, int32_t val) {
        Page* p = local_page();
        if (p && v >= 0 && v < (int32_t)p->v.size()) p->v[v] = val;
    }
    int32_t member_get(int v) {
        Page* p = struct_page();
        return (p && v >= 0 && v < (int32_t)p->v.size()) ? p->v[v] : 0;
    }
    void member_set(int v, int32_t val) {
        Page* p = struct_page();
        if (p && v >= 0 && v < (int32_t)p->v.size()) p->v[v] = val;
    }
    int32_t global_get(int v) { return heap[0].page->v[v]; }
    void global_set(int v, int32_t val) { heap[0].page->v[v] = val; }

    int stack_underflows = 0;
    void note_stack_underflow(const char* what);
    void push(int32_t v) { stack.push_back(v); }
    void pushf(float f) { stack.push_back(float_to_bits(f)); }
    int32_t pop() {
        if (stack.empty()) { note_stack_underflow("pop"); return 0; }
        int32_t v = stack.back();
        stack.pop_back();
        return v;
    }
    float popf() { return bits_to_float(pop()); }
    int32_t peek(int n) {
        if (n < 0 || n >= (int32_t)stack.size()) { note_stack_underflow("peek"); return 0; }
        return stack[stack.size() - 1 - n];
    }
    void set_top(int n, int32_t v) {
        if (n < 0 || n >= (int32_t)stack.size()) { note_stack_underflow("set_top"); return; }
        stack[stack.size() - 1 - n] = v;
    }
    int32_t* pop_var();
    void push_var(int32_t page_slot, int32_t var) { push(page_slot); push(var); }

    // int type helpers
    int32_t variable_type(Page* p, int var, int32_t* struct_type = nullptr);
    int32_t array_elem_type(int32_t a_type);
    int32_t array_rank_from_type(int32_t t);
    int32_t variable_initval(int32_t type);
    int32_t var_init_typed(const Type& t);  // AIN v11+ aware (generic arrays / interfaces)
    int32_t vm_copy(int32_t val, int32_t type);
    int32_t copy_page_slot(int32_t slot);
    std::shared_ptr<Page> copy_page(const std::shared_ptr<Page>& src);
    std::shared_ptr<Page> copy_page_rec(const std::shared_ptr<Page>& src,
                                        std::unordered_map<const Page*, std::shared_ptr<Page>>& memo);

    // structs
    int32_t alloc_struct(int32_t struct_no);
    void init_struct(int32_t struct_no, int32_t slot);
    int32_t create_struct(int32_t struct_no);
    void destroy_page_slot(int32_t slot);

    // arrays
    std::shared_ptr<Page> do_alloc_array(int rank, const int32_t* dims, int32_t data_type, int32_t struct_type, bool init_structs);
    std::shared_ptr<Page> do_realloc_array(std::shared_ptr<Page> src, int rank, const int32_t* dims, int32_t data_type,
                                           int32_t struct_type, bool init_structs);
    int32_t numof(Page* p, int rank);
    void arr_copy(Page* dst, int dst_i, Page* src, int src_i, int n);
    int arr_fill(Page* dst, int dst_i, int n, int32_t val);
    std::shared_ptr<Page> arr_pushback(std::shared_ptr<Page> dst, int32_t val, int32_t data_type, int32_t struct_type);
    std::shared_ptr<Page> arr_popback(std::shared_ptr<Page> dst);
    std::shared_ptr<Page> arr_erase(std::shared_ptr<Page> pg, int i, bool& ok);
    std::shared_ptr<Page> arr_insert(std::shared_ptr<Page> pg, int i, int32_t val, int32_t data_type, int32_t struct_type);
    void arr_sort(Page* pg, int compare_fno);
    void arr_sort_mem(Page* pg, int member_no);
    int arr_find(Page* pg, int start, int end, int32_t val, int compare_fno);
    void arr_reverse(Page* pg);

    // delegates (simple)
    int32_t delegate_new(int32_t obj, int32_t fun);

    // AIN v11+ changed the encoded operand counts of a few instructions.
    int op_nargs(uint16_t op) const {
        if (op >= kOpCount) return 0;
        if (ain.version >= 11) {
            switch (op) {
                case OP_CALLHLL: return 3;
                case OP_NEW: return 2;
                case OP_S_MOD: return 1;
                case OP_OBJSWAP: return 1;
                case OP_DG_STR_TO_METHOD: return 1;
                default: break;
            }
        }
        return kOpNargs[op];
    }

    // execution
    bool init(std::string* err);
    void run();          // run main to completion
    bool step_one();     // execute one instruction
    void gc();           // mark-sweep heap slot reclamation
    void execute_op(uint16_t op);
    int32_t function_call(int fno, int64_t return_addr);
    void function_return();
    void vm_call(int fno, int32_t struct_slot);
    void system_call(int32_t code);

    // HLL call
    void hll_call(int32_t libno, int32_t fno);
    bool hll_impl(int32_t libno, int32_t fno);  // in sys4_hll.cpp: returns true if implemented
    bool hll_impl_v11(int32_t libno, int32_t fno);  // AIN v11+ libraries (Array, String, ...) in sys4_hll.cpp
    void hll_default_return(int32_t type);
    // AIN v11+: third CALLHLL operand: bound generic type for T_HLL_PARAM (74/75).
    int32_t hll_gen_type = -1;
    // Invoke an AIN function synchronously from HLL (callbacks for Func:95 args).
    // `this_slot` becomes the frame's struct page (may be -1). Returns the raw
    // return values left on the stack in `out`.
    bool hll_invoke(int32_t fno, int32_t this_slot, const std::vector<int32_t>& args, std::vector<int32_t>& out);
    // Generic-array helpers shared with the HLL Array library (sys4_hll.cpp).
    std::shared_ptr<Page> gen_array_ensure(int32_t slot, int32_t elem_type);
    int32_t gen_elem_copy(int32_t val, int32_t elem_type);
    int32_t gen_elem_init(int32_t elem_type);

    // HLL arg access (valid during hll_impl)
    std::vector<HArg> hargs;
    int32_t hret_type = 0;
    bool hret_set = false;
    int32_t hret_raw = 0;
    int32_t hret_raw2 = 0;   // second value of a 2-valued return (ref HLL param pairs)
    bool hret_pair = false;  // return pushes (hret_raw, hret_raw2)
    std::string hret_str;
    int32_t hret_slot = -1;
    // accessors
    int32_t hint(int i) { return hargs[i].raw; }
    float hfloat(int i) { return bits_to_float(hargs[i].raw); }
    const std::string& hraw(int i);
    std::string hutf8(int i);
    // Decode native string bytes honoring game_cfg.text encoding (json > env > auto).
    std::string decode_native(const std::string& raw);
    int32_t hpage_slot(int i) { return hargs[i].raw; }
    Page* hpage(int i) { return page(hargs[i].raw); }
    int32_t& href_i(int i) { return heap[hargs[i].ref_page].page->v[hargs[i].ref_var]; }
    float href_f(int i) { return bits_to_float(href_i(i)); }
    void href_setf(int i, float f) { href_i(i) = float_to_bits(f); }
    int32_t href_str_slot(int i) { return hargs[i].raw; }
    // return setters
    void ret_int(int32_t v) { hret_type = T_INT; hret_raw = v; hret_set = true; }
    void ret_bool(bool v) { hret_type = T_BOOL; hret_raw = v ? 1 : 0; hret_set = true; }
    void ret_float(float f) { hret_type = T_FLOAT; hret_raw = float_to_bits(f); hret_set = true; }
    void ret_string(const std::string& utf8);
    void ret_raw_string(const std::string& native);
    void ret_slot(int32_t slot) { hret_type = T_STRUCT; hret_slot = slot; hret_set = true; }
    void ret_void() { hret_type = 0; hret_set = true; }

    // Missing HLL stats
    std::unordered_map<std::string, int> hll_counts;
    std::vector<std::string> missing_hll;  // "Lib.Func" unique
    std::unordered_map<std::string, int> missing_hll_counts;
    std::vector<std::string> trace_tail;

    void log_hll(const std::string& s);
    void note_missing(const std::string& lib, const std::string& fn);

    // runtime services
    GfxState* gfx = nullptr;
    SoftGlyphRaster glyph;  // platform glyph rasterizer (shared with engine)
    std::function<void()> on_tick_wait;
    // tick-based waiting (engine thread increments tick_counter)
    std::mutex wait_mu;
    std::condition_variable wait_cv;
    int64_t tick_counter = 0;
    std::atomic<int64_t> idle_tick{-1};  // tick the VM has consumed and is now waiting after (-1 = busy)
    int64_t wait_until_tick(int64_t target);
    void wait_frames(int n);
    void wait_ms(int ms);
    void sleep_yield();
    void request_tick_wait();  // ask engine to advance ticks even without input

    // input state (written by engine thread under wait_mu)
    int32_t key_state[256];
    int32_t key_pressed[256];
    int32_t mouse_x = 0, mouse_y = 0, mouse_down = 0, mouse_wheel = 0;
    int32_t auto_mode = 0;
    int32_t key_wait_started = 0;

    // HLL persistent state (defined below)
    struct HllState {
        // DrawGraph / surfaces
        int32_t main_surface = 0;      // DrawGraph main surface number
        int32_t next_surface = 1;
        std::map<int32_t, int32_t> surf_w, surf_h;
        // generic sprite engines (StoatSpriteEngine / ChipmunkSpriteEngine ...)
        std::map<std::string, int32_t> sprite_base_by_id;  // not used directly
        // generic key/value stores
        std::map<std::string, int64_t> data_ints;
        std::map<std::string, double> data_floats;
        std::map<std::string, std::string> data_strings;
        // text buffers
        std::vector<std::string> message_log;
        std::string last_message;
        // message wait state
        int64_t last_advance_tick = 0;
        // timers / misc
        int32_t frame_count = 0;
        int32_t last_wait_ms = 0;
        // loaded message font
        int32_t msg_font_size = 24;
        // GUI / parts simple store
        std::map<int32_t, std::string> part_texts;
        // StoatSpriteEngine CharSprite manager handles
        int32_t next_char_handle = 0;
        // CG manager / AFA helpers
        std::map<std::string, int> afa_counts;
        // flag for one-time logs
        std::set<std::string> logged;
        // pending save/load data
        std::string last_input_text;
        // sound channels (SACT2 Sound_* / Music_*)
        std::map<int, int64_t> sound_until;
        std::map<int, bool> music_playing;
        int32_t text_home_x = 0, text_home_y = 0, text_pos_x = 0, text_pos_y = 0, text_line_space = 0, text_char_space = 0;
        // GUI parts (GUIEngine.Parts_* / GoatGUIEngine.*)
        std::map<int32_t, HllPart> parts;
        int32_t next_part_no = 100000;
        std::map<std::string, int32_t> part_next;  // per-library GetFreeNumber counter
        int32_t active_controller = 0;
        int32_t click_parts_no = 0;
        // ChipmunkSpriteEngine / Stoat SP_SetTextSprite* style state (shared text style)
        int32_t ts_type = 0, ts_size = 16;
        int32_t ts_r = 255, ts_g = 255, ts_b = 255;
        float ts_bold = 0.0f, ts_edge = 0.0f;
        int32_t ts_er = 0, ts_eg = 0, ts_eb = 0;
    };
    std::unique_ptr<HllState> hs;

    // debug
    std::string cur_func_name();
    std::string dump_var_info();
};

}  // namespace sys4
}  // namespace vgemu

// Public engine class (sys4_engine.cpp)
namespace vgemu {
class Sys4Engine;
}
