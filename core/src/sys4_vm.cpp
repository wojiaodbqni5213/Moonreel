// VGEmu core — System4 AI2 bytecode VM (heap/pages/arrays/structs/instructions)
#include <algorithm>
#include <cmath>
#include <cstring>
#include <ctime>
#include <thread>
#include <cstdio>
#include <cstdlib>

#include "vgemu/fsutil.h"
#include "vgemu/zip.h"
#include "vgemu/sys4_internal.h"

namespace vgemu {
namespace sys4 {

Vm::Vm() {
    std::memset(key_state, 0, sizeof(key_state));
    std::memset(key_pressed, 0, sizeof(key_pressed));
    hs.reset(new HllState());
}
Vm::~Vm() = default;

const std::string& Vm::str(int32_t slot) {
    static const std::string empty;
    if (slot < 0 || slot >= (int32_t)heap.size() || !heap[slot].str) return empty;
    return heap[slot].str->s;
}

int32_t Vm::alloc_slot(uint8_t type) {
    if (!free_slots.empty()) {
        int32_t s = free_slots.back();
        free_slots.pop_back();
        heap[s].type = type;
        heap[s].page.reset();
        heap[s].str.reset();
        return s;
    }
    heap.emplace_back();
    heap.back().type = type;
    return (int32_t)heap.size() - 1;
}

int32_t Vm::new_string_slot(const std::string& raw) {
    int32_t s = alloc_slot(2);
    heap[s].str = std::make_shared<StrObj>();
    heap[s].str->s = raw;
    return s;
}

void Vm::set_str(int32_t slot, const std::string& raw) {
    if (slot < 0 || slot >= (int32_t)heap.size()) return;
    heap[slot].type = 2;
    if (heap[slot].str && heap[slot].str.use_count() == 1)
        heap[slot].str->s = raw;
    else {
        heap[slot].str = std::make_shared<StrObj>();
        heap[slot].str->s = raw;
    }
}

int32_t Vm::local_slot() { return call_stack.empty() ? -1 : call_stack.back().page_slot; }
int32_t Vm::struct_slot() { return call_stack.empty() ? -1 : call_stack.back().struct_page; }
Page* Vm::local_page() {
    Page* p = page(local_slot());
    if (!p) {
        // defensive: create a dummy page so the VM never dereferences null
        static std::shared_ptr<Page> dummy;
        if (!dummy) {
            dummy = std::make_shared<Page>();
            dummy->kind = 1;
            dummy->v.assign(256, 0);
        }
        return dummy.get();
    }
    return p;
}
Page* Vm::struct_page() {
    Page* p = page(struct_slot());
    return p;
}

void Vm::note_stack_underflow(const char* what) {
    stack_underflows++;
    if (stack_underflows <= 12 || std::getenv("VG_VM_STACKDBG")) {
        std::fprintf(stderr, "[stack-underflow #%d] %s at ip=%lld insns=%llu fn=%s stack=%zu err=%s\n", stack_underflows, what, (long long)ip,
                     (unsigned long long)insn_count, cur_func_name().c_str(), stack.size(), last_error.c_str());
        std::fflush(stderr);
    }
    if (last_error.empty()) last_error = std::string("stack underflow in ") + what + " at " + std::to_string(ip) + " in " + cur_func_name();
}

int32_t* Vm::pop_var() {
    int32_t var = pop();
    int32_t slot = pop();
    Page* p = page(slot);
    if (!p || var < 0 || var >= (int32_t)p->v.size()) {
        static int32_t dummy = 0;
        return &dummy;
    }
    return &p->v[var];
}

int32_t Vm::array_elem_type(int32_t t) {
    switch (t) {
        case T_ARRAY_INT: return T_INT;
        case T_ARRAY_FLOAT: return T_FLOAT;
        case T_ARRAY_STRING: return T_STRING;
        case T_ARRAY_STRUCT: return T_STRUCT;
        case T_ARRAY_FUNC_TYPE: return T_FUNC_TYPE;
        case T_ARRAY_BOOL: return T_BOOL;
        case T_ARRAY_LONG_INT: return T_LONG_INT;
        case T_ARRAY_DELEGATE: return T_DELEGATE;
        case T_ARRAY: return T_INT;
        default: return t;
    }
}

int32_t Vm::variable_type(Page* p, int var, int32_t* struct_type) {
    if (!p) return T_VOID;
    switch (p->kind) {
        case 0: {
            if (var < 0 || var >= (int32_t)ain.globals.size()) return T_VOID;
            const Type& t = ain.globals[var].type;
            if (struct_type) *struct_type = t.struc;
            return t.data;
        }
        case 1: {
            if (p->index < 0 || p->index >= (int32_t)ain.funcs.size()) return T_VOID;
            const auto& vars = ain.funcs[p->index].vars;
            if (var < 0 || var >= (int32_t)vars.size()) return T_VOID;
            if (struct_type) *struct_type = vars[var].type.struc;
            return vars[var].type.data;
        }
        case 2: {
            if (p->index < 0 || p->index >= (int32_t)ain.structs.size()) return T_VOID;
            const auto& ms = ain.structs[p->index].members;
            if (var < 0 || var >= (int32_t)ms.size()) return T_VOID;
            if (struct_type) *struct_type = ms[var].type.struc;
            return ms[var].type.data;
        }
        case 3:
            if (struct_type) *struct_type = p->struct_type;
            return p->rank > 1 ? p->a_type : array_elem_type(p->a_type);
        default:
            return T_VOID;
    }
}

int32_t Vm::variable_initval(int32_t type) {
    switch (type) {
        case T_STRING:
            return new_string_slot(std::string());
        case T_STRUCT:
        case T_REF_INT:
        case T_REF_FLOAT:
        case T_REF_STRING:
        case T_REF_STRUCT:
        case T_REF_ARRAY:
        case T_REF_BOOL:
        case T_REF_LONG_INT:
        case T_REF_DELEGATE:
        case T_REF_FUNC_TYPE:
            return -1;
        case T_DELEGATE:
        case T_ARRAY_INT:
        case T_ARRAY_FLOAT:
        case T_ARRAY_STRING:
        case T_ARRAY_STRUCT:
        case T_ARRAY_BOOL:
        case T_ARRAY_LONG_INT:
        case T_ARRAY_DELEGATE:
        case T_ARRAY_FUNC_TYPE:
        case T_ARRAY:
        case T_OPTION:
        case T_IFACE:
            return alloc_slot(1);  // slot with null page = empty array/delegate
        default:
            return 0;
    }
}

int32_t Vm::var_init_typed(const Type& t) {
    if (t.data == T_ARRAY || t.data == T_REF_ARRAY) {
        // Generic array<T>: typed empty array page; element kind is refined by
        // the generic binding on first HLL Array use. Type::struc carries the
        // element struct number when T is a struct.
        auto pg = std::make_shared<Page>();
        pg->kind = 3;
        pg->a_type = t.struc >= 0 ? T_STRUCT : 0;
        pg->struct_type = t.struc >= 0 ? t.struc : -1;
        pg->rank = 1;
        return new_page_slot(pg);
    }
    if (t.data == T_IFACE || t.data == T_OPTION) {
        // Two-slot value types: (object page, vtable offset). Null = (-1, 0).
        return -1;
    }
    return variable_initval(t.data);
}

std::shared_ptr<Page> Vm::copy_page_rec(const std::shared_ptr<Page>& src,
                                        std::unordered_map<const Page*, std::shared_ptr<Page>>& memo) {
    if (!src) return nullptr;
    auto mit = memo.find(src.get());
    if (mit != memo.end()) return mit->second;
    auto dst = std::make_shared<Page>();
    dst->kind = src->kind;
    dst->index = src->index;
    dst->a_type = src->a_type;
    dst->struct_type = src->struct_type;
    dst->rank = src->rank;
    dst->struct_ptr = src->struct_ptr;
    dst->v.resize(src->v.size());
    memo[src.get()] = dst;
    for (size_t i = 0; i < src->v.size(); i++) {
        int32_t t = variable_type(src.get(), (int)i);
        if (t == T_STRING) {
            int32_t sv = src->v[i];
            dst->v[i] = new_string_slot(sv >= 0 && sv < (int32_t)heap.size() && heap[sv].str ? heap[sv].str->s : std::string());
        } else if (t == T_STRUCT || t == T_DELEGATE || is_array_type(t)) {
            int32_t cv = src->v[i];
            if (cv >= 0 && cv < (int32_t)heap.size()) {
                auto child = heap[cv].page;
                if (child) {
                    auto copied = copy_page_rec(child, memo);
                    dst->v[i] = new_page_slot(copied);
                } else {
                    dst->v[i] = alloc_slot(1);
                }
            } else {
                dst->v[i] = cv;  // -1 etc.
            }
        } else {
            dst->v[i] = src->v[i];
        }
    }
    memo.erase(src.get());
    return dst;
}

std::shared_ptr<Page> Vm::copy_page(const std::shared_ptr<Page>& src) {
    if (!src) return nullptr;
    std::unordered_map<const Page*, std::shared_ptr<Page>> memo;
    return copy_page_rec(src, memo);
}

int32_t Vm::copy_page_slot(int32_t slot) {
    Page* p = page(slot);
    if (!p) return alloc_slot(1);
    return new_page_slot(copy_page(heap[slot].page));
}

int32_t Vm::vm_copy(int32_t val, int32_t type) {
    switch (type) {
        case T_STRING:
            return new_string_slot(val >= 0 && val < (int32_t)heap.size() && heap[val].str ? heap[val].str->s : std::string());
        case T_STRUCT:
        case T_DELEGATE:
        case T_ARRAY_INT:
        case T_ARRAY_FLOAT:
        case T_ARRAY_STRING:
        case T_ARRAY_STRUCT:
        case T_ARRAY_BOOL:
        case T_ARRAY_LONG_INT:
        case T_ARRAY_DELEGATE:
        case T_ARRAY_FUNC_TYPE:
        case T_ARRAY:
            return copy_page_slot(val);
        default:
            return val;
    }
}

// ---------------------------------------------------------------- structs
int32_t Vm::alloc_struct(int32_t struct_no) {
    if (struct_no < 0 || struct_no >= (int32_t)ain.structs.size()) return -1;
    const StructDef& s = ain.structs[struct_no];
    auto p = std::make_shared<Page>();
    p->kind = 2;
    p->index = struct_no;
    p->v.resize(s.members.size());
    for (size_t i = 0; i < s.members.size(); i++) {
        if (s.members[i].type.data == T_STRUCT) {
            int32_t inner = alloc_struct(s.members[i].type.struc);
            p->v[i] = inner;
        } else {
            p->v[i] = var_init_typed(s.members[i].type);
        }
    }
    return new_page_slot(p);
}

void Vm::init_struct(int32_t struct_no, int32_t slot) {
    if (struct_no < 0 || struct_no >= (int32_t)ain.structs.size()) return;
    gc_pinned.push_back(slot);
    Page* p = page(slot);
    if (!p) return;
    const StructDef& s = ain.structs[struct_no];
    for (size_t i = 0; i < s.members.size(); i++) {
        if (s.members[i].type.data == T_STRUCT && i < p->v.size()) init_struct(s.members[i].type.struc, p->v[i]);
    }
    if (s.ctor >= 0) {
        int64_t saved = ip;
        size_t sp_before = stack.size();
        push(slot);
        vm_call(s.ctor, slot);
        if (std::getenv("VG_VM_ALLOCDBG") && (struct_no == 22 || struct_no == 23 || struct_no == 35 || struct_no == 42)) {
            Page* pp = page(slot);
            std::fprintf(stderr, "[init_struct] st=%d slot=%d ctor=%d after-ctor v0=%d stackdelta=%zu err=%s\n", struct_no, slot, s.ctor,
                         pp && pp->v.size() > 0 ? pp->v[0] : -9, stack.size() - sp_before, last_error.c_str());
        }
        if (stack.size() > sp_before) stack.resize(sp_before);  // vm_call leaves the pushed slot; keep stack balanced
        ip = saved;
    }
    gc_pinned.pop_back();
}

int32_t Vm::create_struct(int32_t struct_no) {
    int32_t slot = alloc_struct(struct_no);
    gc_pinned.push_back(slot);
    init_struct(struct_no, slot);
    gc_pinned.pop_back();
    return slot;
}

void Vm::destroy_page_slot(int32_t slot) {
    if (slot <= 0 || slot >= (int32_t)heap.size()) return;
    heap[slot].page.reset();
    heap[slot].str.reset();
    heap[slot].type = 0;
    free_slots.push_back(slot);
}

// Explicit delete (A_FREE / delete[]): destroy owned child objects, running
// their AIN destructors so native resources (SP sprites, CharSprite handles,
// timers) are released. Only used at explicit free sites — implicit scope
// aliases must not release shared native handles (e.g. copies of
// CASTextSprite all list the same CharSprite handles).
[[maybe_unused]] static void sys4_free_object(Vm& vm, int32_t slot) {
    if (slot <= 0 || slot >= (int32_t)vm.heap.size() || vm.heap[slot].type != 1 || !vm.heap[slot].page) return;
    static thread_local int depth = 0;
    if (depth > 16) { vm.destroy_page_slot(slot); return; }
    depth++;
    Page* p = vm.heap[slot].page.get();
    if (p->kind == 2 && p->index == 35) {
        // CASTextSprite: release only CharSprite handles that no other live
        // CASTextSprite page still references (value copies share handles;
        // naive destructor calls would blank the active dialogue text).
        std::vector<int32_t> handles;
        if (p->v.size() > 0) {
            Page* arr = vm.page(p->v[0]);
            if (arr && arr->kind == 3) handles = arr->v;
        }
        for (int32_t h : handles) {
            bool same = false;
            for (size_t s = 0; s < vm.heap.size() && !same; s++) {
                if ((int32_t)s == slot) continue;
                HeapSlot& hs = vm.heap[s];
                if (hs.type != 1 || !hs.page || hs.page->kind != 2 || hs.page->index != 35) continue;
                Page* op = hs.page.get();
                if (op->v.empty()) continue;
                Page* oa = vm.page(op->v[0]);
                if (!oa || oa->kind != 3) continue;
                for (int32_t oh : oa->v) if (oh == h) { same = true; break; }
            }
            if (!same && vm.gfx) {
                std::lock_guard<std::recursive_mutex> lk(vm.gfx->mu);
                auto it = vm.gfx->sprites.find(500000 + h);
                if (it != vm.gfx->sprites.end()) vm.gfx->sprites.erase(it);
            }
        }
        // free the handle/offset arrays (member0..3 are int / struct arrays)
        for (size_t i = 0; i < p->v.size() && i < 4; i++) {
            const auto& members = vm.ain.structs[35].members;
            if (i < members.size() && is_array_type(members[i].type.data)) {
                int32_t child = p->v[i];
                if (child > 0 && child < (int32_t)vm.heap.size() && vm.heap[child].page) {
                    p->v[i] = -1;
                    sys4_free_object(vm, child);
                }
            }
        }
    } else if (p->kind == 2 && p->index >= 0 && p->index < (int32_t)vm.ain.structs.size()) {
        int dtor = vm.ain.structs[p->index].dtor;
        if (dtor >= 0) {
            int64_t saved_ip = vm.ip;
            size_t saved_sp = vm.stack.size();
            vm.push(slot);
            vm.vm_call(dtor, slot);
            if (vm.stack.size() > saved_sp) vm.stack.resize(saved_sp);
            vm.ip = saved_ip;
        }
        p = vm.page(slot);
        if (p) {
            const auto& members = vm.ain.structs[p->index].members;
            for (size_t i = 0; i < members.size() && i < p->v.size(); i++) {
                int32_t mt = members[i].type.data;
                if (mt == T_STRUCT || mt == T_DELEGATE || is_array_type(mt)) {
                    int32_t child = p->v[i];
                    if (child > 0 && child < (int32_t)vm.heap.size() && vm.heap[child].page) {
                        p->v[i] = -1;
                        sys4_free_object(vm, child);
                    }
                }
            }
        }
    } else if (p->kind == 3 && vm.array_elem_type(p->a_type) == T_STRUCT) {
        std::vector<int32_t> elems = p->v;
        for (int32_t e : elems) {
            if (e > 0 && e < (int32_t)vm.heap.size() && vm.heap[e].page) sys4_free_object(vm, e);
        }
    }
    depth--;
    if (vm.heap[slot].type != 0) vm.destroy_page_slot(slot);
}

// Approximate AI2 reference counting: returns true when `slot` is still held
// by another page member / local / stack value, in which case a local delete
// must only drop that variable's alias instead of freeing the shared object
// (e.g. `prop = model.GetTextProperty(); ...; SH_LOCALDELETE prop` where the
// value is an embedded member of the model page).
static bool sys4_slot_shared(Vm& vm, int32_t slot, int32_t skip_page_slot, int32_t skip_var) {
    for (size_t s = 0; s < vm.heap.size(); s++) {
        HeapSlot& h = vm.heap[s];
        if (h.type != 1 || !h.page) continue;
        Page* p = h.page.get();
        if (p->kind == 4) {
            for (int32_t v : p->v)
                if (v == slot) return true;
            continue;
        }
        if (p->struct_ptr == slot) return true;
        for (int i = 0; i < (int32_t)p->v.size(); i++) {
            if ((int32_t)s == skip_page_slot && i == skip_var) continue;
            if (p->v[i] != slot) continue;
            int32_t t = vm.variable_type(p, i);
            if (is_heap_ptr_type(t)) return true;
        }
    }
    for (int32_t v : vm.stack)
        if (v == slot) return true;
    return false;
}

// ---------------------------------------------------------------- arrays
std::shared_ptr<Page> Vm::do_alloc_array(int rank, const int32_t* dims, int32_t data_type, int32_t struct_type,
                                         bool init_structs) {
    if (rank < 1) return nullptr;
    int32_t elem_t = array_elem_type(data_type);
    int32_t n = std::max(0, dims[0]);
    auto p = std::make_shared<Page>();
    p->kind = 3;
    p->a_type = data_type;
    p->struct_type = struct_type;
    p->rank = rank;
    p->v.resize((size_t)n);
    for (int32_t i = 0; i < n; i++) {
        if (rank == 1) {
            if (elem_t == T_STRUCT && init_structs)
                p->v[i] = create_struct(struct_type);
            else
                p->v[i] = variable_initval(elem_t);
        } else {
            auto child = do_alloc_array(rank - 1, dims + 1, data_type, struct_type, init_structs);
            p->v[i] = new_page_slot(child);
        }
    }
    return p;
}

std::shared_ptr<Page> Vm::do_realloc_array(std::shared_ptr<Page> src, int rank, const int32_t* dims,
                                           int32_t data_type, int32_t struct_type, bool init_structs) {
    if (!src) return do_alloc_array(rank, dims, data_type, struct_type, init_structs);
    if (src->kind != 3) return src;
    int32_t n = std::max(0, dims[0]);
    int32_t elem_t = array_elem_type(data_type);
    if (n == (int32_t)src->v.size()) return src;
    if (n < (int32_t)src->v.size()) {
        src->v.resize((size_t)n);
        return src;
    }
    size_t old = src->v.size();
    src->v.resize((size_t)n);
    for (size_t i = old; i < (size_t)n; i++) {
        if (rank == 1) {
            if (elem_t == T_STRUCT && init_structs)
                src->v[i] = create_struct(struct_type);
            else
                src->v[i] = variable_initval(elem_t);
        } else {
            auto child = do_alloc_array(rank - 1, dims + 1, data_type, struct_type, init_structs);
            src->v[i] = new_page_slot(child);
        }
    }
    return src;
}

int32_t Vm::numof(Page* p, int rank) {
    if (!p || p->kind != 3 || rank < 1 || rank > p->rank) return 0;
    if (rank == 1) return (int32_t)p->v.size();
    if (p->v.empty()) return 0;
    return numof(page(p->v[0]), rank - 1);
}

void Vm::arr_copy(Page* dst, int dst_i, Page* src, int src_i, int n) {
    if (!dst || !src || n <= 0) return;
    if (dst->kind != 3 || src->kind != 3) return;
    int32_t et = array_elem_type(dst->a_type);
    for (int k = 0; k < n; k++) {
        int di = dst_i + k, si = src_i + k;
        if (di < 0 || di >= (int32_t)dst->v.size() || si < 0 || si >= (int32_t)src->v.size()) break;
        dst->v[di] = vm_copy(src->v[si], et);
    }
}

int Vm::arr_fill(Page* dst, int dst_i, int n, int32_t val) {
    if (!dst || dst->kind != 3) return 0;
    if (dst_i < 0) {
        n += dst_i;
        dst_i = 0;
    }
    if (dst_i >= (int32_t)dst->v.size()) return 0;
    if (dst_i + n > (int32_t)dst->v.size()) n = (int32_t)dst->v.size() - dst_i;
    int32_t et = array_elem_type(dst->a_type);
    for (int k = 0; k < n; k++) dst->v[dst_i + k] = vm_copy(val, et);
    return n;
}

std::shared_ptr<Page> Vm::arr_pushback(std::shared_ptr<Page> dst, int32_t val, int32_t data_type, int32_t struct_type) {
    if (!dst) {
        // Start from an EMPTY array (previously allocated a 1-element default
        // array here, which prepended a phantom 0 to every uninitialized
        // array on its first PushBack — e.g. CharSprite handle 0 duplicated
        // into every CASTextSprite list).
        dst = std::make_shared<Page>();
        dst->kind = 3;
        dst->a_type = data_type;
        dst->struct_type = struct_type;
        dst->rank = 1;
    }
    if (dst->kind != 3) return dst;
    int32_t et = array_elem_type(data_type);
    dst->v.push_back(vm_copy(val, et));
    return dst;
}

std::shared_ptr<Page> Vm::arr_popback(std::shared_ptr<Page> dst) {
    if (dst && dst->kind == 3 && !dst->v.empty()) dst->v.pop_back();
    return dst;
}

std::shared_ptr<Page> Vm::arr_erase(std::shared_ptr<Page> pg, int i, bool& ok) {
    ok = false;
    if (!pg || pg->kind != 3) return pg;
    if (i < 0 || i >= (int32_t)pg->v.size()) return pg;
    pg->v.erase(pg->v.begin() + i);
    ok = true;
    return pg;
}

std::shared_ptr<Page> Vm::arr_insert(std::shared_ptr<Page> pg, int i, int32_t val, int32_t data_type, int32_t struct_type) {
    if (!pg) return arr_pushback(nullptr, val, data_type, struct_type);
    if (pg->kind != 3) return pg;
    if (i < 0) i = 0;
    if (i > (int32_t)pg->v.size()) i = (int32_t)pg->v.size();
    int32_t et = array_elem_type(data_type);
    pg->v.insert(pg->v.begin() + i, vm_copy(val, et));
    return pg;
}

void Vm::arr_sort(Page* pg, int compare_fno) {
    (void)compare_fno;
    if (!pg || pg->kind != 3) return;
    int32_t et = array_elem_type(pg->a_type);
    if (et == T_INT || et == T_BOOL || et == T_LONG_INT)
        std::sort(pg->v.begin(), pg->v.end());
    else if (et == T_FLOAT)
        std::sort(pg->v.begin(), pg->v.end(), [](int32_t a, int32_t b) { return bits_to_float(a) < bits_to_float(b); });
    else if (et == T_STRING)
        std::sort(pg->v.begin(), pg->v.end(), [this](int32_t a, int32_t b) { return str(a) < str(b); });
}

void Vm::arr_sort_mem(Page* pg, int member_no) {
    (void)member_no;
    if (!pg || pg->kind != 3) return;
    if (array_elem_type(pg->a_type) == T_STRUCT) {
        std::sort(pg->v.begin(), pg->v.end(), [this, member_no](int32_t a, int32_t b) {
            Page* pa = page(a);
            Page* pb = page(b);
            if (!pa || !pb) return false;
            int32_t ta = variable_type(pa, member_no);
            if (ta == T_STRING) return str(pa->v[member_no]) < str(pb->v[member_no]);
            return pa->v[member_no] < pb->v[member_no];
        });
    }
}

int Vm::arr_find(Page* pg, int start, int end, int32_t val, int compare_fno) {
    (void)compare_fno;
    if (!pg || pg->kind != 3) return -1;
    int n = (int)pg->v.size();
    if (start < 0) start = 0;
    if (end < 0 || end > n) end = n;
    int32_t et = array_elem_type(pg->a_type);
    for (int i = start; i < end; i++) {
        if (et == T_STRING) {
            if (str(pg->v[i]) == str(val)) return i;
        } else if (pg->v[i] == val) {
            return i;
        }
    }
    return -1;
}

void Vm::arr_reverse(Page* pg) {
    if (pg && pg->kind == 3) std::reverse(pg->v.begin(), pg->v.end());
}

int32_t Vm::delegate_new(int32_t obj, int32_t fun) {
    auto p = std::make_shared<Page>();
    p->kind = 4;
    p->v = {obj, fun, 0};
    return new_page_slot(p);
}

// ---------------------------------------------------------------- execution
int32_t Vm::function_call(int fno, int64_t return_addr) {
    if (fno < 0 || fno >= (int32_t)ain.funcs.size()) return -1;
    const Function& f = ain.funcs[fno];
    {
        // Debug: VG_SYS4_FTRACE="fno,fno,..." logs entries of selected AIN functions.
        static const std::string ft = std::getenv("VG_SYS4_FTRACE") ? (std::string(",") + std::getenv("VG_SYS4_FTRACE") + ",") : std::string();
        if (!ft.empty() && ft.find("," + std::to_string(fno) + ",") != std::string::npos)
            std::fprintf(stderr, "[ft %llu] enter #%d %s\n", (unsigned long long)insn_count, fno, f.name.c_str());
    }
    auto p = std::make_shared<Page>();
    p->kind = 1;
    p->index = fno;
    p->struct_ptr = -1;
    p->v.resize(f.nr_vars);
    for (int i = f.nr_args; i < f.nr_vars; i++) p->v[i] = var_init_typed(i < (int)f.vars.size() ? f.vars[i].type : Type());
    int32_t slot = new_page_slot(p);
    CallFrame fr;
    fr.fno = fno;
    fr.return_addr = return_addr;
    fr.page_slot = slot;
    fr.struct_page = -1;
    fr.call_addr = (uint32_t)ip;
    call_stack.push_back(fr);
    // pop arguments (last first)
    for (int i = f.nr_args - 1; i >= 0; i--) {
        if (stack.empty()) break;
        p->v[i] = pop();
    }
    ip = f.address;
    return slot;
}

void Vm::function_return() {
    if (call_stack.empty()) {
        ip = -1;
        return;
    }
    CallFrame fr = call_stack.back();
    call_stack.pop_back();
    ip = fr.return_addr;
    {
        static const char* rdbg = std::getenv("VG_SYS4_RETDBG");
        if (rdbg && insn_count >= (uint64_t)std::atoll(rdbg)) {
            int32_t bk = call_stack.empty() ? -1 : call_stack.back().fno;
            int32_t bsp = call_stack.empty() ? -2 : call_stack.back().struct_page;
            std::fprintf(stderr, "[ret %llu] #%d %s -> back #%d %s (caller struct_page=%d) stack=%zu\n", (unsigned long long)insn_count, fr.fno,
                         (fr.fno >= 0 && fr.fno < (int32_t)ain.funcs.size()) ? ain.funcs[fr.fno].name.c_str() : "?",
                         bk, (bk >= 0 && bk < (int32_t)ain.funcs.size()) ? ain.funcs[bk].name.c_str() : "?", bsp, stack.size());
        }
    }
}

void Vm::vm_call(int fno, int32_t struct_slot_) {
    if (fno < 0 || fno >= (int32_t)ain.funcs.size()) return;
    size_t base = call_stack.size();
    if (struct_slot_ < 0) {
        function_call(fno, -1);
    } else {
        push(struct_slot_);
        int32_t slot = function_call(fno, -1);
        int32_t sp = pop();
        if (slot >= 0 && !call_stack.empty()) {
            call_stack.back().struct_page = sp;
            Page* p = page(slot);
            if (p) p->struct_ptr = sp;
            {
                static const std::string ft = std::getenv("VG_SYS4_FTRACE_THIS") ? (std::string(",") + std::getenv("VG_SYS4_FTRACE_THIS") + ",") : std::string();
                if (!ft.empty() && sp >= 0 && ft.find("," + std::to_string(fno) + ",") != std::string::npos) {
                    Page* tp = page(sp);
                    std::fprintf(stderr, "[this %llu] fno=%d sp=%d:", (unsigned long long)insn_count, fno, sp);
                    if (tp) for (size_t k = 0; k < tp->v.size() && k < 8; k++) {
                        Page* ep = page(tp->v[k]);
                        std::fprintf(stderr, " v%zu=%d(kind=%d,sz=%zu)", k, tp->v[k], ep ? ep->kind : -1, ep ? ep->v.size() : 0);
                    }
                    std::fprintf(stderr, "\n");
                }
            }
        }
    }
    while (!halted && ip >= 0 && call_stack.size() > base) {
        if (!step_one()) break;
    }
}

// Helper: read instruction argument
static inline int32_t arg_at(const std::vector<uint8_t>& code, int64_t ip, int n) {
    int32_t v = 0;
    size_t off = (size_t)ip + 2 + (size_t)n * 4;
    if (off + 4 <= code.size()) std::memcpy(&v, code.data() + off, 4);
    return v;
}

bool Vm::step_one() {
    if (halted || ip < 0) return false;
    if (ip + 2 > (int64_t)ain.code.size()) {
        halted = true;
        last_error = "instruction pointer out of code";
        return false;
    }
    uint16_t op = 0;
    std::memcpy(&op, ain.code.data() + ip, 2);
    execute_op(op);
    insn_count++;
    {
        static int prog = -2;
        if (prog == -2) prog = std::getenv("VG_VM_PROGRESS") ? 1 : 0;
        if (prog && (insn_count & 0xfffff) == 0) {
            std::fprintf(stderr, "[progress] insns=%llu ip=%lld fn=%s heap=%zu stack=%zu frames=%zu err=%s\n",
                         (unsigned long long)insn_count, (long long)ip, cur_func_name().c_str(), heap.size(), stack.size(),
                         call_stack.size(), last_error.c_str());
            std::fflush(stderr);
        }
    }
    // NOTE: the conservative mark-sweep GC below missed live objects reachable
    // through dynamically typed globals/members and freed them (e.g. Rance02
    // gCGList slot 310 at ~1.7M insns -> "CALLMETHOD invalid this"). Disabled
    // until its marking is proven complete; heap growth is modest (~50k slots
    // per 1200 frames).
    // GC is opt-in (VG_SYS4_GC=1): mark-sweep traces struct pages only conservatively and was observed to intermittently crash Rance6 (~frame 350) after freeing live values; default off for stability.
    static const bool gc_enabled = std::getenv("VG_SYS4_GC") != nullptr;
    if (gc_enabled && (insn_count & 0x1fff) == 0 && heap.size() > 65536 && call_stack.size() < 200) gc();
    if (insn_limit > 0 && insn_count >= insn_limit) {
        halted = true;
        last_error = "instruction limit reached";
    }
    return !halted && ip >= 0;
}

void Vm::gc() {
    size_t n = heap.size();
    if (n < 1024) return;
    std::vector<uint8_t> mark(n, 0);
    std::vector<int32_t> work;
    auto push_slot = [&](int32_t s) {
        if (s >= 0 && s < (int32_t)n && !mark[s]) {
            mark[s] = 1;
            work.push_back(s);
        }
    };
    push_slot(0);
    for (int32_t s : gc_pinned) push_slot(s);
    for (const auto& fr : call_stack) {
        push_slot(fr.page_slot);
        push_slot(fr.struct_page);
    }
    for (int32_t v : stack) push_slot(v);
    while (!work.empty()) {
        int32_t s = work.back();
        work.pop_back();
        HeapSlot& h = heap[s];
        if (h.type != 1 || !h.page) continue;
        Page* p = h.page.get();
        if (p->kind == 4) {
            for (int32_t v : p->v) push_slot(v);
            continue;
        }
        if (p->struct_ptr >= 0) push_slot(p->struct_ptr);
        for (int i = 0; i < (int32_t)p->v.size(); i++) {
            int32_t t = variable_type(p, i);
            if (is_heap_ptr_type(t)) push_slot(p->v[i]);
        }
    }
    size_t freed = 0;
    for (size_t s = 1; s < n; s++) {
        if (!mark[s] && heap[s].type != 0) {
            heap[s].page.reset();
            heap[s].str.reset();
            heap[s].type = 0;
            free_slots.push_back((int32_t)s);
            freed++;
        }
    }
    if (std::getenv("VG_VM_GCDBG")) {
        std::fprintf(stderr, "[gc] n=%zu freed=%zu mark310=%d type310=%d cur_heap_size=%zu g123=%d\n", n, freed,
                     n > 310 ? (int)mark[310] : -1, n > 310 ? (int)heap[310].type : -1, heap.size(),
                     heap[0].page && heap[0].page->v.size() > 123 ? heap[0].page->v[123] : -999);
    }
    (void)freed;
}

std::string Vm::dump_var_info() {
    std::string s = "frames=[";
    for (int i = (int)call_stack.size() - 1; i >= 0 && i >= (int)call_stack.size() - 8; i--) {
        const CallFrame& fr = call_stack[i];
        s += (fr.fno >= 0 && fr.fno < (int32_t)ain.funcs.size() ? ain.funcs[fr.fno].name : "?");
        s += "(page=" + std::to_string(fr.page_slot) + ",this=" + std::to_string(fr.struct_page) + ") ";
    }
    s += "] sp=" + std::to_string(stack.size());
    return s;
}

std::string Vm::cur_func_name() {
    if (call_stack.empty()) return "<none>";
    int fno = call_stack.back().fno;
    if (fno >= 0 && fno < (int32_t)ain.funcs.size()) return ain.funcs[fno].name;
    return "<bad>";
}

void Vm::hll_default_return(int32_t type) {
    hret_type = type;
    hret_set = true;
    switch (type) {
        case T_VOID: hret_set = false; break;
        case T_STRING: hret_str = std::string(); break;
        case T_STRUCT:
        case T_ARRAY_INT:
        case T_ARRAY_FLOAT:
        case T_ARRAY_STRING:
        case T_ARRAY_STRUCT:
        case T_ARRAY_BOOL:
        case T_ARRAY_LONG_INT:
        case T_ARRAY_DELEGATE:
        case T_ARRAY_FUNC_TYPE:
        case T_DELEGATE:
        case T_ARRAY:
            hret_slot = alloc_slot(1);
            break;
        default:
            hret_raw = 0;
            break;
    }
}

void Vm::hll_call(int32_t libno, int32_t fno) {
    if (libno < 0 || libno >= (int32_t)ain.libs.size()) return;
    HllLib& lib = ain.libs[libno];
    if (fno < 0 || fno >= (int32_t)lib.funcs.size()) return;
    HllFunc& f = lib.funcs[fno];

    hargs.clear();
    hargs.resize(f.args.size());
    for (int i = (int)f.args.size() - 1; i >= 0; i--) {
        HArg& a = hargs[i];
        a.type = f.args[i].type.data;
        a.aux = 0;
        switch (a.type) {
            case T_REF_INT:
            case T_REF_LONG_INT:
            case T_REF_BOOL:
            case T_REF_FLOAT: {
                int32_t var = pop();
                int32_t pg = pop();
                a.ref_page = pg;
                a.ref_var = var;
                a.raw = 0;
                break;
            }
            case T_HLL_FUNC: {
                // AIN v11+ Func:95 argument: stack holds [object/env page, function index].
                if (ain.version >= 11) {
                    a.raw = pop();   // function index
                    a.aux = pop();   // object / environment page slot (may be -1)
                } else {
                    a.raw = pop();
                }
                break;
            }
            case T_STRING:
            case T_REF_STRING:
            case T_STRUCT:
            case T_REF_STRUCT:
            case T_ARRAY_INT:
            case T_ARRAY_FLOAT:
            case T_ARRAY_STRING:
            case T_ARRAY_STRUCT:
            case T_ARRAY_BOOL:
            case T_ARRAY_LONG_INT:
            case T_ARRAY_DELEGATE:
            case T_ARRAY_FUNC_TYPE:
            case T_REF_ARRAY_INT:
            case T_REF_ARRAY_FLOAT:
            case T_REF_ARRAY_STRING:
            case T_REF_ARRAY_STRUCT:
            case T_REF_ARRAY:
            case T_DELEGATE:
            case T_REF_DELEGATE:
            case T_ARRAY:
            case T_HLL_PARAM:
            case T_REF_HLL_PARAM:
            case T_IFACE:
            case T_OPTION:
                a.raw = pop();
                break;
            default:
                a.raw = pop();
                break;
        }
    }

    hret_type = 0;
    hret_set = false;
    hret_raw = 0;
    hret_raw2 = 0;
    hret_pair = false;
    hret_str.clear();
    hret_slot = -1;

    if (lib.name == "PartsEngine" && std::getenv("VG_SYS4_CALLER")) {
        const CallFrame* fr = call_stack.empty() ? nullptr : &call_stack.back();
        std::fprintf(stderr, "[pe %llu] %s caller=%s@%lld", (unsigned long long)insn_count, f.name.c_str(), cur_func_name().c_str(),
                     fr ? (long long)fr->return_addr : -1LL);
        if (std::getenv("VG_SYS4_CALLER")[0] == '2') {
            std::fprintf(stderr, " stack:");
            for (int i = (int)call_stack.size() - 1; i >= 0 && i >= (int)call_stack.size() - 5; i--) {
                int fn = call_stack[i].fno;
                std::fprintf(stderr, " <- %s@%lld", (fn >= 0 && fn < (int32_t)ain.funcs.size()) ? ain.funcs[fn].name.c_str() : "?",
                             (long long)call_stack[i].return_addr);
            }
        }
        std::fprintf(stderr, "\n");
    }
    bool trace_noise = f.name == "KEY_GetState" || f.name == "Key_IsDown" || f.name == "Joystick_IsKeyDown" ||
                       f.name == "Joystick_ClearCaptureFlag" || f.name == "SYSTEM_SetReadMessageSkipping" ||
                       f.name == "Mouse_GetWheel" || f.name == "TRANS_Update" || f.name == "Update" || f.name == "Mouse_GetPos" ||
                       f.name == "Mouse_ClearWheel";
    // VG_SYS4_XFILTER="Lib.Func,Lib.Func2": log only the listed HLL calls (exact names).
    static const std::string xfilter = std::getenv("VG_SYS4_XFILTER") ? (std::string(",") + std::getenv("VG_SYS4_XFILTER") + ",") : std::string();
    const bool xf_match = !xfilter.empty() && xfilter.find("," + lib.name + "." + f.name + ",") != std::string::npos;
    if ((trace_hll || std::getenv("VG_SYS4_XLOG") || xf_match) && (!trace_noise || xf_match)) {
        std::string line = lib.name + "." + f.name + "(";
        for (size_t i = 0; i < hargs.size(); i++) {
            if (i) line += ", ";
            const HArg& a = hargs[i];
            switch (a.type) {
                case T_STRING:
                case T_REF_STRING: {
                    std::string u = sys4_to_utf8(str(a.raw), encoding);
                    if (u.size() > 40) u = u.substr(0, 40) + "...";
                    line += "\"" + u + "\"";
                    break;
                }
                case T_REF_INT:
                case T_REF_BOOL:
                case T_REF_LONG_INT:
                    line += "&" + std::to_string(a.ref_var) + ":" + std::to_string(page(a.ref_page) && a.ref_var < (int)page(a.ref_page)->v.size() ? page(a.ref_page)->v[a.ref_var] : 0);
                    break;
                case T_REF_FLOAT:
                    line += "&" + std::to_string(a.ref_var) + ":" + std::to_string(page(a.ref_page) && a.ref_var < (int)page(a.ref_page)->v.size() ? bits_to_float(page(a.ref_page)->v[a.ref_var]) : 0.0f);
                    break;
                case T_FLOAT:
                    line += std::to_string(bits_to_float(a.raw));
                    break;
                case T_STRUCT:
                case T_REF_STRUCT:
                case T_ARRAY_INT:
                case T_ARRAY_FLOAT:
                case T_ARRAY_STRING:
                case T_ARRAY_STRUCT:
                case T_ARRAY_BOOL:
                case T_ARRAY_LONG_INT:
                case T_ARRAY_DELEGATE:
                case T_ARRAY_FUNC_TYPE:
                case T_ARRAY:
                case T_REF_ARRAY:
                case T_DELEGATE:
                case T_REF_DELEGATE:
                    line += "<slot " + std::to_string(a.raw) + ">";
                    break;
                default:
                    line += std::to_string(a.raw);
                    break;
            }
        }
        line += ")";
        if (std::getenv("VG_SYS4_XLOG") || xf_match) {
            std::fprintf(stderr, "[hll %llu] %s\n", (unsigned long long)insn_count, line.c_str());
        } else {
            trace_tail.push_back(line);
            if (trace_tail.size() > 3000) trace_tail.erase(trace_tail.begin(), trace_tail.begin() + 500);
        }
    }

    bool implemented = hll_impl(libno, fno);
    if (!implemented) {
        note_missing(lib.name, f.name);
        hll_default_return(f.ret.data);
    } else if (!hret_set) {
        hll_default_return(f.ret.data);
    }

    // push return value
    int32_t rt = f.ret.data;
    switch (rt) {
        case T_VOID:
            break;
        case T_REF_HLL_PARAM: {
            // AIN v11+: a "generic reference" result. For page-like generic types
            // (structs/delegates) the reference is the single object slot; for
            // value types it is a (container page slot, index) pair.
            if (hret_pair) {
                push(hret_raw);
                push(hret_raw2);
            } else {
                push(hret_raw);
            }
            break;
        }
        case T_STRING: {
            int32_t s = new_string_slot(hret_str);
            push(s);
            break;
        }
        case T_STRUCT:
        case T_ARRAY_INT:
        case T_ARRAY_FLOAT:
        case T_ARRAY_STRING:
        case T_ARRAY_STRUCT:
        case T_ARRAY_BOOL:
        case T_ARRAY_LONG_INT:
        case T_ARRAY_DELEGATE:
        case T_ARRAY_FUNC_TYPE:
        case T_DELEGATE:
        case T_ARRAY:
            push(hret_slot >= 0 ? hret_slot : alloc_slot(1));
            break;
        default:
            push(hret_raw);
            break;
    }
    hll_counts[lib.name + "." + f.name]++;
}

// Invoke an AIN function synchronously from HLL. Used for AIN v11+ callback
// arguments (Func:95): lambda functions and method pointers.
bool Vm::hll_invoke(int32_t fno, int32_t this_slot, const std::vector<int32_t>& args, std::vector<int32_t>& out) {
    out.clear();
    if (fno < 0 || fno >= (int32_t)ain.funcs.size()) return false;
    if (ain.funcs[(size_t)fno].is_label) return false;
    size_t base = call_stack.size();
    size_t sp0 = stack.size();
    int64_t saved_ip = ip;
    for (int32_t a : args) push(a);
    int32_t slot = function_call(fno, -1);
    if (slot < 0 || call_stack.size() != base + 1) {
        if (stack.size() > sp0) stack.resize(sp0);
        return false;
    }
    call_stack.back().struct_page = this_slot;
    Page* lp = page(slot);
    if (lp) lp->struct_ptr = this_slot;
    while (!halted && ip >= 0 && call_stack.size() > base) {
        if (!step_one()) break;
    }
    ip = saved_ip;
    if (stack.size() > sp0) {
        out.assign(stack.begin() + (long)sp0, stack.end());
        stack.resize(sp0);
    }
    return true;
}

// Generic arrays (AIN v11+ `array<T>`): variable slots hold a heap slot whose
// page is the array. The declared type carries the element struct number in
// Type::struc (or -1 for primitives); the element primitive kind is bound by
// the third CALLHLL operand (hll_gen_type) on first use.
std::shared_ptr<Page> Vm::gen_array_ensure(int32_t slot, int32_t elem_type) {
    if (slot <= 0 || slot >= (int32_t)heap.size()) return nullptr;
    HeapSlot& h = heap[slot];
    if (h.type == 2) return nullptr;
    if (!h.page) {
        h.type = 1;
        auto p = std::make_shared<Page>();
        p->kind = 3;
        p->rank = 1;
        p->a_type = elem_type > 0 ? elem_type : 0;
        p->struct_type = -1;
        h.page = p;
    }
    Page* p = h.page.get();
    if (!p || p->kind != 3) return nullptr;
    if ((p->a_type <= 0 || p->a_type == T_ARRAY || p->a_type == T_REF_ARRAY || p->a_type == T_OPTION) && elem_type > 0) p->a_type = elem_type;
    return h.page;
}

int32_t Vm::gen_elem_init(int32_t elem_type) {
    if (elem_type == T_STRING) return new_string_slot(std::string());
    if (elem_type == T_ARRAY || elem_type == T_REF_ARRAY) {
        auto p = std::make_shared<Page>();
        p->kind = 3;
        p->a_type = 0;
        p->struct_type = -1;
        p->rank = 1;
        return new_page_slot(p);
    }
    return 0;
}

int32_t Vm::gen_elem_copy(int32_t val, int32_t elem_type) {
    if (elem_type == T_STRING) {
        return new_string_slot(val >= 0 && val < (int32_t)heap.size() && heap[val].str ? heap[val].str->s : std::string());
    }
    return val;
}

const std::string& Vm::hraw(int i) {
    static const std::string empty;
    if (i < 0 || i >= (int)hargs.size()) return empty;
    return str(hargs[i].raw);
}
std::string Vm::decode_native(const std::string& raw) {
    if (raw.empty()) return raw;
    // Fan patches mix encodings inside one game: original CP932/GBK script text
    // plus UTF-8 strings injected by the translator. A byte run that is already
    // valid UTF-8 with at least one multi-byte sequence is passed through
    // untouched instead of being re-decoded into mojibake.
    {
        bool hi = false;
        for (unsigned char c : raw) if (c >= 0x80) { hi = true; break; }
        if (hi && is_valid_utf8(raw)) return raw;
    }
    if (game_cfg.text.has_encoding) {
        std::string out, derr;
        vgemu::TextEncoding used = vgemu::TextEncoding::Unknown;
        if (vgemu::game_config_decode_text(game_cfg, (const uint8_t*)raw.data(), raw.size(), out, &used, &derr)) return out;
        static bool logged = false;
        if (!logged) {
            logged = true;
            std::fprintf(stderr, "[vgemu_config] strict decode failed (%s); keeping native bytes\n", derr.c_str());
        }
        return raw;
    }
    return sys4_to_utf8(raw, encoding);
}
std::string Vm::hutf8(int i) { return decode_native(hraw(i)); }
void Vm::ret_string(const std::string& utf8) {
    hret_type = T_STRING;
    hret_str = sys4_from_utf8(utf8, encoding);
    hret_set = true;
}
void Vm::ret_raw_string(const std::string& native) {
    hret_type = T_STRING;
    hret_str = native;
    hret_set = true;
}

void Vm::log_hll(const std::string& s) {
    if (!trace_hll) return;
    trace_tail.push_back(s);
    if ((int)trace_tail.size() > 64) trace_tail.erase(trace_tail.begin());
}

void Vm::note_missing(const std::string& lib, const std::string& fn) {
    std::string k = lib + "." + fn;
    auto it = missing_hll_counts.find(k);
    if (it == missing_hll_counts.end()) {
        missing_hll_counts[k] = 1;
        missing_hll.push_back(k);
        if ((int)missing_hll.size() > 4000) missing_hll.erase(missing_hll.begin());
    } else {
        it->second++;
    }
}

int64_t Vm::wait_until_tick(int64_t target) {
    std::unique_lock<std::mutex> lk(wait_mu);
    if (tick_counter >= target) return tick_counter;
    idle_tick.store(tick_counter);
    wait_cv.wait_for(lk, std::chrono::seconds(30), [&] { return tick_counter >= target || halted.load(); });
    idle_tick.store(-1);
    return tick_counter;
}
void Vm::wait_frames(int n) {
    if (n <= 0) { std::this_thread::yield(); return; }
    int64_t target = tick_counter + n;
    wait_until_tick(target);
}
void Vm::wait_ms(int ms) {
    if (ms <= 0) { wait_frames(1); return; }
    int64_t frames = (ms + 15) / 16;
    if (frames < 1) frames = 1;
    wait_frames((int)frames);
}
void Vm::sleep_yield() { wait_frames(1); }
void Vm::request_tick_wait() {}

// ---------------------------------------------------------------- instruction interpreter
void Vm::execute_op(uint16_t opcode) {
    auto arg = [&](int n) { return arg_at(ain.code, ip, n); };
    auto owidth = [&]() -> int64_t { return 2 + (int64_t)op_nargs(opcode) * 4; };
    auto adv = [&]() { ip += owidth(); };
    bool jumped = false;
    // Optional instruction trace for a PC range: VG_VM_TRACE="lo-hi" (or "lo-hi,lo2-hi2")
    int64_t dbg_pc = ip;
    bool dbg_on = false;
    static std::vector<std::pair<int64_t, int64_t>> dbg_ranges;
    static bool dbg_init = false;
    if (!dbg_init) {
        dbg_init = true;
        const char* e = std::getenv("VG_VM_TRACE");
        while (e && *e) {
            long long lo = 0, hi = 0;
            int used = 0;
            if (std::sscanf(e, "%lld-%lld%n", &lo, &hi, &used) == 2) {
                dbg_ranges.push_back({lo, hi});
                e += used;
                while (*e == ',' || *e == ' ') e++;
            } else break;
        }
    }
    for (auto& r : dbg_ranges)
        if (dbg_pc >= r.first && dbg_pc <= r.second) { dbg_on = true; break; }
    if (dbg_on) {
        std::fprintf(stderr, "[pre] pc=%lld op=%04x stack(%zu)=", (long long)dbg_pc, opcode, stack.size());
        for (size_t k = stack.size() > 0 ? stack.size() - 1 : 0, c = 0; k < stack.size() && c < 5; k--, c++)
            std::fprintf(stderr, " %d", stack[k]);
        std::fprintf(stderr, " | this=%d local=%d\n", struct_slot(), local_slot());
    }

    switch (opcode) {
        // stack
        case OP_PUSH: push(arg(0)); break;
        case OP_POP: if (!stack.empty()) pop(); break;
        case OP_F_PUSH: push(arg(0)); break;
        case OP_REF: {
            int32_t* p = pop_var();
            push(*p);
            break;
        }
        case OP_REFREF: {
            int32_t* p = pop_var();
            push(p[0]);
            push(p[1]);
            break;
        }
        case OP_DUP: push(peek(0)); break;
        case OP_DUP2: {
            int32_t a = peek(1), b = peek(0);
            push(a);
            push(b);
            break;
        }
        case OP_DUP_X2: {
            int32_t a = peek(2), b = peek(1), c = peek(0);
            set_top(2, c);
            set_top(1, a);
            set_top(0, b);
            push(c);
            break;
        }
        case OP_DUP2_X1: {
            int32_t a = peek(2), b = peek(1), c = peek(0);
            set_top(2, b);
            set_top(1, c);
            set_top(0, a);
            push(b);
            push(c);
            break;
        }
        case OP_DUP_U2: push(peek(1)); break;
        case OP_SWAP: {
            int32_t a = peek(1);
            set_top(1, peek(0));
            set_top(0, a);
            break;
        }
        // variables
        case OP_PUSHGLOBALPAGE: push(0); break;
        case OP_PUSHLOCALPAGE: push(local_slot()); break;
        case OP_PUSHSTRUCTPAGE: push(struct_slot()); break;
        case OP_ASSIGN:
        case OP_F_ASSIGN: {
            int32_t val = pop();
            int32_t* p = pop_var();
            *p = val;
            push(val);
            break;
        }
        case OP_SH_GLOBALREF: push(global_get(arg(0))); break;
        case OP_SH_LOCALREF: push(local_get(arg(0))); break;
        case OP_SH_STRUCTREF: push(member_get(arg(0))); break;
        case OP_SH_LOCALASSIGN: local_set(arg(0), arg(1)); break;
        case OP_SH_LOCALINC: local_set(arg(0), local_get(arg(0)) + 1); break;
        case OP_SH_LOCALDEC: local_set(arg(0), local_get(arg(0)) - 1); break;
        case OP_SH_LOCALDELETE: {
            int32_t s = local_get(arg(0));
            if (s > 0 && !sys4_slot_shared(*this, s, local_slot(), arg(0))) destroy_page_slot(s);
            local_set(arg(0), -1);
            break;
        }
        case OP_SH_LOCALCREATE: {
            int32_t s = create_struct(arg(1));
            if (arg(1) < 0 || arg(1) >= (int32_t)ain.structs.size()) {
                if (last_error.empty()) last_error = "create_struct bad struct no " + std::to_string(arg(1)) + " at " + std::to_string(ip);
                s = -1;
            }
            local_set(arg(0), s);
            break;
        }
        case OP_R_ASSIGN: {
            int32_t src_var = pop(), src_page = pop(), dst_var = pop();
            int32_t dst_slot = pop();
            Page* dst = page(dst_slot);
            if (dst) {
                if (dst_var >= 0 && dst_var + 1 < (int32_t)dst->v.size()) {
                    dst->v[dst_var] = src_page;
                    dst->v[dst_var + 1] = src_var;
                }
            }
            if (ain.version >= 11) {
                // v11+: leaves the *source* reference pair on the stack so that a
                // following ASSIGN writes through it (e.g. `arr.EmplaceBack() <- v`).
                push(src_page);
                push(src_var);
            } else {
                push(dst_slot);
                push(dst_var);
            }
            break;
        }
        case OP_R_EQUALE: {
            int32_t rv = pop(), rp = pop(), lv = pop(), lp = pop();
            push(rp == lp && rv == lv ? 1 : 0);
            break;
        }
        case OP_R_NOTE: {
            int32_t rv = pop(), rp = pop(), lv = pop(), lp = pop();
            push((rp == lp && rv == lv) ? 0 : 1);
            break;
        }
        case OP_NEW: {
            // AIN v11+: NEW carries (struct type, ctor func or -1) as operands;
            // before v11 the struct number is popped from the stack.
            if (ain.version < 11) {
                int32_t s = create_struct(pop());
                push(s);
                break;
            }
            int32_t struct_no = arg(0), ctor = arg(1);
            if (struct_no < 0 || struct_no >= (int32_t)ain.structs.size()) {
                if (last_error.empty()) last_error = "NEW bad struct no " + std::to_string(struct_no) + " at " + std::to_string(ip);
                push(-1);
                break;
            }
            int32_t s = alloc_struct(struct_no);
            if (ctor >= 0 && ctor < (int32_t)ain.funcs.size()) {
                // Constructor args are on the stack; the new object slot is placed
                // below them so that it is the result once the ctor returns.
                gc_pinned.push_back(s);
                int n = ain.funcs[ctor].nr_args;
                std::vector<int32_t> cargs((size_t)std::max(0, n));
                for (int k = n - 1; k >= 0; k--) cargs[(size_t)k] = pop();
                push(s);
                for (int k = 0; k < n; k++) push(cargs[(size_t)k]);
                function_call(ctor, ip + owidth());
                call_stack.back().struct_page = s;
                Page* lp = page(call_stack.back().page_slot);
                if (lp) lp->struct_ptr = s;
                gc_pinned.pop_back();
                jumped = true;
            } else {
                push(s);
            }
            break;
        }
        case OP_DEL: {
            int32_t s = pop();
            if (s > 0 && !sys4_slot_shared(*this, s, -1, -1)) destroy_page_slot(s);
            break;
        }
        case OP_SP_INC: {
            // Stack-page increment helper emitted after DUP in reference-return
            // methods (`SH_STRUCTREF n; DUP; SP_INC; RETURN`): consumes the
            // duplicated copy so the caller sees a single return value.
            if (!stack.empty()) pop();
            break;
        }
        case OP_SP_DEC: {
            int32_t s = pop();
            if (s > 0 && !sys4_slot_shared(*this, s, -1, -1)) destroy_page_slot(s);
            break;
        }
        case OP_OBJSWAP: {
            pop();  // type
            int32_t* b = pop_var();
            int32_t* a = pop_var();
            int32_t tmp = *a;
            *a = *b;
            *b = tmp;
            break;
        }
        // control flow
        case OP_CALLFUNC: {
            int32_t fno = arg(0);
            function_call(fno, ip + owidth());
            jumped = true;
            break;
        }
        case OP_CALLFUNC2: {
            pop();  // function type
            int32_t fno = pop();
            function_call(fno, ip + owidth());
            jumped = true;
            break;
        }
        case OP_CALLMETHOD: {
            int32_t fno = arg(0);
            if (ain.version >= 11) {
                // AIN v11+ convention: CALLMETHOD <nargs>, stack is
                // [struct_page, function_index, arg0 .. argN-1].
                int nargs = arg(0);
                if (nargs < 0) nargs = 0;
                if (nargs > (int)stack.size()) nargs = (int)stack.size();
                std::vector<int32_t> a((size_t)nargs);
                for (int i = nargs - 1; i >= 0; i--) a[(size_t)i] = pop();
                fno = stack.empty() ? -1 : pop();
                if (fno < 0 || fno >= (int32_t)ain.funcs.size()) {
                    if (last_error.empty())
                        last_error = "CALLMETHOD bad fno=" + std::to_string(fno) + " nargs=" + std::to_string(nargs) + " at " +
                                     std::to_string(ip) + " in " + cur_func_name();
                    for (int i = 0; i < nargs; i++) push(a[(size_t)i]);
                    jumped = true;  // halt below via no-progress? keep PC advancing to avoid loop
                    ip += owidth();
                    break;
                }
                for (int i = 0; i < nargs; i++) push(a[(size_t)i]);
            }
            uint32_t call_pc = (uint32_t)ip;
            std::string caller = cur_func_name();
            {
                static int cdbg2 = -1;
                if (cdbg2 < 0) cdbg2 = std::getenv("VG_VM_CLICKDBG") ? 1 : 0;
                if (cdbg2 && fno == 397) {
                    int32_t th = stack.size() > 1 ? stack[stack.size() - 2] : 0;
                    Page* tp = page(th);
                    std::fprintf(stderr, "[IsClick call] pc=%u insns=%llu this=%d arg=%d", call_pc, (unsigned long long)insn_count, th,
                                 stack.empty() ? 0 : stack.back());
                    if (tp && tp->v.size() >= 4) std::fprintf(stderr, " m=[%d,%d,%d,%d]", tp->v[0], tp->v[1], tp->v[2], tp->v[3]);
                    std::fprintf(stderr, "\n");
                }
            }
            {
                static const std::string ftt = std::getenv("VG_SYS4_FTRACE_THIS") ? (std::string(",") + std::getenv("VG_SYS4_FTRACE_THIS") + ",") : std::string();
                if (!ftt.empty() && fno >= 0 && fno < (int32_t)ain.funcs.size() && ftt.find("," + std::to_string(fno) + ",") != std::string::npos) {
                    int nargs = ain.funcs[fno].nr_args;
                    int32_t th = (int)stack.size() > nargs ? stack[stack.size() - 1 - nargs] : 0;
                    Page* tp = page(th);
                    std::fprintf(stderr, "[this %llu] fno=%d th=%d:", (unsigned long long)insn_count, fno, th);
                    if (tp) for (size_t k = 0; k < tp->v.size() && k < 8; k++) {
                        Page* ep = page(tp->v[k]);
                        std::fprintf(stderr, " v%zu=%d(kind=%d,sz=%zu)", k, tp->v[k], ep ? ep->kind : -1, ep ? ep->v.size() : 0);
                    }
                    std::fprintf(stderr, "\n");
                }
            }
            {
                static int calldbg = -1;
                if (calldbg < 0) calldbg = std::getenv("VG_VM_CALLDBG") ? 1 : 0;
                if (calldbg && (ain.funcs[fno].name.find("Click@") != std::string::npos || ain.funcs[fno].name.find("GMenuView@") != std::string::npos || ain.funcs[fno].name.find("MouseCursor") != std::string::npos || fno == 114)) {
                    int nargs = ain.funcs[fno].nr_args;
                    int32_t th = (int)stack.size() > nargs ? stack[stack.size() - 1 - nargs] : 0;
                    Page* tp = page(th);
                    std::fprintf(stderr, "[call] %u -> #%d %s insns=%llu this=%d(k=%d,ix=%d) args=", call_pc, fno, ain.funcs[fno].name.c_str(),
                                 (unsigned long long)insn_count, th, tp ? tp->kind : -1, tp ? tp->index : -1);
                    for (int a = 0; a < nargs; a++) std::fprintf(stderr, "%d,", stack[stack.size() - nargs + a]);
                    if (tp && tp->v.size() >= 4) std::fprintf(stderr, " [m0=%d m1=%d m2=%d m3=%d]", tp->v[0], tp->v[1], tp->v[2], tp->v[3]);
                    if (fno == 86 && tp && tp->v.size() >= 1) std::fprintf(stderr, " [handle=%d]", tp->v[0]);
                    if (fno == 103 && tp && tp->v.size() >= 3) {
                        Page* arr = page(tp->v[0]);
                        std::fprintf(stderr, " [active=%d show=%d arrSlot=%d arrSz=%zu]", tp->v[1], tp->v[2], tp->v[0], arr ? arr->v.size() : (size_t)999);
                        if (arr) for (size_t ei = 0; ei < arr->v.size() && ei < 8; ei++) {
                            Page* sp = page(arr->v[ei]);
                            std::fprintf(stderr, " e%zu(slot=%d,h=%d)", ei, arr->v[ei], sp && sp->v.size() >= 1 ? sp->v[0] : -9);
                        }
                    }
                    if (fno == 114 && tp && tp->v.size() >= 9) std::fprintf(stderr, " [CG=%d x=%d y=%d z=%d alpha=%d show=%d w=%d h=%d spr=%d]", tp->v[0], tp->v[1], tp->v[2], tp->v[3], tp->v[4], tp->v[5], tp->v[6], tp->v[7], tp->v[8]);
                    if (tp && tp->v.size() > 0 && ain.funcs[fno].name.find("GMenuView@") != std::string::npos && tp->v.size() >= 17)
                        std::fprintf(stderr, " [result=%d,%d sel=%d cur=%d exit=%d]", tp->v[0], tp->v[5], tp->v[6], tp->v[10], tp->v[0]);
                    std::fprintf(stderr, "\n");
                }
            }
            function_call(fno, ip + owidth());
            int32_t struct_pg = pop();
            if (!page(struct_pg) && last_error.empty()) {
                last_error = "CALLMETHOD invalid this=" + std::to_string(struct_pg) + " fno=" + std::to_string(fno) + " at " + std::to_string(call_pc) +
                             " caller=" + caller + " arg0=" + std::to_string(arg(0)) + " sp=" + std::to_string(stack.size()) + " frames=" + dump_var_info();
                // Do not halt: several titles probe methods on null handles during
                // startup and recover on their own. Struct member writes guard
                // themselves separately.
            }
            if (struct_pg < 0 || !page(struct_pg)) {
                static const bool tdbg = std::getenv("VG_SYS4_THISDBG") != nullptr;
                if (tdbg) std::fprintf(stderr, "[cm-this %llu] fno=%d caller=%s struct_pg=%d top=%d\n", (unsigned long long)insn_count, fno, caller.c_str(), struct_pg, stack.empty() ? -9 : stack.back());
            }
            if (!call_stack.empty()) {
                call_stack.back().struct_page = struct_pg;
                Page* lp = page(call_stack.back().page_slot);
                if (lp) lp->struct_ptr = struct_pg;
            }
            jumped = true;
            break;
        }
        case OP_CALLHLL:
            // AIN v11+: third operand is the bound generic type for HLL param args.
            hll_gen_type = ain.version >= 11 ? arg(2) : -1;
            hll_call(arg(0), arg(1));
            break;
        case OP_RETURN: {
            {
                static int cdbg = -1;
                if (cdbg < 0) cdbg = std::getenv("VG_VM_CLICKDBG") ? 1 : 0;
                if (cdbg && cur_func_name().find("CASClick@IsClick") != std::string::npos) {
                    std::fprintf(stderr, "[IsClick ret] insns=%llu top=%d stack(%zu)\n", (unsigned long long)insn_count,
                                 stack.empty() ? -999 : stack.back(), stack.size());
                }
            }
            function_return();
            jumped = true;
            break;
        }
        case OP_CALLSYS: system_call(arg(0)); break;
        case OP_CALLONJUMP: {
            int32_t s = pop();
            if (!ain.scenario_labels.empty()) push(0);
            else push(new_page_slot(nullptr));
            (void)s;
            break;
        }
        case OP_SJUMP: {
            int32_t addr = pop();
            ip = addr;
            jumped = true;
            break;
        }
        case OP_MSG: {
            int32_t idx = arg(0);
            if (ain.msgf < 0) break;
            push(idx);
            push((int32_t)ain.messages.size());
            push(new_string_slot(idx >= 0 && idx < (int32_t)ain.messages.size() ? ain.messages[idx] : std::string()));
            function_call(ain.msgf, ip + owidth());
            jumped = true;
            break;
        }
        case OP_JUMP: ip = arg(0); jumped = true; break;
        case OP_IFZ: {
            int32_t v = pop();
            if (!v) { ip = arg(0); jumped = true; }
            break;
        }
        case OP_IFNZ: {
            int32_t v = pop();
            if (v) { ip = arg(0); jumped = true; }
            break;
        }
        case OP_SWITCH: {
            int32_t val = pop();
            int32_t no = arg(0);
            int64_t next = ip + owidth();
            ip = next;
            jumped = true;
            if (no >= 0 && no < (int32_t)ain.switches.size()) {
                const SwitchDef& sw = ain.switches[no];
                if (std::getenv("VG_SYS4_SWDBG")) {
                    static std::set<int> dumped;
                    if (dumped.insert(no).second) {
                        std::fprintf(stderr, "[switch %d] fn=%s default=%d cases:", no, cur_func_name().c_str(), sw.default_addr);
                        for (auto& c : sw.cases) std::fprintf(stderr, " %d->%d", c.first, c.second);
                        std::fprintf(stderr, " (val=%d)\n", val);
                    }
                }
                for (auto& c : sw.cases)
                    if (c.first == val) { ip = c.second; break; }
                if (ip == next && sw.default_addr > 0) ip = sw.default_addr;
            }
            break;
        }
        case OP_STRSWITCH: {
            int32_t slot = pop();
            std::string v = str(slot);
            int32_t no = arg(0);
            int64_t next = ip + owidth();
            ip = next;
            jumped = true;
            if (no >= 0 && no < (int32_t)ain.switches.size()) {
                const SwitchDef& sw = ain.switches[no];
                for (auto& c : sw.cases) {
                    if (c.first >= 0 && c.first < (int32_t)ain.strings.size() && ain.strings[c.first] == v) {
                        ip = c.second;
                        break;
                    }
                }
                if (ip == next && sw.default_addr > 0) ip = sw.default_addr;
            }
            break;
        }
        case OP_ASSERT: {
            pop();
            pop();
            pop();
            pop();
            break;
        }
        // arithmetic
        case OP_INV: set_top(0, -peek(0)); break;
        case OP_NOT: set_top(0, !peek(0)); break;
        case OP_COMPL: set_top(0, ~peek(0)); break;
        case OP_ADD: { int32_t b = pop(); set_top(0, peek(0) + b); break; }
        case OP_SUB: { int32_t b = pop(); set_top(0, peek(0) - b); break; }
        case OP_MUL: { int32_t b = pop(); set_top(0, peek(0) * b); break; }
        case OP_DIV: { int32_t b = pop(); set_top(0, b ? peek(0) / b : 0); break; }
        case OP_MOD: { int32_t b = pop(); set_top(0, b ? peek(0) % b : 0); break; }
        case OP_AND: { int32_t b = pop(); set_top(0, peek(0) & b); break; }
        case OP_OR: { int32_t b = pop(); set_top(0, peek(0) | b); break; }
        case OP_XOR: { int32_t b = pop(); set_top(0, peek(0) ^ b); break; }
        case OP_LSHIFT: { int32_t b = pop(); set_top(0, peek(0) << b); break; }
        case OP_RSHIFT: { int32_t b = pop(); set_top(0, peek(0) >> b); break; }
        case OP_LT: { int32_t b = pop(), a = pop(); push(a < b ? 1 : 0); break; }
        case OP_GT: { int32_t b = pop(), a = pop(); push(a > b ? 1 : 0); break; }
        case OP_LTE: { int32_t b = pop(), a = pop(); push(a <= b ? 1 : 0); break; }
        case OP_GTE: { int32_t b = pop(), a = pop(); push(a >= b ? 1 : 0); break; }
        case OP_NOTE: { int32_t b = pop(), a = pop(); push(a != b ? 1 : 0); break; }
        case OP_EQUALE: { int32_t b = pop(), a = pop(); push(a == b ? 1 : 0); break; }
        case OP_CMP: { int32_t b = pop(), a = pop(); push(a < b ? -1 : (a > b ? 1 : 0)); break; }
        case OP_PLUSA: { int32_t n = pop(); int32_t* p = pop_var(); *p += n; push(*p); break; }
        case OP_MINUSA: { int32_t n = pop(); int32_t* p = pop_var(); *p -= n; push(*p); break; }
        case OP_MULA: { int32_t n = pop(); int32_t* p = pop_var(); *p *= n; push(*p); break; }
        case OP_DIVA: { int32_t n = pop(); int32_t* p = pop_var(); *p = n ? *p / n : 0; push(*p); break; }
        case OP_MODA: { int32_t n = pop(); int32_t* p = pop_var(); *p = n ? *p % n : 0; push(*p); break; }
        case OP_ANDA: { int32_t n = pop(); int32_t* p = pop_var(); *p &= n; push(*p); break; }
        case OP_ORA: { int32_t n = pop(); int32_t* p = pop_var(); *p |= n; push(*p); break; }
        case OP_XORA: { int32_t n = pop(); int32_t* p = pop_var(); *p ^= n; push(*p); break; }
        case OP_LSHIFTA: { int32_t n = pop(); int32_t* p = pop_var(); *p <<= n; push(*p); break; }
        case OP_RSHIFTA: { int32_t n = pop(); int32_t* p = pop_var(); *p >>= n; push(*p); break; }
        case OP_INC: { int32_t* p = pop_var(); (*p)++; break; }
        case OP_DEC: { int32_t* p = pop_var(); (*p)--; break; }
        case OP_ITOB: set_top(0, peek(0) ? 1 : 0); break;
        // long int (32-bit clamped semantics)
        case OP_ITOLI: break;
        case OP_LI_ADD: { int32_t b = pop(); set_top(0, peek(0) + b); break; }
        case OP_LI_SUB: { int32_t b = pop(); set_top(0, peek(0) - b); break; }
        case OP_LI_MUL: { int32_t b = pop(); set_top(0, peek(0) * b); break; }
        case OP_LI_DIV: { int32_t b = pop(); set_top(0, b ? peek(0) / b : 0); break; }
        case OP_LI_MOD: { int32_t b = pop(); set_top(0, b ? peek(0) % b : 0); break; }
        case OP_LI_ASSIGN: { int32_t v = pop(); int32_t* p = pop_var(); *p = v; push(v); break; }
        case OP_LI_PLUSA: { int32_t n = pop(); int32_t* p = pop_var(); *p += n; push(*p); break; }
        case OP_LI_MINUSA: { int32_t n = pop(); int32_t* p = pop_var(); *p -= n; push(*p); break; }
        case OP_LI_MULA: { int32_t n = pop(); int32_t* p = pop_var(); *p *= n; push(*p); break; }
        case OP_LI_DIVA: { int32_t n = pop(); int32_t* p = pop_var(); *p = n ? *p / n : 0; push(*p); break; }
        case OP_LI_MODA: { int32_t n = pop(); int32_t* p = pop_var(); *p = n ? *p % n : 0; push(*p); break; }
        case OP_LI_ANDA: { int32_t n = pop(); int32_t* p = pop_var(); *p &= n; push(*p); break; }
        case OP_LI_ORA: { int32_t n = pop(); int32_t* p = pop_var(); *p |= n; push(*p); break; }
        case OP_LI_XORA: { int32_t n = pop(); int32_t* p = pop_var(); *p ^= n; push(*p); break; }
        case OP_LI_LSHIFTA: { int32_t n = pop(); int32_t* p = pop_var(); *p <<= n; push(*p); break; }
        case OP_LI_RSHIFTA: { int32_t n = pop(); int32_t* p = pop_var(); *p >>= n; push(*p); break; }
        case OP_LI_INC: { int32_t* p = pop_var(); (*p)++; break; }
        case OP_LI_DEC: { int32_t* p = pop_var(); (*p)--; break; }
        // float
        case OP_FTOI: set_top(0, (int32_t)bits_to_float(peek(0))); break;
        case OP_ITOF: set_top(0, float_to_bits((float)peek(0))); break;
        case OP_F_INV: set_top(0, float_to_bits(-bits_to_float(peek(0)))); break;
        case OP_F_ADD: { float b = bits_to_float(pop()); set_top(0, float_to_bits(bits_to_float(peek(0)) + b)); break; }
        case OP_F_SUB: { float b = bits_to_float(pop()); set_top(0, float_to_bits(bits_to_float(peek(0)) - b)); break; }
        case OP_F_MUL: { float b = bits_to_float(pop()); set_top(0, float_to_bits(bits_to_float(peek(0)) * b)); break; }
        case OP_F_DIV: { float b = bits_to_float(pop()); set_top(0, float_to_bits(bits_to_float(peek(0)) / b)); break; }
        case OP_F_LT: { float b = bits_to_float(pop()); set_top(0, bits_to_float(peek(0)) < b ? 1 : 0); break; }
        case OP_F_GT: { float b = bits_to_float(pop()); set_top(0, bits_to_float(peek(0)) > b ? 1 : 0); break; }
        case OP_F_LTE: { float b = bits_to_float(pop()); set_top(0, bits_to_float(peek(0)) <= b ? 1 : 0); break; }
        case OP_F_GTE: { float b = bits_to_float(pop()); set_top(0, bits_to_float(peek(0)) >= b ? 1 : 0); break; }
        case OP_F_NOTE: { float b = bits_to_float(pop()); set_top(0, bits_to_float(peek(0)) != b ? 1 : 0); break; }
        case OP_F_EQUALE: { float b = bits_to_float(pop()); set_top(0, bits_to_float(peek(0)) == b ? 1 : 0); break; }
        case OP_F_PLUSA: { float n = bits_to_float(pop()); int32_t* p = pop_var(); *p = float_to_bits(bits_to_float(*p) + n); push(*p); break; }
        case OP_F_MINUSA: { float n = bits_to_float(pop()); int32_t* p = pop_var(); *p = float_to_bits(bits_to_float(*p) - n); push(*p); break; }
        case OP_F_MULA: { float n = bits_to_float(pop()); int32_t* p = pop_var(); *p = float_to_bits(bits_to_float(*p) * n); push(*p); break; }
        case OP_F_DIVA: { float n = bits_to_float(pop()); int32_t* p = pop_var(); *p = float_to_bits(bits_to_float(*p) / n); push(*p); break; }
        // strings
        case OP_S_PUSH: {
            int32_t idx = arg(0);
            push(new_string_slot(idx >= 0 && idx < (int32_t)ain.strings.size() ? ain.strings[idx] : std::string()));
            break;
        }
        case OP_S_POP: { int32_t s = pop(); destroy_page_slot(s); break; }
        case OP_S_REF: {
            int32_t* p = pop_var();
            push(new_string_slot(str(*p)));
            break;
        }
        case OP_S_REFREF: {
            int32_t* p = pop_var();
            push(p[0]);
            push(p[1]);
            break;
        }
        case OP_S_ASSIGN: {
            int32_t rval = peek(0);
            int32_t lval = peek(1);
            set_str(lval, str(rval));
            set_top(1, rval);
            pop();
            break;
        }
        case OP_S_PLUSA:
        case OP_S_PLUSA2: {
            int32_t a = peek(1), b = peek(0);
            set_str(a, str(a) + str(b));
            destroy_page_slot(b);
            pop();
            pop();
            push(new_string_slot(str(a)));
            break;
        }
        case OP_S_ADD: {
            int32_t b = pop(), a = pop();
            push(new_string_slot(str(a) + str(b)));
            destroy_page_slot(a);
            destroy_page_slot(b);
            break;
        }
        case OP_S_LT: { int32_t b = pop(), a = pop(); push(str(a) < str(b) ? 1 : 0); break; }
        case OP_S_GT: { int32_t b = pop(), a = pop(); push(str(a) > str(b) ? 1 : 0); break; }
        case OP_S_LTE: { int32_t b = pop(), a = pop(); push(str(a) <= str(b) ? 1 : 0); break; }
        case OP_S_GTE: { int32_t b = pop(), a = pop(); push(str(a) >= str(b) ? 1 : 0); break; }
        case OP_S_NOTE: { int32_t b = pop(), a = pop(); push(str(a) != str(b) ? 1 : 0); break; }
        case OP_S_EQUALE: { int32_t b = pop(), a = pop(); push(str(a) == str(b) ? 1 : 0); break; }
        case OP_S_LENGTH: {
            int32_t* p = pop_var();
            const std::string& s = str(*p);
            int cnt = 0;
            for (size_t i = 0; i < s.size();) {
                unsigned char c = (unsigned char)s[i];
                i += (c < 0x80) ? 1 : 2;
                cnt++;
            }
            push(cnt);
            break;
        }
        case OP_S_LENGTH2: {
            int32_t slot = pop();
            const std::string& s = str(slot);
            int cnt = 0;
            for (size_t i = 0; i < s.size();) {
                unsigned char c = (unsigned char)s[i];
                i += (c < 0x80) ? 1 : 2;
                cnt++;
            }
            push(cnt);
            destroy_page_slot(slot);
            break;
        }
        case OP_S_LENGTHBYTE: {
            int32_t* p = pop_var();
            push((int32_t)str(*p).size());
            break;
        }
        case OP_S_EMPTY: {
            int32_t s = pop();
            push(str(s).empty() ? 1 : 0);
            break;
        }
        case OP_S_FIND: {
            int32_t b = pop(), a = pop();
            size_t pos = str(a).find(str(b));
            push(pos == std::string::npos ? -1 : (int32_t)pos);
            break;
        }
        case OP_S_GETPART: {
            int32_t len = pop(), index = pop();
            int32_t s = peek(0);
            const std::string& src = str(s);
            std::string out;
            int ci = 0;
            for (size_t i = 0; i < src.size() && ci < index + len;) {
                unsigned char c = (unsigned char)src[i];
                size_t adv = (c < 0x80) ? 1 : 2;
                if (ci >= index) out.append(src, i, adv);
                i += adv;
                ci++;
            }
            pop();
            push(new_string_slot(out));
            break;
        }
        case OP_S_PUSHBACK2: {
            int32_t c = pop(), slot = pop();
            std::string s = str(slot);
            if (c > 0xff) {
                s.push_back((char)(c & 0xff));
                s.push_back((char)((c >> 8) & 0xff));
            } else {
                s.push_back((char)(c & 0xff));
            }
            set_str(slot, s);
            break;
        }
        case OP_S_POPBACK2: {
            int32_t slot = pop();
            std::string s = str(slot);
            if (!s.empty()) {
                unsigned char last = (unsigned char)s.back();
                s.pop_back();
                if (last >= 0x80 && !s.empty()) s.pop_back();
            }
            set_str(slot, s);
            break;
        }
        case OP_S_ERASE2: {
            pop();
            int32_t i = pop(), slot = pop();
            std::string s = str(slot);
            int ci = 0;
            size_t pos = std::string::npos, adv = 1;
            for (size_t k = 0; k < s.size();) {
                unsigned char c = (unsigned char)s[k];
                size_t a = (c < 0x80) ? 1 : 2;
                if (ci == i) { pos = k; adv = a; break; }
                k += a;
                ci++;
            }
            if (pos != std::string::npos) s.erase(pos, adv);
            set_str(slot, s);
            break;
        }
        case OP_S_MOD: {
            if (ain.version >= 11) {
                // AIN v11+: S_MOD <kind> is a streaming sprintf. Stack: [fmt, value];
                // the first remaining conversion spec in fmt is filled from value and
                // the resulting format string is pushed back for the next argument.
                // kind: 2=int, 3=float, 4=string (observed), 48=other.
                int32_t kind = arg(0);
                int32_t val = pop();
                int32_t fmt = pop();
                std::string f = str(fmt);
                std::string repl;
                if (kind == 4) repl = str(val);
                else if (kind == 3) { char b[64]; std::snprintf(b, sizeof(b), "%g", bits_to_float(val)); repl = b; }
                else repl = std::to_string(val);
                std::string out;
                size_t i = 0;
                bool done = false;
                while (i < f.size()) {
                    if (!done && f[i] == '%' && i + 1 < f.size()) {
                        size_t j = i + 1;
                        while (j < f.size() && (f[j] == '-' || f[j] == '+' || f[j] == ' ' || f[j] == '#' || f[j] == '0' || f[j] == '.' || (f[j] >= '0' && f[j] <= '9'))) j++;
                        if (j < f.size()) {
                            char conv = f[j];
                            if (conv == '%') { out.push_back('%'); i = j + 1; continue; }
                            char spec[32];
                            size_t sl = j - i + 1;
                            if (sl >= sizeof(spec)) sl = sizeof(spec) - 1;
                            std::memcpy(spec, f.data() + i, sl);
                            spec[sl] = 0;
                            if (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'x' || conv == 'X') {
                                std::string sp = spec; sp.pop_back();
                                if (sp == "%") sp += "lld";
                                else sp += "lld";
                                char tb[128]; std::snprintf(tb, sizeof(tb), sp.c_str(), (long long)val); out += tb;
                            } else if (conv == 's') {
                                out += repl;
                            } else if (conv == 'f' || conv == 'g' || conv == 'e' || conv == 'G') {
                                char tb[128]; std::snprintf(tb, sizeof(tb), spec, (double)(kind == 3 ? bits_to_float(val) : (float)val)); out += tb;
                            } else {
                                out += repl;
                            }
                            i = j + 1;
                            done = true;
                            continue;
                        }
                    }
                    out.push_back(f[i]);
                    i++;
                }
                push(new_string_slot(out));
                break;
            }
            int32_t type = pop();
            int32_t val = pop();
            int32_t fmt = pop();
            std::string f = str(fmt);
            std::string out;
            for (size_t i = 0; i < f.size(); i++) {
                if (f[i] == '%' && i + 1 < f.size()) {
                    char c = f[++i];
                    if (c == 'd') out += std::to_string(val);
                    else if (c == 's') out += str(val);
                    else if (c == '%') out.push_back('%');
                    else out += c;
                } else out.push_back(f[i]);
            }
            (void)type;
            destroy_page_slot(fmt);
            push(new_string_slot(out));
            break;
        }
        case OP_I_STRING: {
            int32_t v = pop();
            push(new_string_slot(std::to_string(v)));
            break;
        }
        case OP_FTOS: {
            int32_t prec = pop();
            float f = bits_to_float(pop());
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.*f", prec, f);
            push(new_string_slot(buf));
            break;
        }
        case OP_STOI: {
            int32_t slot = pop();
            push(std::atoi(str(slot).c_str()));
            break;
        }
        case OP_FT_ASSIGNS: {
            pop();
            int32_t s = pop();
            int32_t fno = 0;
            auto it = ain.func_index.find(str(s));
            if (it != ain.func_index.end()) fno = it->second;
            int32_t* p = pop_var();
            *p = fno;
            push(s);
            break;
        }
        case OP_C_REF: {
            int32_t idx = pop(), slot = pop();
            const std::string& s = str(slot);
            int ci = 0;
            int32_t code = 0;
            for (size_t i = 0; i < s.size();) {
                unsigned char c = (unsigned char)s[i];
                size_t a = (c < 0x80) ? 1 : 2;
                if (ci == idx) {
                    if (a == 2 && i + 1 < s.size())
                        code = ((int32_t)c << 8) | (uint8_t)s[i + 1];
                    else
                        code = c;
                    break;
                }
                i += a;
                ci++;
            }
            push(code);
            break;
        }
        case OP_C_ASSIGN: {
            int32_t c = pop(), idx = pop(), slot = pop();
            std::string s = str(slot);
            int ci = 0;
            size_t pos = std::string::npos, clen = 1;
            for (size_t i = 0; i < s.size();) {
                unsigned char ch = (unsigned char)s[i];
                size_t a = (ch < 0x80) ? 1 : 2;
                if (ci == idx) { pos = i; clen = a; break; }
                i += a;
                ci++;
            }
            if (pos != std::string::npos) {
                std::string rep;
                if (c > 0xff) {
                    rep.push_back((char)((c >> 8) & 0xff));
                    rep.push_back((char)(c & 0xff));
                } else {
                    rep.push_back((char)(c & 0xff));
                }
                s.replace(pos, clen, rep);
                set_str(slot, s);
            }
            push(c);
            break;
        }
        case OP_SR_REF: {
            int32_t* p = pop_var();
            push(copy_page_slot(*p));
            break;
        }
        case OP_SR_REF2: {
            push(copy_page_slot(pop()));
            break;
        }
        case OP_SR_POP: { int32_t s = pop(); destroy_page_slot(s); break; }
        case OP_SR_ASSIGN: {
            if (ain.version >= 11) {
                // AIN v11+ (System4.2+): stack is [dst_value, src_value]. The dst
                // variable receives a deep copy of src; the *previous* object of
                // dst is returned in a fresh slot so the following `DEL` releases it
                // (observed pattern: `... REF; ... REF; A_REF; SR_ASSIGN; DEL`).
                int32_t src = pop(), dst = pop();
                if (vs(dst)) {
                    int32_t old = alloc_slot(1);
                    heap[old].page = heap[dst].page;
                    heap[old].str = heap[dst].str;
                    if (vs(src) && heap[src].page) {
                        heap[dst].page = copy_page(heap[src].page);
                        heap[dst].str.reset();
                        heap[dst].type = 1;
                    } else if (vs(src) && heap[src].str) {
                        heap[dst].str = std::make_shared<StrObj>(*heap[src].str);
                        heap[dst].page.reset();
                        heap[dst].type = 2;
                    }
                    push(old);
                } else {
                    push(src);
                }
                break;
            }
            if (ain.version > 1) pop();
            int32_t rval = pop(), lval = pop();
            if (rval > 0 && rval < (int32_t)heap.size() && lval > 0 && lval < (int32_t)heap.size() && heap[rval].page) {
                auto copy = copy_page(heap[rval].page);
                heap[lval].page = copy;
            } else if (lval == -1 && last_error.empty()) {
                last_error = "SR_ASSIGN to null struct at " + std::to_string(ip) + " fn=" + cur_func_name();
            }
            push(rval);
            break;
        }
        // arrays
        case OP_A_ALLOC: {
            int32_t rank = pop();
            int32_t varno = peek(rank);
            int32_t pageno = peek(rank + 1);
            Page* holder = page(pageno);
            int32_t array_slot = holder && varno >= 0 && varno < (int32_t)holder->v.size() ? holder->v[varno] : -1;
            int32_t st = -1;
            int32_t at = holder ? variable_type(holder, varno, &st) : T_ARRAY;
            std::vector<int32_t> dims(rank);
            for (int k = 0; k < rank; k++) dims[k] = peek(rank - 1 - k);
            auto p = do_alloc_array(rank, dims.data(), at, st, true);
            if (std::getenv("VG_VM_ALLOCDBG") && st >= 0 && (st == 22 || st == 23 || st == 35 || st == 42)) {
                std::fprintf(stderr, "[alloc] rank=%d at=%d st=%d dims0=%d arr=%d elems=%zu:", rank, at, st, dims[0], array_slot, p ? p->v.size() : 0);
                if (p) for (size_t ei = 0; ei < p->v.size() && ei < 8; ei++) {
                    Page* ep = page(p->v[ei]);
                    std::fprintf(stderr, " e%zu(slot=%d,v0=%d)", ei, p->v[ei], ep && ep->v.size() > 0 ? ep->v[0] : -9);
                }
                std::fprintf(stderr, " insns=%llu\n", (unsigned long long)insn_count);
            }
            if (vs(array_slot)) heap[array_slot].page = p;
            for (int k = 0; k < rank + 2; k++) pop();
            break;
        }
        case OP_A_REALLOC: {
            int32_t rank = pop();
            int32_t varno = peek(rank);
            int32_t pageno = peek(rank + 1);
            Page* holder = page(pageno);
            int32_t array_slot = holder && varno >= 0 && varno < (int32_t)holder->v.size() ? holder->v[varno] : -1;
            int32_t st = -1;
            int32_t at = holder ? variable_type(holder, varno, &st) : T_ARRAY;
            std::vector<int32_t> dims(rank);
            for (int k = 0; k < rank; k++) dims[k] = peek(rank - 1 - k);
            std::shared_ptr<Page> old = vs(array_slot) ? heap[array_slot].page : nullptr;
            auto p = do_realloc_array(old, rank, dims.data(), at, st, true);
            if (vs(array_slot)) heap[array_slot].page = p;
            for (int k = 0; k < rank + 2; k++) pop();
            break;
        }
        case OP_A_FREE: {
            int32_t* p = pop_var();
            if (vs(*p)) heap[*p].page.reset();
            break;
        }
        case OP_A_REF: {
            // Pre-v11: value copy of an array (copy-on-read). AIN v11+ (System4.2
            // generic params): marks the top-of-stack value as a reference/alias
            // argument for the following CALLHLL/CALLMETHOD; our HLL layer passes
            // the slot itself, so the marker is a no-op.
            if (ain.version >= 11) break;
            int32_t slot = pop();
            push(copy_page_slot(slot));
            break;
        }
        case OP_A_NUMOF: {
            int32_t rank = pop();
            int32_t* p = pop_var();
            push(numof(page(*p), rank));
            break;
        }
        case OP_A_COPY: {
            int32_t n = pop(), src_i = pop(), src = pop(), dst_i = pop();
            int32_t* dst_slot = pop_var();
            arr_copy(page(*dst_slot), dst_i, page(src), src_i, n);
            push(n);
            break;
        }
        case OP_A_FILL: {
            int32_t val = pop(), n = pop(), i = pop();
            int32_t* p = pop_var();
            push(arr_fill(page(*p), i, n, val));
            break;
        }
        case OP_A_PUSHBACK: {
            int32_t val = pop(), varno = pop(), pageno = pop();
            Page* holder = page(pageno);
            if (holder && varno >= 0 && varno < (int32_t)holder->v.size()) {
                int32_t st = -1;
                int32_t at = variable_type(holder, varno, &st);
                int32_t aslot = holder->v[varno];
                if (vs(aslot)) {
                    heap[aslot].page = arr_pushback(heap[aslot].page, val, at, st);
                    static const bool pdbg2 = std::getenv("VG_SYS4_PUSHDBG") != nullptr;
                    if (pdbg2) std::fprintf(stderr, "[push %llu] holder=%d var=%d aslot=%d sz=%zu\n", (unsigned long long)insn_count, pageno, varno, aslot, heap[aslot].page ? heap[aslot].page->v.size() : (size_t)0);
                }
            } else {
                static const bool pdbg = std::getenv("VG_SYS4_PUSHDBG") != nullptr;
                if (pdbg) std::fprintf(stderr, "[push-skip %llu] holder=%d var=%d val=%d\n", (unsigned long long)insn_count, pageno, varno, val);
            }
            break;
        }
        case OP_A_POPBACK: {
            int32_t* p = pop_var();
            if (vs(*p)) heap[*p].page = arr_popback(heap[*p].page);
            break;
        }
        case OP_A_EMPTY: {
            int32_t* p = pop_var();
            Page* pg = page(*p);
            push(!pg || pg->v.empty() ? 1 : 0);
            break;
        }
        case OP_A_ERASE: {
            int32_t i = pop();
            int32_t* p = pop_var();
            bool ok = false;
            if (vs(*p)) heap[*p].page = arr_erase(heap[*p].page, i, ok);
            push(ok ? 1 : 0);
            break;
        }
        case OP_A_INSERT: {
            int32_t val = pop(), i = pop(), varno = pop(), pageno = pop();
            Page* holder = page(pageno);
            if (holder && varno >= 0 && varno < (int32_t)holder->v.size()) {
                int32_t st = -1;
                int32_t at = variable_type(holder, varno, &st);
                int32_t aslot = holder->v[varno];
                if (vs(aslot)) heap[aslot].page = arr_insert(heap[aslot].page, i, val, at, st);
            }
            break;
        }
        case OP_A_SORT: {
            int32_t fno = pop();
            int32_t* p = pop_var();
            arr_sort(page(*p), fno);
            break;
        }
        case OP_A_FIND: {
            int32_t fno = pop(), val = pop(), end = pop(), start = pop();
            int32_t* p = pop_var();
            push(arr_find(page(*p), start, end, val, fno));
            break;
        }
        case OP_A_REVERSE: {
            int32_t* p = pop_var();
            arr_reverse(page(*p));
            break;
        }
        // shorthand instructions
        case OP_SH_SR_ASSIGN: {
            int32_t* r = pop_var();
            int32_t lval = pop();
            Page* rp = page(*r);
            if (rp && lval > 0 && lval < (int32_t)heap.size()) {
                heap[lval].page = copy_page(heap[*r].page);
            } else if (lval == -1 && last_error.empty()) {
                last_error = "SH_SR_ASSIGN to null struct at " + std::to_string(ip) + " fn=" + cur_func_name();
            }
            break;
        }
        case OP_SH_MEM_ASSIGN_LOCAL:
            if (!struct_page()) {
                last_error = "null this in SH_MEM_ASSIGN_LOCAL at " + std::to_string(ip) + " fn=" + cur_func_name() + " stack=" + dump_var_info();
                break;
            }
            member_set(arg(0), local_get(arg(1)));
            break;
        case OP_A_NUMOF_GLOB_1: push(numof(page(global_get(arg(0))), 1)); break;
        case OP_A_NUMOF_STRUCT_1: push(numof(page(member_get(arg(0))), 1)); break;
        case OP_SH_MEM_ASSIGN_IMM:
            if (!struct_page()) {
                last_error = "null this in SH_MEM_ASSIGN_IMM at " + std::to_string(ip) + " fn=" + cur_func_name() + " stack=" + dump_var_info();
                break;
            }
            member_set(arg(0), arg(1));
            break;
        case OP_SH_LOCALREFREF: push(local_get(arg(0))); push(local_get(arg(0) + 1)); break;
        case OP_SH_LOCALASSIGN_SUB_IMM: local_set(arg(0), local_get(arg(0)) - arg(1)); break;
        case OP_SH_IF_LOC_LT_IMM:
            if (local_get(arg(0)) < arg(1)) { ip = arg(2); jumped = true; }
            break;
        case OP_SH_IF_LOC_GE_IMM:
            if (local_get(arg(0)) >= arg(1)) { ip = arg(2); jumped = true; }
            break;
        case OP_SH_LOCREF_ASSIGN_MEM: {
            Page* pg = page(local_get(arg(0)));
            int idx = local_get(arg(0) + 1);
            if (pg && idx >= 0 && idx < (int32_t)pg->v.size()) pg->v[idx] = member_get(arg(1));
            break;
        }
        case OP_PAGE_REF: {
            Page* pg = page(pop());
            push(pg && arg(0) >= 0 && arg(0) < (int32_t)pg->v.size() ? pg->v[arg(0)] : 0);
            break;
        }
        case OP_SH_GLOBAL_ASSIGN_LOCAL: global_set(arg(0), local_get(arg(1))); break;
        case OP_SH_STRUCTREF_GT_IMM: push(member_get(arg(0)) > arg(1) ? 1 : 0); break;
        case OP_SH_STRUCT_ASSIGN_LOCALREF_ITOB: member_set(arg(0), local_get(arg(1)) ? 1 : 0); break;
        case OP_SH_LOCAL_ASSIGN_STRUCTREF: local_set(arg(0), member_get(arg(1))); break;
        case OP_SH_IF_STRUCTREF_NE_LOCALREF:
            if (member_get(arg(0)) != local_get(arg(1))) { ip = arg(2); jumped = true; }
            break;
        case OP_SH_IF_STRUCTREF_GT_IMM:
            if (member_get(arg(0)) > arg(1)) { ip = arg(2); jumped = true; }
            break;
        case OP_SH_STRUCTREF_CALLMETHOD_NO_PARAM: {
            int32_t memb = member_get(arg(0));
            function_call(arg(1), ip + owidth());
            if (!call_stack.empty()) call_stack.back().struct_page = memb;
            jumped = true;
            break;
        }
        case OP_SH_STRUCTREF2: {
            Page* pg = page(member_get(arg(0)));
            push(pg && arg(1) >= 0 && arg(1) < (int32_t)pg->v.size() ? pg->v[arg(1)] : 0);
            break;
        }
        case OP_SH_REF_STRUCTREF2: {
            Page* pg = page(pop());
            int32_t memb = pg && arg(0) < (int32_t)pg->v.size() ? pg->v[arg(0)] : 0;
            Page* mp = page(memb);
            push(mp && arg(1) < (int32_t)mp->v.size() ? mp->v[arg(1)] : 0);
            break;
        }
        case OP_SH_STRUCTREF3: {
            Page* p0 = page(member_get(arg(0)));
            int32_t m1 = p0 && arg(1) < (int32_t)p0->v.size() ? p0->v[arg(1)] : 0;
            Page* p1 = page(m1);
            push(p1 && arg(2) < (int32_t)p1->v.size() ? p1->v[arg(2)] : 0);
            break;
        }
        case OP_SH_STRUCTREF2_CALLMETHOD_NO_PARAM: {
            Page* p0 = page(member_get(arg(0)));
            int32_t m2 = p0 && arg(1) < (int32_t)p0->v.size() ? p0->v[arg(1)] : 0;
            function_call(arg(2), ip + owidth());
            if (!call_stack.empty()) call_stack.back().struct_page = m2;
            jumped = true;
            break;
        }
        case OP_SH_IF_STRUCTREF_Z:
            if (!member_get(arg(0))) { ip = arg(1); jumped = true; }
            break;
        case OP_SH_IF_STRUCT_A_NOT_EMPTY: {
            Page* pg = page(member_get(arg(0)));
            if (pg && !pg->v.empty()) { ip = arg(1); jumped = true; }
            break;
        }
        case OP_SH_IF_LOC_GT_IMM:
            if (local_get(arg(0)) > arg(1)) { ip = arg(2); jumped = true; }
            break;
        case OP_SH_IF_STRUCTREF_NE_IMM:
            if (member_get(arg(0)) != arg(1)) { ip = arg(2); jumped = true; }
            break;
        case OP_THISCALLMETHOD_NOPARAM: {
            int32_t this_page = struct_slot();
            function_call(arg(0), ip + owidth());
            if (!call_stack.empty()) call_stack.back().struct_page = this_page;
            jumped = true;
            break;
        }
        case OP_SH_IF_LOC_NE_IMM:
            if (local_get(arg(0)) != arg(1)) { ip = arg(2); jumped = true; }
            break;
        case OP_SH_IF_STRUCTREF_EQ_IMM:
            if (member_get(arg(0)) == arg(1)) { ip = arg(2); jumped = true; }
            break;
        case OP_SH_GLOBAL_ASSIGN_IMM: global_set(arg(0), arg(1)); break;
        case OP_SH_LOCALSTRUCT_ASSIGN_IMM: {
            Page* pg = page(local_get(arg(0)));
            if (pg && arg(1) >= 0 && arg(1) < (int32_t)pg->v.size()) pg->v[arg(1)] = arg(2);
            break;
        }
        case OP_SH_STRUCT_A_PUSHBACK_LOCAL_STRUCT: {
            Page* holder = struct_page();
            if (holder && arg(0) < (int32_t)holder->v.size() && local_page() && arg(1) < (int32_t)local_page()->v.size()) {
                int32_t st = -1;
                int32_t at = variable_type(holder, arg(0), &st);
                int32_t aslot = holder->v[arg(0)];
                if (vs(aslot)) heap[aslot].page = arr_pushback(heap[aslot].page, local_get(arg(1)), at, st);
            }
            break;
        }
        case OP_SH_GLOBAL_A_PUSHBACK_LOCAL_STRUCT: {
            Page* holder = page(0);
            if (holder && arg(0) < (int32_t)holder->v.size()) {
                int32_t st = -1;
                int32_t at = variable_type(holder, arg(0), &st);
                int32_t aslot = holder->v[arg(0)];
                if (vs(aslot)) heap[aslot].page = arr_pushback(heap[aslot].page, local_get(arg(1)), at, st);
            }
            break;
        }
        case OP_SH_LOCAL_A_PUSHBACK_LOCAL_STRUCT: {
            Page* holder = local_page();
            if (holder && arg(0) < (int32_t)holder->v.size()) {
                int32_t st = -1;
                int32_t at = variable_type(holder, arg(0), &st);
                int32_t aslot = holder->v[arg(0)];
                if (vs(aslot)) heap[aslot].page = arr_pushback(heap[aslot].page, local_get(arg(1)), at, st);
            }
            break;
        }
        case OP_SH_IF_SREF_NE_STR0: {
            int32_t* p = pop_var();
            std::string a = str(*p);
            std::string b = arg(0) >= 0 && arg(0) < (int32_t)ain.strings.size() ? ain.strings[arg(0)] : std::string();
            if (a != b) { ip = arg(1); jumped = true; }
            break;
        }
        case OP_SH_S_ASSIGN_REF: {
            int32_t* r = pop_var();
            int32_t lval = pop();
            set_str(lval, str(*r));
            break;
        }
        case OP_SH_A_FIND_SREF: {
            int32_t* v = pop_var();
            int32_t end = pop(), start = pop();
            int32_t* arr = pop_var();
            push(arr_find(page(*arr), start, end, *v, 0));
            break;
        }
        case OP_SH_SREF_EMPTY: {
            int32_t* p = pop_var();
            push(str(*p).empty() ? 1 : 0);
            break;
        }
        case OP_SH_STRUCTSREF_EQ_LOCALSREF: {
            std::string a = str(member_get(arg(0)));
            std::string b = str(local_get(arg(1)));
            push(a == b ? 1 : 0);
            break;
        }
        case OP_SH_LOCALSREF_EQ_STR0: {
            std::string a = str(local_get(arg(0)));
            std::string b = arg(1) >= 0 && arg(1) < (int32_t)ain.strings.size() ? ain.strings[arg(1)] : std::string();
            push(a == b ? 1 : 0);
            break;
        }
        case OP_SH_STRUCTSREF_NE_LOCALSREF: {
            std::string a = str(member_get(arg(0)));
            std::string b = str(local_get(arg(1)));
            push(a != b ? 1 : 0);
            break;
        }
        case OP_SH_LOCALSREF_NE_STR0: {
            std::string a = str(local_get(arg(0)));
            std::string b = arg(1) >= 0 && arg(1) < (int32_t)ain.strings.size() ? ain.strings[arg(1)] : std::string();
            push(a != b ? 1 : 0);
            break;
        }
        case OP_SH_STRUCT_SR_REF: {
            push(copy_page_slot(member_get(arg(0))));
            break;
        }
        case OP_SH_STRUCT_S_REF: {
            push(new_string_slot(str(member_get(arg(0)))));
            break;
        }
        case OP_S_REF2: {
            Page* pg = page(pop());
            push(new_string_slot(pg && arg(0) < (int32_t)pg->v.size() ? str(pg->v[arg(0)]) : std::string()));
            break;
        }
        case OP_SH_REF_LOCAL_ASSIGN_STRUCTREF2: {
            Page* memb = page(member_get(arg(0)));
            int32_t pageSlot = local_get(arg(1));
            int32_t var = local_get(arg(1) + 1);
            Page* dst = page(pageSlot);
            if (dst && memb && var >= 0 && var < (int32_t)dst->v.size() && arg(2) < (int32_t)memb->v.size())
                dst->v[var] = memb->v[arg(2)];
            break;
        }
        case OP_SH_GLOBAL_S_REF: push(new_string_slot(str(global_get(arg(0))))); break;
        case OP_SH_LOCAL_S_REF: push(new_string_slot(str(local_get(arg(0))))); break;
        case OP_SH_LOCALREF_SASSIGN_LOCALSREF: {
            int32_t lval = local_get(arg(0));
            int32_t rval = local_get(arg(1));
            set_str(lval, str(rval));
            break;
        }
        case OP_SH_LOCAL_APUSHBACK_LOCALSREF: {
            Page* holder = local_page();
            if (holder && arg(0) < (int32_t)holder->v.size()) {
                int32_t aslot = holder->v[arg(0)];
                if (vs(aslot)) heap[aslot].page = arr_pushback(heap[aslot].page, local_get(arg(1)), T_ARRAY_STRING, -1);
            }
            break;
        }
        case OP_SH_S_ASSIGN_CALLSYS19: {
            // system.GetFuncStackName(index) shorthand: stack [string_lvalue, index]
            int32_t idx = pop();
            int32_t lval = pop();
            int fno = -1;
            size_t cs = call_stack.size();
            if (idx >= 0 && (size_t)idx < cs) fno = call_stack[cs - 1 - (size_t)idx].fno;
            std::string name = (fno >= 0 && fno < (int32_t)ain.funcs.size()) ? ain.funcs[(size_t)fno].name : std::string();
            set_str(lval, name);
            break;
        }
        case OP_SH_S_ASSIGN_STR0: {
            int32_t lval = pop();
            set_str(lval, arg(0) >= 0 && arg(0) < (int32_t)ain.strings.size() ? ain.strings[arg(0)] : std::string());
            break;
        }
        case OP_SH_SASSIGN_LOCALSREF: {
            int32_t lval = pop();
            set_str(lval, str(local_get(arg(0))));
            break;
        }
        case OP_SH_STRUCTREF_SASSIGN_LOCALSREF: {
            set_str(member_get(arg(0)), str(local_get(arg(1))));
            break;
        }
        case OP_SH_LOCALSREF_EMPTY: {
            push(str(local_get(arg(0))).empty() ? 1 : 0);
            break;
        }
        case OP_SH_GLOBAL_APUSHBACK_LOCALSREF: {
            Page* holder = page(0);
            if (holder && arg(0) < (int32_t)holder->v.size()) {
                int32_t aslot = holder->v[arg(0)];
                if (vs(aslot)) heap[aslot].page = arr_pushback(heap[aslot].page, local_get(arg(1)), T_ARRAY_STRING, -1);
            }
            break;
        }
        case OP_SH_STRUCT_APUSHBACK_LOCALSREF: {
            Page* holder = struct_page();
            if (holder && arg(0) < (int32_t)holder->v.size()) {
                int32_t aslot = holder->v[arg(0)];
                if (vs(aslot)) heap[aslot].page = arr_pushback(heap[aslot].page, local_get(arg(1)), T_ARRAY_STRING, -1);
            }
            break;
        }
        case OP_SH_STRUCTSREF_EMPTY: push(str(member_get(arg(0))).empty() ? 1 : 0); break;
        case OP_SH_GLOBALSREF_EMPTY: push(str(global_get(arg(0))).empty() ? 1 : 0); break;
        case OP_SH_SASSIGN_STRUCTSREF: { int32_t lval = pop(); set_str(lval, str(member_get(arg(0)))); break; }
        case OP_SH_SASSIGN_GLOBALSREF: { int32_t lval = pop(); set_str(lval, str(global_get(arg(0)))); break; }
        case OP_SH_STRUCTSREF_NE_STR0: {
            std::string a = str(member_get(arg(0)));
            std::string b = arg(1) >= 0 && arg(1) < (int32_t)ain.strings.size() ? ain.strings[arg(1)] : std::string();
            push(a != b ? 1 : 0);
            break;
        }
        case OP_SH_GLOBALSREF_NE_STR0: {
            std::string a = str(global_get(arg(0)));
            std::string b = arg(1) >= 0 && arg(1) < (int32_t)ain.strings.size() ? ain.strings[arg(1)] : std::string();
            push(a != b ? 1 : 0);
            break;
        }
        case OP_SH_LOC_LT_IMM_OR_LOC_GE_IMM: {
            int32_t v = local_get(arg(0));
            push((v < arg(1) || v >= arg(2)) ? 1 : 0);
            break;
        }
        case OP_A_SORT_MEM: {
            int32_t mno = pop();
            int32_t* p = pop_var();
            arr_sort_mem(page(*p), mno);
            break;
        }
        // delegates
        case OP_DG_SET: {
            int32_t fun = pop(), obj = pop(), slot = pop();
            heap[slot].page = std::make_shared<Page>();
            heap[slot].page->kind = 4;
            heap[slot].page->v = {obj, fun, 0};
            break;
        }
        case OP_DG_ADD: {
            int32_t fun = pop(), obj = pop(), slot = pop();
            Page* pg = page(slot);
            if (!pg) { pg = new Page(); pg->kind = 4; heap[slot].page.reset(pg); }
            pg->v.push_back(obj);
            pg->v.push_back(fun);
            pg->v.push_back(0);
            break;
        }
        case OP_DG_CALL: {
            int32_t dg_no = arg(0);
            if (ain.version >= 11) {
                // AIN v11+ delegate invocation: compiled shape
                //   <delegate value> <arg0..argN-1> DG_CALLBEGIN n
                //   DG_CALL n, L_after ; JUMP (DG_CALL pc) ; L_after:
                // The delegate value is pushed first (bottom-most). Locate it by
                // scanning down from the top for the first delegate-like heap slot
                // (kind-4 delegate page, or an empty slot = null delegate), remove
                // it, then call entry 0 with the remaining args popped by
                // function_call. An empty delegate is a no-op that continues at
                // L_after; a handler returns directly to L_after.
                int idx = -1;
                for (int k = 0; k < 24 && k < (int)stack.size(); k++) {
                    int32_t v = stack[stack.size() - 1 - k];
                    if (!vs(v)) continue;
                    HeapSlot& hsl = heap[v];
                    if (hsl.type == 1 && hsl.page && hsl.page->kind == 4) { idx = (int)stack.size() - 1 - k; break; }
                    if (hsl.type == 1 && !hsl.page) { idx = (int)stack.size() - 1 - k; break; }
                }
                int32_t retaddr = arg(1);
                if (idx < 0) { ip = retaddr; jumped = true; break; }
                int32_t dg_slot = stack[(size_t)idx];
                Page* dg = page(dg_slot);
                int obj = -1, fun = -1;
                if (dg && dg->kind == 4 && dg->v.size() >= 2) { obj = dg->v[0]; fun = dg->v[1]; }
                stack.erase(stack.begin() + idx);
                if (fun >= 0 && fun < (int32_t)ain.funcs.size()) {
                    int slot = function_call(fun, retaddr);
                    if (!call_stack.empty()) {
                        call_stack.back().struct_page = obj;
                        Page* lp = page(slot);
                        if (lp) lp->struct_ptr = obj;
                    }
                    jumped = true;
                } else {
                    ip = retaddr;
                    jumped = true;
                }
                break;
            }
            // AIN v6 delegate call. After DG_CALLBEGIN the stack is
            //   [arg0..argN-1, dg_page, dg_index, (return_value)]
            // Each successful handler call increments dg_index and returns to the
            // instruction after DG_CALL (which jumps back to DG_CALL). When the
            // handler list is exhausted the stack is cleaned and control goes to
            // argument 1 (the finish address).
            int finish = arg(1);
            int nargs = 0;
            bool retvals = false;
            if (dg_no >= 0 && dg_no < (int32_t)ain.delegates.size()) {
                nargs = std::max(0, ain.delegates[(size_t)dg_no].nr_args);
                retvals = ain.delegates[(size_t)dg_no].ret.data != T_VOID && ain.delegates[(size_t)dg_no].ret.data != 0;
            }
            int32_t retv = retvals ? pop() : 0;
            int dg_index = peek(0);
            int dg_page_slot = peek(1);
            Page* dg = page(dg_page_slot);
            int obj = -1, fun = -1;
            if (dg && dg->kind == 4 && dg_index >= 0 && (size_t)(dg_index * 3 + 1) < dg->v.size()) {
                obj = dg->v[(size_t)dg_index * 3];
                fun = dg->v[(size_t)dg_index * 3 + 1];
            }
            if (fun >= 1 && fun < (int32_t)ain.funcs.size()) {
                // increment index slot (below the optional dummy return)
                if (retvals) set_top(1, dg_index + 1); else set_top(0, dg_index + 1);
                int64_t retaddr = ip + 2 + 4 * (int64_t)op_nargs(OP_DG_CALL);
                // save args (top nargs values under dg_page/dg_index)
                std::vector<int32_t> saved;
                for (int k = nargs - 1; k >= 0; k--) {
                    int32_t idx = (int)stack.size() - 1 - (retvals ? 1 : 0) - 2 - k;
                    saved.push_back(idx >= 0 && idx < (int)stack.size() ? stack[(size_t)idx] : 0);
                }
                std::reverse(saved.begin(), saved.end());
                // pop return slot, dg_index, dg_page so the args are on top
                if (retvals) pop();
                pop();  // dg_index
                pop();  // dg_page
                int32_t slot = function_call(fun, retaddr);
                if (slot >= 0) {
                    // function_call consumed the nargs args; put the saved args,
                    // dg_page, incremented dg_index and return slot back
                    for (int32_t a : saved) push(a);
                    push(dg_page_slot);
                    push(dg_index + 1);
                    if (retvals) push(retv);
                    if (!call_stack.empty()) {
                        call_stack.back().struct_page = obj;
                        Page* lp = page(slot);
                        if (lp) lp->struct_ptr = obj;
                    }
                    jumped = true;
                } else {
                    for (int32_t a : saved) push(a);
                    push(dg_page_slot);
                    push(dg_index + 1);
                    if (retvals) push(retv);
                    ip = finish;
                    jumped = true;
                }
                break;
            }
            // exhausted: stack is [args..., dg_page, dg_index] (retv already popped)
            pop();  // dg_index
            pop();  // dg_page
            for (int k = 0; k < nargs; k++) pop();
            if (retvals) push(retv);
            ip = finish;
            jumped = true;
            break;
        }
        case OP_DG_NUMOF: {
            Page* pg = page(pop());
            push(pg && pg->kind == 4 ? (int32_t)(pg->v.size() / 3) : 0);
            break;
        }
        case OP_DG_EXIST: {
            int32_t fun = pop(), obj = pop(), slot = pop();
            Page* pg = page(slot);
            bool found = false;
            if (pg && pg->kind == 4)
                for (size_t i = 0; i + 2 < pg->v.size(); i += 3)
                    if (pg->v[i] == obj && pg->v[i + 1] == fun) { found = true; break; }
            push(found ? 1 : 0);
            break;
        }
        case OP_DG_ERASE: {
            int32_t fun = pop(), obj = pop(), slot = pop();
            Page* pg = page(slot);
            if (pg && pg->kind == 4)
                for (size_t i = 0; i + 2 < pg->v.size(); i += 3)
                    if (pg->v[i] == obj && pg->v[i + 1] == fun) { pg->v.erase(pg->v.begin() + i, pg->v.begin() + i + 3); break; }
            break;
        }
        case OP_DG_CLEAR: {
            int32_t slot = pop();
            if (slot > 0) {
                if (ain.version >= 11) { heap[slot].page = std::make_shared<Page>(); heap[slot].page->kind = 4; }
                else heap[slot].page = std::make_shared<Page>();
            }
            break;
        }
        case OP_DG_COPY: push(copy_page_slot(pop())); break;
        case OP_DG_ASSIGN: {
            int32_t set_i = pop(), dst_i = pop();
            if (ain.version >= 11) {
                // v11+: dst <- deep copy of src; the previous dst value is moved to
                // a fresh slot and returned so the following DEL releases it.
                int32_t old = alloc_slot(1);
                if (vs(dst_i)) {
                    heap[old].page = heap[dst_i].page;
                    heap[old].str = heap[dst_i].str;
                    heap[old].type = heap[dst_i].type ? heap[dst_i].type : 1;
                    heap[dst_i].page = (vs(set_i) && heap[set_i].page) ? copy_page(heap[set_i].page) : nullptr;
                    heap[dst_i].str.reset();
                    heap[dst_i].type = 1;
                }
                push(old);
                break;
            }
            if (set_i >= 0 && set_i < (int32_t)heap.size()) heap[dst_i].page = copy_page(heap[set_i].page);
            push(set_i);
            break;
        }
        case OP_DG_PLUSA:
        case OP_DG_MINUSA: {
            int32_t add_i = pop(), dst_i = pop();
            if (ain.version >= 11) {
                // v11+: multicast delegate list update (dst = dst +/- add). Value
                // semantics: a fresh page is built, the old dst object is returned
                // in a fresh slot for the following DEL.
                Page* a = page(add_i);
                std::shared_ptr<Page> oldpg = vs(dst_i) ? heap[dst_i].page : nullptr;
                auto np = std::make_shared<Page>();
                np->kind = 4;
                if (oldpg) np->v = oldpg->v;
                if (a) {
                    if (opcode == OP_DG_PLUSA) {
                        for (size_t i2 = 0; i2 + 2 < a->v.size(); i2 += 3) np->v.insert(np->v.end(), {a->v[i2], a->v[i2 + 1], 0});
                    } else {
                        for (size_t i2 = 0; i2 + 2 < np->v.size();) {
                            bool rem = false;
                            for (size_t j2 = 0; j2 + 2 < a->v.size(); j2 += 3)
                                if (np->v[i2] == a->v[j2] && np->v[i2 + 1] == a->v[j2 + 1]) { rem = true; break; }
                            if (rem) np->v.erase(np->v.begin() + (long)i2, np->v.begin() + (long)i2 + 3);
                            else i2 += 3;
                        }
                    }
                }
                int32_t oldslot = alloc_slot(1);
                heap[oldslot].page = oldpg;
                if (vs(dst_i)) { heap[dst_i].page = np; heap[dst_i].type = 1; }
                push(oldslot);
                break;
            }
            Page* a = page(add_i);
            Page* d = page(dst_i);
            if (a && d) {
                if (opcode == OP_DG_PLUSA) {
                    for (size_t i = 0; i + 2 < a->v.size(); i += 3) d->v.insert(d->v.end(), {a->v[i], a->v[i + 1], 0});
                } else {
                    for (size_t i = 0; i + 2 < d->v.size();) {
                        bool rem = false;
                        for (size_t j = 0; j + 2 < a->v.size(); j += 3)
                            if (d->v[i] == a->v[j] && d->v[i + 1] == a->v[j + 1]) { rem = true; break; }
                        if (rem) d->v.erase(d->v.begin() + i, d->v.begin() + i + 3);
                        else i += 3;
                    }
                }
            }
            push(dst_i);
            break;
        }
        case OP_DG_POP: { int32_t s = pop(); destroy_page_slot(s); break; }
        case OP_DG_NEW_FROM_METHOD: {
            int32_t fun = pop(), obj = pop();
            push(delegate_new(obj, fun));
            break;
        }
        case OP_DG_CALLBEGIN: {
            int32_t dg_no = arg(0);
            if (ain.version < 11) {
                // v6: stack [dg_page, arg0..argN-1] -> [arg0..argN-1, dg_page, 0, (ret)]
                int nargs = 0;
                bool retvals = false;
                if (dg_no >= 0 && dg_no < (int32_t)ain.delegates.size()) {
                    nargs = std::max(0, ain.delegates[(size_t)dg_no].nr_args);
                    retvals = ain.delegates[(size_t)dg_no].ret.data != T_VOID && ain.delegates[(size_t)dg_no].ret.data != 0;
                }
                if ((int)stack.size() >= nargs + 1) {
                    size_t pos = stack.size() - (size_t)nargs - 1;
                    int32_t dg_page_slot = stack[pos];
                    stack.erase(stack.begin() + (long)pos);
                    stack.push_back(dg_page_slot);
                    stack.push_back(0);
                    if (retvals) stack.push_back(0);
                }
            }
            break;
        }
        case OP_DG_NEW: {
            if (ain.version >= 11) {
                auto dg = std::make_shared<Page>();
                dg->kind = 4;
                push(new_page_slot(dg));
                break;
            }
            push(new_page_slot(std::make_shared<Page>()));
            break;
        }
        case OP_DG_STR_TO_METHOD: {
            if (ain.version >= 11) {
                // v11+: stack [delegate, object, method_name]; resolves the method
                // name and leaves [delegate, object, function_index] (the Func:95
                // pair expected by Delegate.Set/Add).
                int32_t s = pop();
                auto it2 = ain.func_index.find(str(s));
                push(it2 != ain.func_index.end() ? it2->second : 0);
                break;
            }
            int32_t dg_no = pop(), s = pop();
            auto it = ain.func_index.find(str(s));
            push(it != ain.func_index.end() ? it->second : 0);
            (void)dg_no;
            break;
        }
        case OP_FUNC: break;
        case OP_ENDFUNC:
        case OP_EOF_:
            break;
        case OP_CHECKUDO: {
            // "check undefined object": ainc emits `PUSH <page>; PUSH k; REF; CHECKUDO`
            // before initialising a reference-typed variable (type 21 `ref struct`):
            // it inspects the current value of the temporary and discards it. It MUST
            // consume that value — the destination var-pair (global page + global no)
            // sits right below it on the stack for the trailing
            // `NEW; ASSIGN; DUP; SP_INC; ASSIGN` which writes the new object back:
            //   PUSHGLOBALPAGE; PUSH gno; DUP2; REF; DEL;        // delete old g[gno]
            //   PUSHLOCALPAGE; PUSH k; REF; CHECKUDO;            // check tmp (pop)
            //   PUSHLOCALPAGE; PUSH k; PUSH st; NEW; ASSIGN;     // tmp = new st
            //   DUP; SP_INC; ASSIGN; POP;                        // g[gno] = tmp
            // Leaving the value on the stack made the trailing ASSIGN resolve its
            // destination from (page=gno, var=tmp_value), so the new object was never
            // stored into the type-21 global (Rance03 g_partsMotionManager stayed -1).
            // Reference behaviour (xsystem4 vm.c: `case CHECKUDO: case DELETE:`) also
            // releases the popped slot when it is not -1. Our heap has no real refcounts
            // (sys4_slot_shared is a heuristic), and destroying here killed objects still
            // in use by Rance01 (CASTimerManager handle error / 0% at 300f), so only the
            // stack effect is modelled: pop the checked value, keep the object alive.
            pop();
            break;
        }
        case OP_SR_REFREF: {
            int32_t* p = pop_var();
            push(p[0]);
            push(p[1]);
            break;
        }
        case OP_S_LENGTHBYTE2: {
            int32_t slot = pop();
            push((int32_t)str(slot).size());
            destroy_page_slot(slot);
            break;
        }
        // ---- AIN v11+ extension opcodes (System4.2) ----
        case OP_X_GETENV: {
            // Lambda closure access: `PUSHLOCALPAGE; X_GETENV` yields the local page
            // of the lexically enclosing frame (the caller frame on the call stack).
            pop();
            int32_t env = -1;
            if (call_stack.size() >= 2) env = call_stack[call_stack.size() - 2].page_slot;
            push(env);
            break;
        }
        case OP_X_ICAST: {
            // Interface cast (AIN v11+): pops the object page slot; pushes
            // (object, vtable_offset_of_target_interface, same offset) — the top
            // copy is consumed by the following `PUSH -1; EQUALE; IFNZ <fail>`
            // test, while the pair (object, offset) remains for the success path
            // (or (-1,-1) style defaults on failure). Verified against the
            // compiled pattern in parts::detail::CConstructionParts@Core::get.
            int32_t c = pop();
            int32_t off = -1;
            Page* p = page(c);
            if (p && p->kind == 2 && p->index >= 0 && p->index < (int32_t)ain.structs.size()) {
                for (const auto& pr : ain.structs[(size_t)p->index].ifaces)
                    if (pr.first == arg(0)) { off = pr.second; break; }
            }
            push(c);
            push(off);
            push(off);
            break;
        }
        case OP_X_SET: {
            // Strong assignment between two heap-backed variables (delegate/array
            // values): move src's object into dst's slot; returns the old object
            // slot so the caller can DEL/POP it.
            int32_t src = pop(), dst = pop();
            int32_t old = -1;
            if (vs(dst) && vs(src)) {
                uint8_t ty = heap[dst].type ? heap[dst].type : 1;
                old = alloc_slot(ty);
                heap[old].page = heap[dst].page;
                heap[old].str = heap[dst].str;
                heap[dst].page = heap[src].page;
                heap[dst].str = heap[src].str;
                if (heap[src].type) heap[dst].type = heap[src].type;
                heap[src].page.reset();
                heap[src].str.reset();
            } else if (vs(dst)) {
                old = dst;
            }
            push(old);
            break;
        }
        default:
            // Unknown opcode: stop with a descriptive error rather than crashing.
            halted = true;
            last_error = "illegal opcode 0x" + std::to_string(opcode) + " at " + std::to_string(ip) + " in " +
                         cur_func_name();
            break;
    }
    if (!jumped && !halted) adv();
    {
        static int watch_slot = -2, watch_last = -1;
        if (watch_slot == -2) {
            const char* w = std::getenv("VG_VM_WATCH");
            watch_slot = w ? std::atoi(w) : -1;
        }
        if (watch_slot >= 0 && watch_slot < (int32_t)heap.size()) {
            int sz = heap[watch_slot].page ? (int)heap[watch_slot].page->v.size() : -99;
            if (sz != watch_last) {
                std::fprintf(stderr, "[watch] slot=%d size %d->%d at pc=%lld op=%04x fn=%s depth=%zu\n", watch_slot, watch_last, sz,
                             (long long)dbg_pc, opcode, cur_func_name().c_str(), call_stack.size());
                watch_last = sz;
            }
        }
    }
    if (dbg_on) {
        int n = op_nargs(opcode);
        std::fprintf(stderr, "[vm] pc=%lld op=%04x", (long long)dbg_pc, opcode);
        for (int k = 0; k < n; k++) std::fprintf(stderr, " %d", arg_at(ain.code, dbg_pc, k));
        std::fprintf(stderr, " | stack(%zu)=", stack.size());
        for (size_t k = stack.size() > 0 ? stack.size() - 1 : 0, c = 0; k < stack.size() && c < 6; k--, c++) {
            int32_t sv = stack[k];
            char tc = '-';
            if (sv > 0 && sv < (int32_t)heap.size()) tc = heap[sv].type == 1 ? 'P' : heap[sv].type == 2 ? 'S' : '-';
            std::fprintf(stderr, " %d%c", sv, tc);
        }
        std::fprintf(stderr, " | this=%d local=%d newip=%lld fn=%s\n", struct_slot(), local_slot(), (long long)ip, cur_func_name().c_str());
    }
}

// ---------------------------------------------------------------- system calls
void Vm::system_call(int32_t code) {
    switch (code) {
        case 0x00: {  // system.Exit
            int32_t n = pop();
            exit_code = n;
            halted = true;
            exited_clean = true;
            break;
        }
        case 0x01:
        case 0x02: {  // GlobalSave / GlobalLoad
            if (stack.size() >= 2) {
                pop();
                pop();
            }
            push(0);
            break;
        }
        case 0x03:
        case 0x04:
            push(1);
            break;
        case 0x05:  // Reset
            halted = true;
            last_error = "system.Reset requested";
            break;
        case 0x06:  // Output
            if (!stack.empty()) {
                if (trace_hll) log_hll("Output: " + sys4_to_utf8(str(peek(0)), encoding));
            }
            break;
        case 0x07:  // MsgBox
            if (!stack.empty()) last_error = std::string("MsgBox: ") + sys4_to_utf8(str(peek(0)), encoding);
            break;
        case 0x08: {  // ResumeSave
            if (stack.size() >= 5) {
                int32_t* ok = pop_var();
                if (ok) *ok = 0;
                pop();
                pop();
            }
            push(1);
            break;
        }
        case 0x09: {  // ResumeLoad
            pop();
            pop();
            push(0);
            break;
        }
        case 0x0A: {  // ExistsFile
            int32_t s = pop();
            std::string name = sys4_to_utf8(str(s), encoding);
            bool exists = ars.file_exists(name);
            if (!exists && path_exists_utf8(root_dir + "/" + name)) exists = true;
            push(exists ? 1 : 0);
            break;
        }
        case 0x0B: pop(); break;  // OpenWeb
        case 0x0C: push(new_string_slot(std::string())); break;
        case 0x0D: {  // GetTime
            int64_t ms = (int64_t)std::time(nullptr) * 1000;
            push((int32_t)(ms & 0x7fffffff));
            break;
        }
        case 0x0E: push(new_string_slot(sys4_from_utf8(game_name, encoding))); break;
        case 0x0F:  // Error
            if (!stack.empty()) last_error = std::string("system.Error: ") + sys4_to_utf8(str(peek(0)), encoding);
            if (std::getenv("VG_SYS4_DBG")) {
                std::fprintf(stderr, "[system.Error] msg=%s stack=%s\n", stack.empty() ? "" : sys4_to_utf8(str(peek(0)), encoding).c_str(), dump_var_info().c_str());
            }
            break;
        case 0x10: pop(); push(0); break;  // ExistsSaveFile
        case 0x11: push(0); break;         // IsDebugMode
        case 0x12: pop(); push(1); break;  // MsgBoxOkCancel
        case 0x13: {                        // GetFuncStackName
            pop();
            push(new_string_slot(sys4_from_utf8(cur_func_name(), encoding)));
            break;
        }
        case 0x14: break;  // Peek
        case 0x15: {       // Sleep
            int32_t ms = pop();
            wait_ms(ms);
            break;
        }
        case 0x16: {  // ResumeWriteComment
            if (stack.size() >= 3) {
                int32_t* ok = pop_var();
                if (ok) *ok = 0;
                pop();
                pop();
            }
            push(0);
            break;
        }
        case 0x17: {  // ResumeReadComment
            if (stack.size() >= 4) {
                int32_t* ok = pop_var();
                if (ok) *ok = 0;
                pop();
                pop();
                pop();
            }
            push(0);
            break;
        }
        case 0x18:
        case 0x19: {
            for (int i = 0; i < 4 && !stack.empty(); i++) pop();
            push(0);
            break;
        }
        case 0x1A: {  // DeleteSaveFile
            pop();
            push(1);
            break;
        }
        case 0x1B: {  // ExistFunc
            int32_t s = pop();
            push(ain.func_index.count(str(s)) ? 1 : 0);
            break;
        }
        case 0x1C: {  // CopySaveFile
            pop();
            pop();
            push(1);
            break;
        }
        default:
            last_error = "unimplemented syscall " + std::to_string(code);
            break;
    }
}

// ---------------------------------------------------------------- startup
bool Vm::init(std::string* err) {
    heap.clear();
    stack.clear();
    call_stack.clear();
    ip = 0;
    halted = false;
    // MainEXFile: load the game's .ex data table (if any) before any AIN code
    // (global constructors) runs. Pick the first .ex in the game directory.
    exfile.reset();
    {
        std::vector<DirEntry> es;
        if (list_dir_utf8(root_dir, es)) {
            std::vector<std::string> exs;
            for (const auto& e : es) {
                if (e.is_dir) continue;
                std::string low = e.name;
                for (char& c : low) c = (char)std::tolower((unsigned char)c);
                if (low.size() > 3 && low.compare(low.size() - 3, 3, ".ex") == 0 &&
                    low.find("back") == std::string::npos && low.find(".bak") == std::string::npos)
                    exs.push_back(e.name);
            }
            std::sort(exs.begin(), exs.end());
            for (const auto& nm : exs) {
                exfile = sys4_ex_load_file(root_dir + "/" + nm);
                if (exfile) break;
            }
        }
    }
    // global page at slot 0
    heap.emplace_back();
    heap[0].type = 1;
    auto gp = std::make_shared<Page>();
    gp->kind = 0;
    gp->v.resize(ain.globals.size());
    for (size_t i = 0; i < ain.globals.size(); i++) {
        if (ain.globals[i].type.data == T_STRUCT) {
            gp->v[i] = alloc_struct(ain.globals[i].type.struc);
        } else {
            gp->v[i] = var_init_typed(ain.globals[i].type);
        }
    }
    heap[0].page = gp;
    for (const InitVal& iv : ain.gset) {
        if (iv.gi < 0 || iv.gi >= (int32_t)gp->v.size()) continue;
        int32_t t = ain.globals[iv.gi].type.data;
        if (t == T_STRING) {
            gp->v[iv.gi] = new_string_slot(encoding == "utf-8" ? iv.sv : iv.sv);
        } else {
            gp->v[iv.gi] = iv.iv;
        }
    }
    // global struct constructors
    for (size_t i = 0; i < ain.globals.size(); i++) {
        if (ain.globals[i].type.data == T_STRUCT) init_struct(ain.globals[i].type.struc, gp->v[i]);
    }
    // alloc global arrays
    if (ain.alloc >= 0) vm_call(ain.alloc, -1);
    if (err && !last_error.empty()) *err = last_error;
    return true;
}

void Vm::run() {
    if (ain.main < 0) {
        last_error = "AIN has no main function";
        halted = true;
        return;
    }
    vm_call(ain.main, -1);
    halted = true;
}

}  // namespace sys4
}  // namespace vgemu
