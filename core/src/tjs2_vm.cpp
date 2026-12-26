// VGEmu core — TJS2 脚本运行时实现（AST 解释器）
#include "vgemu/tjs2_vm.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <limits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <functional>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <unordered_map>
#include <utility>
#include <vector>

#include "vgemu/fsutil.h"

namespace vgemu {
namespace tjs2 {

// ============================================================ R11-07 执行热点采样器（诊断；env VG_TRACE_PROF 开启）
// 按函数（脚本函数/原生函数）累计 self/incl 纳秒与调用次数；宿主在慢 tick 后调用 prof_report(true) 取报告并清零。
// 未设 env 时仅一次 getenv 判断，无其他开销。
namespace {
struct ProfEntry {
    double self_ns = 0, incl_ns = 0;
    uint64_t calls = 0;
};
struct ProfFrame {
    const void* key = nullptr;
    double t0 = 0, child_ns = 0;
};
struct ProfState {
    bool init = false, enabled = false, reported = false;
    std::unordered_map<const void*, ProfEntry> entries;
    std::unordered_map<const void*, std::string> names;
    std::vector<ProfFrame> stack;
    void ensure_init() {
        if (!init) {
            init = true;
            enabled = std::getenv("VG_TRACE_PROF") != nullptr;
        }
    }
};
ProfState& prof_state() {
    static ProfState s;
    return s;
}
inline double prof_now_ns() {
    return (double)std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
struct ProfScope {
    ProfState* st = nullptr;
    const void* key = nullptr;
    double t0 = 0;
    // 名字延迟到采样开启时才构造（未设 VG_TRACE_PROF 时零字符串分配，不拖慢正常路径）；
    // 采样名带所属类：脚本函数 "Class.fn"，原生方法 "native:Class.fn"。
    ProfScope(const void* k, const Function* fn, bool native) {
        ProfState& s = prof_state();
        s.ensure_init();
        if (!s.enabled) return;
        st = &s;
        key = k;
        t0 = prof_now_ns();
        std::string name = native ? "native:" : "";
        if (fn->owner_class) {
            name += fn->owner_class->cls_name;
            name += ".";
        }
        name += fn->name.empty() ? std::string("<anonymous>") : fn->name;
        s.names.emplace(k, std::move(name));
        s.stack.push_back({k, t0, 0.0});
    }
    ~ProfScope() {
        if (!st) return;
        const double t1 = prof_now_ns();
        const double dt = t1 - t0;
        if (st->stack.empty()) return;
        const double child = st->stack.back().child_ns;
        st->stack.pop_back();
        if (!st->stack.empty()) st->stack.back().child_ns += dt;
        ProfEntry& e = st->entries[key];
        e.calls++;
        e.incl_ns += dt;
        e.self_ns += dt - child > 0 ? dt - child : 0;
    }
    ProfScope(const ProfScope&) = delete;
    ProfScope& operator=(const ProfScope&) = delete;
};
}  // namespace

std::string prof_report(bool reset) {
    ProfState& s = prof_state();
    std::string out;
    if (!s.enabled) return out;
    const int top = std::getenv("VG_TRACE_PROF_TOP") ? std::atoi(std::getenv("VG_TRACE_PROF_TOP")) : 25;
    std::vector<std::pair<const void*, ProfEntry>> v(s.entries.begin(), s.entries.end());
    std::sort(v.begin(), v.end(), [](const std::pair<const void*, ProfEntry>& a, const std::pair<const void*, ProfEntry>& b) {
        if (a.second.self_ns != b.second.self_ns) return a.second.self_ns > b.second.self_ns;
        return a.second.incl_ns > b.second.incl_ns;
    });
    char buf[320];
    int n = 0;
    for (auto& kv : v) {
        if (n >= top) break;
        const ProfEntry& e = kv.second;
        auto ni = s.names.find(kv.first);
        const std::string& nm = ni != s.names.end() ? ni->second : std::string("?");
        std::snprintf(buf, sizeof buf, "[prof.rank] #%d self=%.1fms incl=%.1fms calls=%llu fn=%s", n + 1, e.self_ns / 1e6,
                      e.incl_ns / 1e6, (unsigned long long)e.calls, nm.c_str());
        out += buf;
        out += "\n";
        ++n;
    }
    if (reset) {
        s.entries.clear();
        s.stack.clear();
    }
    return out;
}

// ============================================================ 工具函数

std::string tjs_number_to_string(double v) {
    if (std::isnan(v)) return "nan";
    if (std::isinf(v)) return v > 0 ? "inf" : "-inf";
    char buf[64];
    if (std::fabs(v) < 9.0e15 && v == std::floor(v)) {
        std::snprintf(buf, sizeof(buf), "%lld", (long long)v);
        return buf;
    }
    std::snprintf(buf, sizeof(buf), "%.15g", v);
    return buf;
}

// TJS2 的 TJSParseNumber 除普通数字外还识别 true/false/NaN/Infinity（大小写不敏感），
// KAG3 的布尔属性（visible=true 等）经 +elm.visible 依赖此行为。
static bool tjs_keyword_number(const char* p, double& out, bool& is_int, int64_t& iv) {
    auto ieq = [](const char* a, const char* b, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            char ca = a[i], cb = b[i];
            if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
            if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
            if (ca != cb) return false;
        }
        return true;
    };
    if (ieq(p, "true", 4)) { out = 1.0; is_int = true; iv = 1; return true; }
    if (ieq(p, "false", 5)) { out = 0.0; is_int = true; iv = 0; return true; }
    if (ieq(p, "nan", 3)) { out = std::numeric_limits<double>::quiet_NaN(); is_int = false; return true; }
    if (ieq(p, "infinity", 8)) { out = std::numeric_limits<double>::infinity(); is_int = false; return true; }
    return false;
}

static int64_t str_to_int(const std::string& s) {
    const char* p = s.c_str();
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') ++p;
    if (!*p) return 0;
    {
        const char* q = p;
        if (*q == '+' || *q == '-') ++q;
        double d; bool ii; int64_t iv;
        if (tjs_keyword_number(q, d, ii, iv)) return *p == '-' ? -iv : iv;
    }
    char* end = nullptr;
    long long v = std::strtoll(p, &end, 0);
    if (end == p) return 0;
    return (int64_t)v;
}

static double str_to_real(const std::string& s) {
    const char* p = s.c_str();
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') ++p;
    if (!*p) return 0.0;
    {
        const char* q = p;
        bool neg = false;
        if (*q == '+' || *q == '-') { neg = (*q == '-'); ++q; }
        double d; bool ii; int64_t iv;
        if (tjs_keyword_number(q, d, ii, iv)) return neg ? -d : d;
    }
    char* end = nullptr;
    double v = std::strtod(p, &end);
    if (end == p) return 0.0;
    return v;
}

// UTF-8 字符数（近似 TJS2 的字符长度；BMP 内与 UTF-16 单元数一致）
static size_t utf8_len(const std::string& s) {
    size_t n = 0;
    for (size_t i = 0; i < s.size();) {
        unsigned char c = (unsigned char)s[i];
        size_t step = 1;
        if (c >= 0xF0) step = 4;
        else if (c >= 0xE0) step = 3;
        else if (c >= 0xC0) step = 2;
        if (i + step > s.size()) step = 1;
        i += step;
        ++n;
    }
    return n;
}

// 按字符（UTF-8 码点）截取 [start, end)
static std::string utf8_substr(const std::string& s, size_t start, size_t end) {
    size_t pos = 0, n = 0;
    size_t b = std::string::npos, e = std::string::npos;
    for (size_t i = 0; i < s.size();) {
        if (n == start) b = i;
        if (n == end) { e = i; break; }
        unsigned char c = (unsigned char)s[i];
        size_t step = 1;
        if (c >= 0xF0) step = 4;
        else if (c >= 0xE0) step = 3;
        else if (c >= 0xC0) step = 2;
        if (i + step > s.size()) step = 1;
        i += step;
        ++n;
        pos = i;
    }
    if (b == std::string::npos) b = (start >= n) ? s.size() : pos;
    if (e == std::string::npos) e = (end >= n) ? s.size() : pos;
    if (e < b) e = b;
    return s.substr(b, e - b);
}

// ============================================================ Value

bool Value::truthy() const {
    switch (t) {
        case VT::Void: return false;
        case VT::Int: return i != 0;
        case VT::Real: return r != 0.0;
        case VT::String: return asInt() != 0;
        case VT::Octet: return !s.empty();
        case VT::Object: return o != nullptr;
    }
    return false;
}

int64_t Value::asInt() const {
    switch (t) {
        case VT::Void: return 0;
        case VT::Int: return i;
        case VT::Real: return (int64_t)r;
        case VT::String: return str_to_int(s);
        case VT::Octet: return 0;
        case VT::Object: return 0;
    }
    return 0;
}

double Value::asReal() const {
    switch (t) {
        case VT::Void: return 0.0;
        case VT::Int: return (double)i;
        case VT::Real: return r;
        case VT::String: return str_to_real(s);
        case VT::Octet: return 0.0;
        case VT::Object: return 0.0;
    }
    return 0.0;
}

std::string Value::asString() const {
    switch (t) {
        case VT::Void: return "";
        case VT::Int: return std::to_string(i);
        case VT::Real: return tjs_number_to_string(r);
        case VT::String: return s;
        case VT::Octet: return s;
        case VT::Object:
            if (o) {
                if (o->type_tag == "Function") return "(function)";
                if (!o->cls_name.empty()) return "[Object " + o->cls_name + "]";
                return "[Object]";
            }
            return "";
    }
    return "";
}

// ============================================================ Vm 基础

static bool is_fresh_expr(const ExprPtr& e) {
    if (!e) return false;
    switch (e->kind) {
        case Expr::Kind::ArrayLit:
        case Expr::Kind::DictLit:
        case Expr::Kind::New:
        case Expr::Kind::FuncExpr:
        case Expr::Kind::Call:
        case Expr::Kind::RegexLit:
            return true;
        default:
            return false;
    }
}

Vm::Vm() {
    global = make_object("Object");
    global->cls_name = "global";
    init_builtins();
}

Vm::~Vm() = default;

std::shared_ptr<Object> Vm::make_object(const std::string& cls_name) {
    auto o = std::make_shared<Object>();
    o->cls_name = cls_name;
    return o;
}

std::shared_ptr<Object> Vm::make_array() {
    auto o = make_object("Array");
    o->type_tag = "Array";
    return o;
}

std::shared_ptr<Object> Vm::make_dict() {
    auto o = make_object("Dictionary");
    o->type_tag = "Dictionary";
    return o;
}

std::shared_ptr<Function> Vm::make_native(const std::string& name, NativeFn fn) {
    auto f = std::make_shared<Function>();
    f->name = name;
    f->is_native = true;
    f->native = std::move(fn);
    return f;
}

Value Vm::make_function_value(const std::shared_ptr<Function>& fn) {
    auto o = make_object("Function");
    o->type_tag = "Function";
    o->func = fn;
    return Value::object(o);
}

// TJS2 语义：从对象取出的函数成员会绑定 this 为取出的对象（存进数组/回调后调用仍保持该上下文）
Value Vm::bind_member(Value v, const Value& thisv) {
    if (v.isObj() && v.o->type_tag == "Function" && v.o->func && thisv.isObj()) {
        if (!v.o->func->bound_this) {
            auto nf = std::make_shared<Function>(*v.o->func);
            nf->bound_this = thisv.o;
            return make_function_value(nf);
        }
    }
    return v;
}

Value Vm::make_native_value(const std::string& name, NativeFn fn) {
    return make_function_value(make_native(name, fn));
}

void Vm::define_native_method(const std::shared_ptr<Object>& obj, const std::string& name, NativeFn fn) {
    Property p;
    p.kind = Property::Kind::Data;
    p.value = make_native_value(name, std::move(fn));
    // R11-07：原生方法记录所属类（用于 VG_TRACE_PROF 采样名 native:Class.method 定位热点）
    if (obj && obj->is_class && p.value.isObj() && p.value.o->func) p.value.o->func->owner_class = obj;
    obj->props[name] = p;
}

std::shared_ptr<Object> Vm::define_native_class(const std::string& name, NativeFn ctor) {
    auto cls = make_object(name);
    cls->is_class = true;
    auto cd = std::make_shared<ClassDef>();
    cd->name = name;
    cd->class_obj = cls;
    cls->cls = cd;
    if (ctor) {
        Property p;
        p.kind = Property::Kind::Data;
        p.value = make_native_value(name, std::move(ctor));
        // 记录原生构造器所属类对象：脚本经 with(obj) 解析到基类构造器函数时（如 WaveSoundBuffer），
        // 仍可通过 `WaveSoundBuffer.StaticMember` 访问类上的静态成员/嵌套类。
        if (p.value.isObj() && p.value.o->func) p.value.o->func->owner_class = cls;
        cls->props[name] = p;
    }
    // TJS2 根对象带 finalize（空操作）；原生类默认提供一个，供脚本 super.finalize(...) 调用
    {
        Property fp;
        fp.kind = Property::Kind::Data;
        fp.value = make_native_value(name + ".finalize",
                                     [](Vm&, const Value&, std::vector<Value>&) { return Value::void_(); });
        cls->props["finalize"] = fp;
    }
    return cls;
}

void Vm::set_global(const std::string& name, Value v) {
    Property p;
    p.kind = Property::Kind::Data;
    p.value = std::move(v);
    global->props[name] = p;
}

Value Vm::get_global(const std::string& name) {
    auto it = global->props.find(name);
    if (it == global->props.end()) return Value::void_();
    return it->second.value;
}

bool Vm::has_global(const std::string& name) const {
    return global->props.count(name) != 0;
}

void Vm::throw_error(const std::string& msg) {
    if (std::getenv("VG_TRACE_TJS_THROW")) std::fprintf(stderr, "[tjs throw] %s\n%s", msg.c_str(), stack_trace().c_str());
    // 构造一个异常对象（Exception 实例），抛出 ThrowSignal
    auto obj = make_object("Exception");
    Property p;
    p.kind = Property::Kind::Data;
    p.value = Value::str(msg);
    obj->props["message"] = p;
    last_error = msg;
    throw ThrowSignal{Value::object(obj)};
}

// ============================================================ 变量 / 作用域

static std::vector<std::shared_ptr<Object>> class_chain_static(const std::shared_ptr<Object>& cls) {
    std::vector<std::shared_ptr<Object>> out;
    std::function<void(const std::shared_ptr<Object>&)> walk = [&](const std::shared_ptr<Object>& c) {
        if (!c) return;
        if (std::find(out.begin(), out.end(), c) != out.end()) return;
        out.push_back(c);
        if (c->cls)
            for (auto& b : c->cls->bases) walk(b);
    };
    walk(cls);
    return out;
}

// 从对象按"裸标识符"规则取成员（字典取 dict、实例/类取成员、普通对象取 props；不含方法表）
static bool object_get_var(Object* o, const std::string& name, Value* out) {
    if (!o) return false;
    if (o->type_tag == "Dictionary") {
        auto it = o->dict.find(name);
        if (it != o->dict.end()) {
            if (out) *out = it->second;
            return true;
        }
        return false;
    }
    if (o->type_tag == "Array" || o->type_tag == "String") return false;
    auto it = o->props.find(name);
    if (it != o->props.end()) {
        if (out) *out = it->second.value;  // 调用方需要 accessor 时由 instance_get 处理
        return true;
    }
    if (o->cls && o->cls->class_obj) {
        auto chain = class_chain_static(o->cls->class_obj);
        for (auto& c : chain) {
            auto pit = c->props.find(name);
            if (pit != c->props.end()) {
                if (out) *out = pit->second.value;
                return true;
            }
        }
    }
    return false;
}

bool Vm::lookup_var(const std::string& name, Value* out) {
    const char* lk = std::getenv("VG_TRACE_LOOKUP");
    const bool tr = lk && name == lk;
    if (!frames_.empty()) {
        Frame& f = fr();
        for (auto sc = f.scope; sc; sc = sc->parent) {
            auto it = sc->vars.find(name);
            if (it != sc->vars.end()) {
                if (out) *out = it->second;
                return true;
            }
        }
        // TJS2 this-proxy（krkrz tTJSObjectProxy）：非局部标识符先查 this（objthis），
        // 找不到再回退到 global。with 对象不参与裸标识符查找（只有 `.name` 简写经
        // Expr::Kind::Context 访问 with 对象）。
        if (f.this_obj && f.this_obj != global) {
            Value v;
            bool found = false;
            if (f.this_obj->cls || f.this_obj->is_class)
                found = instance_get(f.this_obj, name, &v, &found);
            else
                found = object_get_var(f.this_obj.get(), name, &v);
            if (found) {
                v = bind_member(v, Value::object(f.this_obj));
                if (out) *out = v;
                return true;
            }
        }
    }
    auto it = global->props.find(name);
    if (it != global->props.end()) {
        if (out) {
            if (it->second.kind == Property::Kind::Accessor) {
                if (it->second.getter) *out = call(it->second.getter, Value::object(global), {});
                else *out = it->second.value;
            } else {
                *out = it->second.value;
            }
        }
        return true;
    }
    return false;
}

void Vm::assign_var(const std::string& name, Value v) {
    if (!frames_.empty()) {
        Frame& f = fr();
        for (auto sc = f.scope; sc; sc = sc->parent) {
            auto it = sc->vars.find(name);
            if (it != sc->vars.end()) {
                it->second = std::move(v);
                return;
            }
        }
        // TJS2 this-proxy assignment（krkrz VM_SPD on T_THIS_PROXY，flags 无 MEMBERENSURE）：
        // 先写 this 已存在的成员/accessor；this 无此成员时回退写 global 已有变量；
        // 两者都不存在时 TJS2 报“成员不存在”，这里保持宽松：方法内新建到 this，顶层新建到 global。
        auto o = f.this_obj;
        if (o && o != global) {
            bool has_here = false;
            if (o->type_tag == "Dictionary") {
                has_here = o->dict.find(name) != o->dict.end();
            } else if (o->type_tag == "Array") {
                has_here = o->props.find(name) != o->props.end();
            } else if (o->is_class) {
                Property* p = nullptr;
                has_here = find_class_prop(o, name, &p, nullptr, true);
            } else {
                has_here = o->props.find(name) != o->props.end();
                if (!has_here && o->cls && o->cls->class_obj) {
                    Property* p = nullptr;
                    has_here = find_class_prop(o->cls->class_obj, name, &p, nullptr, true);
                }
            }
            if (has_here) {
                if (o->type_tag == "Dictionary" || o->type_tag == "Array" || o->is_class)
                    set_member(Value::object(o), name, std::move(v));
                else
                    instance_set(o, name, std::move(v));
                return;
            }
            if (global->props.find(name) != global->props.end()) {
                set_global(name, std::move(v));
                return;
            }
            if (o->type_tag != "Dictionary" && o->type_tag != "Array") {
                if (o->is_class) set_member(Value::object(o), name, std::move(v));
                else instance_set(o, name, std::move(v));
                return;
            }
        } else if (global->props.find(name) != global->props.end()) {
            set_global(name, std::move(v));
            return;
        }
    }
    set_global(name, std::move(v));
}

Value Vm::eval_ident(const std::string& name, bool* found) {
    Value v;
    bool ok = lookup_var(name, &v);
    if (found) *found = ok;
    return ok ? v : Value::void_();
}

std::shared_ptr<Object> Vm::resolve_context() {
    if (!frames_.empty()) {
        Frame& f = fr();
        if (!f.with_objs.empty()) return f.with_objs.back();
        if (f.this_obj) return f.this_obj;
    }
    return global;
}

// ============================================================ 类/实例成员

// TJS2 允许 `class A extends global.B` 先于 B 的定义出现（例如 Confirm.tjs 在 SystemWindow.tjs 之前加载）。
// 基类表达式定义时若还不是 class，则记录在 pending_bases，首次需要继承链时再求值解析。
bool Vm::resolve_pending_bases(const std::shared_ptr<Object>& cls_obj) {
    if (!cls_obj || !cls_obj->cls || cls_obj->cls->pending_bases.empty() || resolving_bases_) return false;
    resolving_bases_ = true;
    bool changed = false;
    auto& pend = cls_obj->cls->pending_bases;
    std::vector<ExprPtr> left;
    for (size_t i = 0; i < pend.size(); ++i) {
        ExprPtr be = pend[i];
        Value bv;
        bool ok = false;
        try {
            Frame tf;
            tf.scope = std::make_shared<Scope>();
            tf.this_obj = global;
            frames_.push_back(std::move(tf));
            try {
                bv = eval(be);
            } catch (...) {
                frames_.pop_back();
                throw;
            }
            frames_.pop_back();
            ok = true;
        } catch (...) {
            ok = false;
        }
        if (ok && bv.isObj() && bv.o->is_class) {
            if (std::find(cls_obj->cls->bases.begin(), cls_obj->cls->bases.end(), bv.o) == cls_obj->cls->bases.end())
                cls_obj->cls->bases.push_back(bv.o);
            changed = true;
        } else {
            left.push_back(be);
        }
    }
    pend.swap(left);
    resolving_bases_ = false;
    return changed;
}

std::vector<std::shared_ptr<Object>> Vm::class_chain(const std::shared_ptr<Object>& cls) {
    std::vector<std::shared_ptr<Object>> out;
    std::function<void(const std::shared_ptr<Object>&)> walk = [&](const std::shared_ptr<Object>& c) {
        if (!c) return;
        resolve_pending_bases(c);
        if (std::find(out.begin(), out.end(), c) != out.end()) return;
        out.push_back(c);
        if (c->cls) {
            for (auto& b : c->cls->bases) walk(b);
        }
    };
    walk(cls);
    return out;
}

bool Vm::find_class_prop(const std::shared_ptr<Object>& cls, const std::string& name, Property** out,
                         std::shared_ptr<Object>* owner, bool include_self) {
    auto chain = class_chain(cls);
    for (size_t i = 0; i < chain.size(); ++i) {
        if (!include_self && i == 0) continue;
        auto& c = chain[i];
        auto it = c->props.find(name);
        if (it != c->props.end()) {
            if (out) *out = &it->second;
            if (owner) *owner = c;
            return true;
        }
        if (c->cls) {
            auto ai = c->cls->accessors.find(name);
            if (ai != c->cls->accessors.end()) {
                if (out) *out = &ai->second;
                if (owner) *owner = c;
                return true;
            }
        }
    }
    return false;
}

bool Vm::instance_get(const std::shared_ptr<Object>& inst, const std::string& name, Value* out, bool* found) {
    if (found) *found = false;
    // `&name = v` 写入的 raw_override 数据成员优先于类 accessor（krkrz TJS_IGNOREPROP 语义）。
    auto own_raw_it = inst->props.find(name);
    const bool own_raw = own_raw_it != inst->props.end() && own_raw_it->second.kind == Property::Kind::Data &&
                         own_raw_it->second.raw_override;
    // A class property accessor with a setter overrides raw/native instance data fields
    // (e.g. Sprite/AffineLayer `property left` wrapping the internal `_image` layer).
    if (!own_raw && inst->cls && inst->cls->class_obj) {
        Property* ap = nullptr;
        std::shared_ptr<Object> aowner;
        if (find_class_prop(inst->cls->class_obj, name, &ap, &aowner, true) && ap->kind == Property::Kind::Accessor &&
            ap->setter) {
            if (ap->getter) *out = call(ap->getter, Value::object(inst), {});
            else *out = ap->value;
            if (found) *found = true;
            return true;
        }
    }
    auto it = inst->props.find(name);
    if (it != inst->props.end()) {
        const Property& p = it->second;
        if (p.kind == Property::Kind::Accessor) {
            if (p.getter) *out = call(p.getter, Value::object(inst), {});
            else *out = p.value;
        } else {
            *out = p.value;
        }
        if (found) *found = true;
        return true;
    }
    if (inst->cls && inst->cls->class_obj) {
        Property* p = nullptr;
        std::shared_ptr<Object> owner;
        if (find_class_prop(inst->cls->class_obj, name, &p, &owner, true)) {
            if (p->kind == Property::Kind::Accessor) {
                if (p->getter) *out = call(p->getter, Value::object(inst), {});
                else *out = p->value;
            } else {
                *out = p->value;
            }
            if (found) *found = true;
            return true;
        }
    }
    return false;
}

bool Vm::instance_set(const std::shared_ptr<Object>& inst, const std::string& name, Value v) {
    // R11-07：方法体内经隐式 this 赋值（`visible = true` / `_x = 1`）走 instance_set 而非 set_member，
    // 同样通知成员写入钩子——否则 KrkrHost 的 explicit_visible 漏记 KAGEX 模板/菜单/标题层的显式可见（Button.create、
    // SubMenu.show、SavedataHeader 等），模板层过滤就无从判断。
    static const bool r11_no_inst_hook = std::getenv("VG_NO_INST_HOOK") != nullptr;  // 诊断开关：A/B 对照
    if (prop_write_hook && inst && !r11_no_inst_hook) prop_write_hook(inst.get(), name);
    if (const char* ts = std::getenv("VG_TRACE_ASSIGN"))
        if (!inst || name == ts)
            std::fprintf(stderr, "[assign] %s type=%d cls=%s\n", name.c_str(), (int)v.t,
                         inst ? inst->cls_name.c_str() : "(null)");
    // Class accessor with a setter wins over raw/native instance data fields.
    auto own_it_raw = inst->props.find(name);
    const bool own_raw = own_it_raw != inst->props.end() && own_it_raw->second.kind == Property::Kind::Data &&
                         own_it_raw->second.raw_override;
    if (!own_raw && inst->cls && inst->cls->class_obj) {
        Property* ap = nullptr;
        std::shared_ptr<Object> aowner;
        if (find_class_prop(inst->cls->class_obj, name, &ap, &aowner, true) && ap->kind == Property::Kind::Accessor &&
            ap->setter) {
            call(ap->setter, Value::object(inst), {v});
            return true;
        }
    }
    auto it = inst->props.find(name);
    if (it != inst->props.end()) {
        if (it->second.kind == Property::Kind::Accessor) {
            if (it->second.setter) {
                call(it->second.setter, Value::object(inst), {v});
                return true;
            }
            // 无 setter 的属性访问器：赋值时覆盖为普通数据属性（KAG3 的懒加载 property 依赖此行为）
            Property np;
            np.kind = Property::Kind::Data;
            np.value = std::move(v);
            it->second = std::move(np);
            return true;
        }
        it->second.value = std::move(v);
        return true;
    }
    if (inst->cls && inst->cls->class_obj) {
        Property* p = nullptr;
        std::shared_ptr<Object> owner;
        if (find_class_prop(inst->cls->class_obj, name, &p, &owner, true) && p->kind == Property::Kind::Accessor) {
            if (p->setter) {
                call(p->setter, Value::object(inst), {v});
                return true;
            }
            // 无 setter：在实例上建立自己的数据属性
        }
    }
    Property np;
    np.kind = Property::Kind::Data;
    np.value = std::move(v);
    inst->props[name] = np;
    return true;
}

Value Vm::make_super_proxy() {
    if (frames_.empty() || !fr().cur_class_obj) throw_error("super used outside class method");
    auto o = make_object("Super");
    o->type_tag = "Super";
    o->ref1 = fr().cur_class_obj;
    o->ref2 = fr().this_obj ? fr().this_obj : global;
    return Value::object(o);
}

Value Vm::make_super_member(const std::shared_ptr<Object>& proxy, const std::string& name, bool* missing) {
    if (missing) *missing = true;
    auto& cls = proxy->ref1;
    if (!cls || !cls->cls) return Value::void_();
    for (auto& b : cls->cls->bases) {
        Property* p = nullptr;
        std::shared_ptr<Object> owner;
        if (find_class_prop(b, name, &p, &owner, true)) {
            if (missing) *missing = false;
            if (p->kind == Property::Kind::Accessor) {
                if (p->getter) return call(p->getter, Value::object(proxy->ref2), {});
                return p->value;
            }
            return bind_member(p->value, Value::object(proxy->ref2));
        }
    }
    // 基类是原生类（如 Layer）时，其字段（absolute/left/...）存于实例裸属性而非类定义：
    // super.xxx 回退到实例裸属性，避免 TJS `property xxx{ setter { super.xxx = v } }` 自我递归。
    if (proxy->ref2) {
        auto raw = proxy->ref2->props.find(name);
        if (raw != proxy->ref2->props.end()) {
            if (missing) *missing = false;
            return raw->second.value;
        }
    }
    return Value::void_();
}

Value Vm::get_member(const Value& base, const std::string& name, bool* missing) {
    if (missing) *missing = false;
    if (base.t == VT::String) {
        if (name == "length") return Value::integer((int64_t)utf8_len(base.s));
        auto it = string_methods_->props.find(name);
        if (it != string_methods_->props.end()) return it->second.value;
        if (missing) *missing = true;
        return Value::void_();
    }
    if (base.t != VT::Object || !base.o) {
        if (missing) *missing = true;
        return Value::void_();
    }
    auto& o = base.o;
    if (o->type_tag == "Super") return make_super_member(o, name, missing);
    if (o->type_tag == "Array") {
        if (name == "count") return Value::integer((int64_t)o->arr.size());
        // 数字下标
        if (!name.empty() && std::isdigit((unsigned char)name[0])) {
            char* end = nullptr;
            long idx = std::strtol(name.c_str(), &end, 10);
            if (end && *end == 0) {
                if (idx >= 0 && (size_t)idx < o->arr.size()) return o->arr[(size_t)idx];
                if (missing) *missing = true;
                return Value::void_();
            }
        }
        auto it = array_methods_->props.find(name);
        if (it != array_methods_->props.end()) return bind_member(it->second.value, base);
        if (array_class_) {
            auto cit = array_class_->props.find(name);
            if (cit != array_class_->props.end()) return bind_member(cit->second.value, base);
        }
        // Array instances may carry named properties (e.g. RegExp.exec().index).
        auto pit = o->props.find(name);
        if (pit != o->props.end()) return pit->second.value;
        if (missing) *missing = true;
        return Value::void_();
    }
    if (o->type_tag == "Dictionary") {
        if (name == "count") return Value::integer((int64_t)o->dict.size());
        auto it = o->dict.find(name);
        if (it != o->dict.end()) return it->second;
        auto mit = dict_methods_->props.find(name);
        if (mit != dict_methods_->props.end()) return bind_member(mit->second.value, base);
        if (dict_class_) {
            auto cit = dict_class_->props.find(name);
            if (cit != dict_class_->props.end()) return bind_member(cit->second.value, base);
        }
        if (missing) *missing = true;
        return Value::void_();
    }
    if (o->type_tag == "RegExp") {
        auto it = regexp_methods_->props.find(name);
        if (it != regexp_methods_->props.end()) return it->second.value;
        if (name == "source") return Value::str(o->regex_src);
        if (name == "global") return Value::integer(o->regex_flags.find('g') != std::string::npos ? 1 : 0);
        if (name == "ignoreCase") return Value::integer(o->regex_flags.find('i') != std::string::npos ? 1 : 0);
        if (missing) *missing = true;
        return Value::void_();
    }
    if (o->type_tag == "Date") {
        auto it = date_methods_->props.find(name);
        if (it != date_methods_->props.end()) return it->second.value;
        if (missing) *missing = true;
        return Value::void_();
    }
    if (o->type_tag == "Function") {
        auto it = function_methods_->props.find(name);
        if (it != function_methods_->props.end()) return it->second.value;
        // 原生构造器函数（owner_class 指向其类对象）访问静态成员/嵌套类（如 WaveSoundBuffer.PhaseVocoder）。
        if (o->func && o->func->owner_class) {
            Property* p = nullptr;
            if (find_class_prop(o->func->owner_class, name, &p, nullptr, true) && p) {
                if (p->kind == Property::Kind::Accessor) {
                    if (p->getter) return call(p->getter, base, {});
                    return p->value;
                }
                return bind_member(p->value, base);
            }
        }
        if (missing) *missing = true;
        return Value::void_();
    }
    if (o->is_class) {
        Property* p = nullptr;
        std::shared_ptr<Object> owner;
        if (find_class_prop(o, name, &p, &owner, true)) {
            // Native base members can be qualified by a class object in a derived
            // instance method (e.g. KAG's sbclass.fade and sbclass.status).
            if (p->kind == Property::Kind::Accessor && p->getter && p->getter->is_native &&
                !frames_.empty() && is_instance_of(Value::object(fr().this_obj), base))
                return call(p->getter, Value::object(fr().this_obj), {});
            // TJS2：经类对象取出的脚本方法不绑定 this；调用时沿用调用点 this
            // （如派生类构造里 `global.BaseClass.BaseClass(...)` 以当前实例为 this）。
            if (p->value.isObj() && p->value.o->func && !p->value.o->func->is_native) return p->value;
            return bind_member(p->value, base);
        }
        // 类对象自身的 props 已含静态成员；再查内建 Object 方法
        if (missing) *missing = true;
        return Value::void_();
    }
    // 普通对象 / 类实例
    Value v;
    bool found = false;
    if (instance_get(o, name, &v, &found)) return bind_member(v, base);
    // 数组/字典类型标签的宿主对象（native）
    if (o->native && !o->native_name.empty()) {
        // 宿主对象可直接以 native 回调处理成员访问：native(vm, this, args) 中 args[0] 为特殊标记？
        // 为简化，宿主方法应通过 define_native_method 注册到 props
    }
    if (missing) *missing = true;
    return Value::void_();
}

Value Vm::get_member_index(const Value& base, const Value& idx) {
    if (base.t == VT::String) {
        // TJS2 字符串下标：s[i] 返回第 i 个字符（按码点；越界返回 void）
        int64_t want = idx.asInt();
        if (want < 0) return Value::void_();
        size_t n = 0;
        for (size_t i = 0; i < base.s.size();) {
            unsigned char c = (unsigned char)base.s[i];
            size_t step = 1;
            if (c >= 0xF0) step = 4;
            else if (c >= 0xE0) step = 3;
            else if (c >= 0xC0) step = 2;
            if (i + step > base.s.size()) step = 1;
            if ((int64_t)n == want) return Value::str(base.s.substr(i, step));
            i += step;
            ++n;
        }
        return Value::void_();
    }
    if (base.t == VT::Object && base.o) {
        auto& o = base.o;
        if (o->type_tag == "Array") {
            int64_t i = idx.asInt();
            if (i >= 0 && (size_t)i < o->arr.size()) return o->arr[(size_t)i];
            return Value::void_();
        }
        if (o->type_tag == "Dictionary") {
            auto it = o->dict.find(idx.asString());
            if (it != o->dict.end()) return it->second;
            return Value::void_();
        }
    }
    return get_member(base, idx.asString());
}

void Vm::set_member(const Value& base, const std::string& name, Value v) {
    if (base.t != VT::Object || !base.o) return;
    auto& o = base.o;
    if (prop_write_hook) prop_write_hook(o.get(), name);
    // R11-07：经 super 代理写入（`super.visible = true` / accessor 内 super.x=v）时实际改的是 ref2 实例，
    // 一并通知成员写入钩子，否则 KrkrHost 的 explicit_visible 跟踪漏记（献神 Logo/ADVObject 等 KAGEX 层）。
    if (o->type_tag == "Super" && o->ref2 && prop_write_hook) prop_write_hook(o->ref2.get(), name);
    if (const char* ts = std::getenv("VG_TRACE_ASSIGN"))
        if (name == ts)
            std::fprintf(stderr, "[set_member] %s type=%d cls=%s tag=%s isclass=%d\n", name.c_str(), (int)v.t,
                         o->cls_name.c_str(), o->type_tag.c_str(), (int)o->is_class);
    if (o->type_tag == "Super") {
        // Prefer the base accessor instead of recursively calling a derived override.
        if (o->ref2 && o->ref1 && o->ref1->cls) {
            for (const auto& b : o->ref1->cls->bases) {
                Property* p = nullptr;
                if (!find_class_prop(b, name, &p, nullptr, true)) continue;
                if (p->kind == Property::Kind::Accessor && p->setter) {
                    call(p->setter, Value::object(o->ref2), {std::move(v)});
                    return;
                }
                break;
            }
        }
        if (o->ref2) {
            // 无基类 accessor：写入实例裸属性（直接落到原生字段），不再经 instance_set，
            // 否则会再次命中派生类自身的同名 property setter 造成无限递归。
            auto raw = o->ref2->props.find(name);
            if (raw != o->ref2->props.end()) {
                raw->second.kind = Property::Kind::Data;
                raw->second.value = std::move(v);
            } else {
                Property np;
                np.kind = Property::Kind::Data;
                np.value = std::move(v);
                o->ref2->props[name] = std::move(np);
            }
        }
        return;
    }
    if (o->type_tag == "Array") {
        if (name == "count") {
            int64_t n = v.asInt();
            if (n < 0) n = 0;
            o->arr.resize((size_t)n);
            return;
        }
        if (!name.empty() && std::isdigit((unsigned char)name[0])) {
            char* end = nullptr;
            long idx = std::strtol(name.c_str(), &end, 10);
            if (end && *end == 0 && idx >= 0) {
                if ((size_t)idx >= o->arr.size()) o->arr.resize((size_t)idx + 1);
                o->arr[(size_t)idx] = std::move(v);
                return;
            }
        }
        // 其他名字：作为普通属性
        Property p;
        p.kind = Property::Kind::Data;
        p.value = std::move(v);
        o->props[name] = p;
        return;
    }
    if (o->type_tag == "Dictionary") {
        if (o->dict.find(name) == o->dict.end()) o->dict_order.push_back(name);
        o->dict[name] = std::move(v);
        return;
    }
    if (o->is_class) {
        Property p;
        p.kind = Property::Kind::Data;
        p.value = std::move(v);
        o->props[name] = p;
        return;
    }
    if (o->cls) {
        instance_set(o, name, std::move(v));
        return;
    }
    Property p;
    p.kind = Property::Kind::Data;
    p.value = std::move(v);
    o->props[name] = p;
}

void Vm::set_member_index(const Value& base, const Value& idx, Value v) {
    if (base.t == VT::Object && base.o) {
        auto& o = base.o;
        if (o->type_tag == "Array") {
            int64_t i = idx.asInt();
            if (i < 0) return;
            if ((size_t)i >= o->arr.size()) o->arr.resize((size_t)i + 1);
            o->arr[(size_t)i] = std::move(v);
            return;
        }
        if (o->type_tag == "Dictionary") {
            std::string k = idx.asString();
            if (o->dict.find(k) == o->dict.end()) o->dict_order.push_back(k);
            o->dict[k] = std::move(v);
            return;
        }
        if (o->cls) {
            instance_set(o, idx.asString(), std::move(v));
            return;
        }
    }
    set_member(base, idx.asString(), std::move(v));
}

// 公开的成员访问（供宿主/内建使用）
Value Vm::get_property(const Value& obj, const std::string& name) {
    return get_member(obj, name);
}
void Vm::set_property(const Value& obj, const std::string& name, Value v) {
    set_member(obj, name, std::move(v));
}
Value Vm::call_method(const Value& obj, const std::string& name, std::vector<Value> args) {
    Value m = get_member(obj, name);
    if (m.isObj() && m.o->func) return call(m.o->func, obj, std::move(args));
    if (m.isObj() && m.o->native) return m.o->native(*this, obj, args);
    throw_error("member not callable: " + name);
    return Value::void_();
}

// ============================================================ 函数调用

Value Vm::call(const std::shared_ptr<Function>& fn, const Value& thisval, std::vector<Value> args) {
    if (!fn) {
        throw_error("call null function");
        return Value::void_();
    }
    if (fn->is_native) {
        if (!fn->native) return Value::void_();
        if (const char* tn = std::getenv("VG_TRACE_NATIVE")) {
            if (fn->name.find(tn) != std::string::npos) {
                long long hid = -1;
                Value tv0 = fn->bound_this ? Value::object(fn->bound_this) : thisval;
                if (tv0.isObj() && tv0.o) {
                    auto hi = tv0.o->props.find("host_id");
                    if (hi != tv0.o->props.end()) hid = (long long)hi->second.value.asInt();
                }
                std::fprintf(stderr, "[native] %s args=%zu host_id=%lld\n", fn->name.c_str(), args.size(), hid);
                std::fflush(stderr);
            }
        }
        // incontextof 绑定的原生函数：thisval 使用 bound_this（如 (Dictionary.assign incontextof waitUntil)(...)）
        Value tv = fn->bound_this ? Value::object(fn->bound_this) : thisval;
        ProfScope ps(fn.get(), fn.get(), true);
        return fn->native(*this, tv, args);
    }
    if (call_depth > 380) throw_error("call stack overflow");
    if (std::getenv("VG_TRACE_CALLS") && call_depth < 40) {
        const char* want = std::getenv("VG_TRACE_CALLS");
        if (!*want || (fn->name.find(want) != std::string::npos)) {
            std::fprintf(stderr, "[call] %s args=%zu this=%s d=%d\n", fn->name.c_str(), args.size(),
                         thisval.isObj() && thisval.o ? thisval.o->cls_name.c_str() : "-", call_depth);
            if (std::getenv("VG_TRACE_CALLS_STACK")) std::fprintf(stderr, "%s\n", stack_trace().c_str());
            std::fflush(stderr);
        }
    }
    ProfScope ps(fn.get(), fn.get(), false);
    Frame f;
    f.fn_name = fn->name.empty() ? "<anonymous>" : fn->name;
    f.scope = std::make_shared<Scope>();
    f.scope->parent = fn->closure;
    if (fn->bound_this) f.this_obj = fn->bound_this;
    else if (thisval.isObj()) f.this_obj = thisval.o;
    else f.this_obj = global;
    f.args = args;
    // 裸参数 `*`（function f(a, *)）：调用实参 `*` 只展开命名参数之后的“未命名”实参
    // （krkrz FuncDeclUnnamedArgArrayBase 语义）。
    for (size_t i = 0; i < fn->params.size(); ++i) {
        if (fn->params[i] == "*") { f.unnamed_args_base = i; break; }
    }
    f.cur_class_obj = fn->owner_class;
    // 先压入帧（默认参数表达式在函数作用域内求值）
    frames_.push_back(std::move(f));
    ++call_depth;
    Value ret;
    try {
        for (size_t i = 0; i < fn->params.size(); ++i) {
            // TJS2 可变参数 `name*`：把从该位置起的全部剩余实参收集为 Array 绑定到 name
            if (!fn->params[i].empty() && fn->params[i].back() == '*') {
                std::string pname = fn->params[i].substr(0, fn->params[i].size() - 1);
                if (!pname.empty()) {
                    auto arr = make_array();
                    for (size_t j = i; j < args.size(); ++j) arr->arr.push_back(args[j]);
                    frames_.back().scope->vars[pname] = Value::object(arr);
                }
                break;
            }
            Value v = i < args.size() ? args[i] : Value::void_();
            if (v.isVoid() && i < fn->defaults.size() && fn->defaults[i]) {
                // Default-argument expressions may construct objects/call functions, which
                // push more frames and can reallocate frames_. Re-acquire back() afterwards.
                v = eval(fn->defaults[i]);
            }
            frames_.back().scope->vars[fn->params[i]] = v;
        }
        exec_body(fn->body);
    } catch (ReturnSignal& r) {
        ret = r.v;
        frames_.pop_back();
        --call_depth;
        return ret;
    } catch (...) {
        frames_.pop_back();
        --call_depth;
        throw;
    }
    frames_.pop_back();
    --call_depth;
    return ret;
}

// ============================================================ 表达式求值

Value Vm::eval_with_this(const ExprPtr& e, const std::shared_ptr<Object>& this_obj) {
    // 在当前帧上临时替换 this（用于实例变量初始化表达式求值）
    std::shared_ptr<Object> saved;
    bool pushed = false;
    if (frames_.empty()) {
        Frame f;
        f.scope = std::make_shared<Scope>();
        f.this_obj = this_obj;
        frames_.push_back(std::move(f));
        pushed = true;
    } else {
        saved = fr().this_obj;
        fr().this_obj = this_obj;
    }
    struct Restore {
        Vm* vm;
        std::shared_ptr<Object> saved;
        bool pushed;
        ~Restore() {
            if (pushed) vm->frames_.pop_back();
            else vm->fr().this_obj = saved;
        }
    } r{this, saved, pushed};
    return eval(e);
}

Value Vm::eval_regex_literal(const ExprPtr& e) {
    auto o = make_object("RegExp");
    o->type_tag = "RegExp";
    o->regex_src = e->text;
    o->regex_flags = e->flags;
    return Value::object(o);
}

Value Vm::eval_func_expr(const ExprPtr& e) {
    auto fn = std::make_shared<Function>();
    fn->name = "";
    fn->params = e->params;
    fn->defaults = e->param_defaults;
    fn->body = e->body;
    if (!frames_.empty()) {
        fn->closure = fr().scope;
        fn->owner_class = fr().cur_class_obj;
    }
    return make_function_value(fn);
}

Value Vm::eval(const ExprPtr& e) {
    if (!e) return Value::void_();
    switch (e->kind) {
        case Expr::Kind::IntLit: return Value::integer((int64_t)e->num);
        case Expr::Kind::RealLit: return Value::real(e->num);
        case Expr::Kind::StrLit:
            if (e->interp) return Value::str(interpolate_string(e->text));
            return Value::str(e->text);
        case Expr::Kind::OctetLit: return Value::octet(e->text);
        case Expr::Kind::Ident: return eval_ident(e->text);
        case Expr::Kind::This:
            if (!frames_.empty() && fr().this_obj) return Value::object(fr().this_obj);
            return Value::object(global);
        case Expr::Kind::Global: return Value::object(global);
        case Expr::Kind::Super: return make_super_proxy();
        case Expr::Kind::Context: return Value::object(resolve_context());
        case Expr::Kind::True: return Value::integer(1);
        case Expr::Kind::False: return Value::integer(0);
        case Expr::Kind::Null: return Value::void_();
        case Expr::Kind::RegexLit: return eval_regex_literal(e);
        case Expr::Kind::ArrayLit: {
            auto o = make_array();
            o->arr.reserve(e->items.size());
            for (auto& it : e->items) o->arr.push_back(eval(it));
            return Value::object(o);
        }
        case Expr::Kind::DictLit: {
            auto o = make_dict();
            for (size_t i = 0; i + 1 < e->items.size(); i += 2) {
                std::string k = eval(e->items[i]).asString();
                Value v = eval(e->items[i + 1]);
                if (o->dict.find(k) == o->dict.end()) o->dict_order.push_back(k);
                o->dict[k] = std::move(v);
            }
            return Value::object(o);
        }
        case Expr::Kind::FuncExpr: return eval_func_expr(e);
        case Expr::Kind::Unary: return eval_unary(e);
        case Expr::Kind::Postfix: {
            Value old = lvalue_get(e->items[0]);
            Value nv;
            if (e->text == "++") {
                if (old.t == VT::Int) nv = Value::integer(old.i + 1);
                else if (old.t == VT::Real) nv = Value::real(old.r + 1.0);
                else if (old.t == VT::String) nv = Value::real(old.asReal() + 1.0);
                else nv = Value::integer(1);
            } else {
                if (old.t == VT::Int) nv = Value::integer(old.i - 1);
                else if (old.t == VT::Real) nv = Value::real(old.r - 1.0);
                else if (old.t == VT::String) nv = Value::real(old.asReal() - 1.0);
                else nv = Value::integer(-1);
            }
            lvalue_set(e->items[0], nv);
            return old;
        }
        case Expr::Kind::Binary: return eval_binary(e);
        case Expr::Kind::Logical: {
            Value l = eval(e->items[0]);
            if (e->text == "&&") {
                if (!l.truthy()) return Value::integer(0);
                return Value::integer(eval(e->items[1]).truthy() ? 1 : 0);
            }
            if (l.truthy()) return Value::integer(1);
            return Value::integer(eval(e->items[1]).truthy() ? 1 : 0);
        }
        case Expr::Kind::Assign: return eval_assign(e);
        case Expr::Kind::Ternary: {
            Value c = eval(e->items[0]);
            return c.truthy() ? eval(e->items[1]) : eval(e->items[2]);
        }
        case Expr::Kind::Call: return eval_call(e);
        case Expr::Kind::Member: {
            Value base = eval(e->items[0]);
            if (e->text.empty()) {
                Value idx = eval(e->items[1]);
                return get_member_index(base, idx);
            }
            // With-context shorthand `.name` falls back to outer lexical/global
            // bindings when the context object itself has no such member.
            // KAG plugins (e.g. CtrlSkip's `.CtrlSkip_obj`) rely on this.
            if (e->items[0]->kind == Expr::Kind::Context) {
                bool missing = false;
                Value v = get_member(base, e->text, &missing);
                if (!missing) return v;
                Value gv;
                return lookup_var(e->text, &gv) ? gv : Value::void_();
            }
            return get_member(base, e->text);
        }
        case Expr::Kind::New: return eval_new(e);
        case Expr::Kind::InContextOf: {
            Value l = eval(e->items[0]);
            Value r = eval(e->items[1]);
            if (l.isObj() && l.o->type_tag == "Function" && l.o->func) {
                auto nf = std::make_shared<Function>(*l.o->func);
                // incontextof null：不覆盖 this（调用时沿用调用点的 this / 成员绑定）
                nf->bound_this = r.isObj() ? r.o : nullptr;
                return make_function_value(nf);
            }
            if (l.isObj() && l.o->type_tag == "Property") {
                // 属性闭包：incontextof 只改变 objthis（ref2），存储所属对象（ref1）不变
                auto no = std::make_shared<Object>(*l.o);
                no->ref2 = r.isObj() ? r.o : nullptr;
                return Value::object(no);
            }
            if (l.isObj() && l.o->native) {
                // 原生对象：返回带绑定的副本
                auto no = std::make_shared<Object>(*l.o);
                no->ref1 = r.isObj() ? r.o : global;
                return Value::object(no);
            }
            return l;
        }
        case Expr::Kind::Delete: {
            const ExprPtr& t = e->items[0];
            if (t->kind == Expr::Kind::Member) {
                Value base = eval(t->items[0]);
                if (base.isObj()) {
                    std::string name = t->text.empty() ? eval(t->items[1]).asString() : t->text;
                    if (base.o->type_tag == "Dictionary") {
                        auto it = base.o->dict.find(name);
                        if (it != base.o->dict.end()) {
                            base.o->dict.erase(it);
                            base.o->dict_order.erase(
                                std::remove(base.o->dict_order.begin(), base.o->dict_order.end(), name),
                                base.o->dict_order.end());
                            return Value::integer(1);
                        }
                        return Value::integer(0);
                    }
                    base.o->props.erase(name);
                    return Value::integer(1);
                }
                return Value::integer(0);
            }
            if (t->kind == Expr::Kind::Ident) {
                if (!frames_.empty()) {
                    for (auto sc = fr().scope; sc; sc = sc->parent) {
                        auto it = sc->vars.find(t->text);
                        if (it != sc->vars.end()) {
                            sc->vars.erase(it);
                            return Value::integer(1);
                        }
                    }
                }
                global->props.erase(t->text);
                return Value::integer(1);
            }
            return Value::integer(0);
        }
        case Expr::Kind::IsValid: {
            try {
                Value v;
                if (e->items[0]->kind == Expr::Kind::Ident) {
                    bool found = false;
                    v = eval_ident(e->items[0]->text, &found);
                    return Value::integer(found && !v.isVoid() ? 1 : 0);
                }
                v = eval(e->items[0]);
                return Value::integer(v.isVoid() ? 0 : 1);
            } catch (ThrowSignal&) {
                return Value::integer(0);
            }
        }
        case Expr::Kind::TypeOf: {
            const ExprPtr& t = e->items[0];
            if (t->kind == Expr::Kind::Member) {
                bool missing = false;
                Value base = eval(t->items[0]);
                Value v;
                if (t->text.empty()) {
                    Value idx = eval(t->items[1]);
                    v = get_member_index(base, idx);
                    missing = v.isVoid();
                } else {
                    v = get_member(base, t->text, &missing);
                }
                if (missing) return Value::str("undefined");
                return Value::str(type_of(v));
            }
            if (t->kind == Expr::Kind::Ident) {
                bool found = false;
                Value v = eval_ident(t->text, &found);
                if (!found) return Value::str("undefined");
                return Value::str(type_of(v));
            }
            return Value::str(type_of(eval(t)));
        }
        case Expr::Kind::Omit: return Value::void_();
        case Expr::Kind::Swap: {
            Value a = lvalue_get(e->items[0]);
            Value b = lvalue_get(e->items[1]);
            lvalue_set(e->items[0], b);
            lvalue_set(e->items[1], a);
            return Value::void_();
        }
        case Expr::Kind::Eval: {
            Value v = eval(e->items[0]);
            if (v.t == VT::String) return eval_eval_string(v.s);
            return v;
        }
        case Expr::Kind::Spread: return eval(e->items[0]);
        case Expr::Kind::Cast: {
            Value v = eval(e->items[0]);
            if (e->text == "int") return Value::integer(v.asInt());
            if (e->text == "real") return Value::real(v.asReal());
            if (e->text == "string") return Value::str(v.asString());
            return v;
        }
    }
    return Value::void_();
}

std::string Vm::type_of(const Value& v, bool missing) {
    if (missing) return "undefined";
    switch (v.t) {
        case VT::Void: return "void";
        case VT::Int: return "Integer";
        case VT::Real: return "Real";
        case VT::String: return "String";
        case VT::Octet: return "Octet";
        case VT::Object: return "Object";
    }
    return "void";
}

Value Vm::lvalue_get(const ExprPtr& e) {
    if (!e) return Value::void_();
    if (e->kind == Expr::Kind::Unary && e->text == "&") return raw_get(e->items[0]);
    if (e->kind == Expr::Kind::Unary && e->text == "*") {
        Value pv = eval(e->items[0]);
        if (pv.isObj() && pv.o->type_tag == "Property") return property_get(pv.o);
        return pv;
    }
    if (e->kind == Expr::Kind::Ident) return eval_ident(e->text);
    if (e->kind == Expr::Kind::Member) {
        Value base = eval(e->items[0]);
        if (e->text.empty()) return get_member_index(base, eval(e->items[1]));
        return get_member(base, e->text);
    }
    return eval(e);
}

void Vm::lvalue_set(const ExprPtr& e, Value v) {
    if (!e) return;
    if (e->kind == Expr::Kind::Unary && e->text == "&") {
        raw_set(e->items[0], std::move(v));
        return;
    }
    if (e->kind == Expr::Kind::Unary && e->text == "*") {
        // `*expr = v`：expr 为 Property 闭包时经其 setter/目标成员写入（T_PROPACCESS）
        Value pv = eval(e->items[0]);
        if (pv.isObj() && pv.o->type_tag == "Property") {
            property_set(pv.o, std::move(v));
            return;
        }
        lvalue_set(e->items[0], std::move(v));
        return;
    }
    if (e->kind == Expr::Kind::Ident) {
        assign_var(e->text, std::move(v));
        return;
    }
    if (e->kind == Expr::Kind::Member) {
        Value base = eval(e->items[0]);
        if (e->text.empty()) set_member_index(base, eval(e->items[1]), std::move(v));
        else set_member(base, e->text, std::move(v));
        return;
    }
    throw_error("invalid assignment target");
}

// ---------------- Property 对象（tjs2 属性闭包）辅助 ----------------
namespace {
Value vg_make_property_value(const std::shared_ptr<Object>& owner, const std::string& name,
                             const std::shared_ptr<Function>& getter, const std::shared_ptr<Function>& setter) {
    auto po = std::make_shared<Object>();
    po->cls_name = "Property";
    po->type_tag = "Property";
    po->ref1 = owner;
    po->native_name = name;
    po->prop_getter = getter;
    po->prop_setter = setter;
    return Value::object(po);
}
// 把已存在的成员值包装/返回：函数与已有 Property 直接返回；其它（含 accessor）返回 Property 闭包
Value vg_wrap_raw_member(const std::shared_ptr<Object>& owner, const std::string& name, const Property& p) {
    if (p.kind == Property::Kind::Accessor) return vg_make_property_value(owner, name, p.getter, p.setter);
    if (p.value.isObj() && p.value.o && (p.value.o->func || p.value.o->type_tag == "Property" || p.value.o->type_tag == "Function"))
        return p.value;
    return vg_make_property_value(owner, name, nullptr, nullptr);
}
Value vg_wrap_raw_value(const std::shared_ptr<Object>& owner, const std::string& name, const Value& v) {
    if (v.isObj() && v.o && v.o->func) return v;
    if (v.isObj() && v.o && v.o->type_tag == "Property") return v;
    return vg_make_property_value(owner, name, nullptr, nullptr);
}
}  // namespace

// TJS2 `&lvalue`（TJS_IGNOREPROP）：忽略属性访问器的自动调用，读取成员槽位；
// accessor 成员返回“Property”闭包对象（带 getter/setter 快照），供 `*prop` / `incontextof` /
// `&target[prop] = makeprop(...)` 等 KAG EX 属性注入机制使用。
Value Vm::raw_get(const ExprPtr& t) {
    if (!t) return Value::void_();
    if (t->kind == Expr::Kind::Ident) {
        const std::string& name = t->text;
        if (!frames_.empty()) {
            Frame& f = fr();
            for (auto sc = f.scope; sc; sc = sc->parent) {
                auto it = sc->vars.find(name);
                if (it != sc->vars.end()) return it->second;
            }
            auto o = f.this_obj;
            if (o && o != global) {
                if (o->type_tag == "Dictionary") {
                    auto dit = o->dict.find(name);
                    if (dit != o->dict.end()) return vg_wrap_raw_value(o, name, dit->second);
                } else {
                    auto pit = o->props.find(name);
                    if (pit != o->props.end()) return vg_wrap_raw_member(o, name, pit->second);
                    std::shared_ptr<Object> root = o->is_class ? o : (o->cls ? o->cls->class_obj : nullptr);
                    if (root) {
                        Property* p = nullptr;
                        if (find_class_prop(root, name, &p, nullptr, true) && p) return vg_wrap_raw_member(o, name, *p);
                    }
                }
            }
        }
        auto git = global->props.find(name);
        if (git != global->props.end()) return vg_wrap_raw_member(global, name, git->second);
        return Value::void_();
    }
    if (t->kind == Expr::Kind::Member) {
        Value base = eval(t->items[0]);
        if (!base.isObj() || !base.o) return Value::void_();
        auto& o = base.o;
        if (t->text.empty()) {
            Value idx = eval(t->items[1]);
            if (o->type_tag == "Array" && idx.t == VT::Int) return get_member_index(base, idx);
            std::string name = idx.asString();
            if (o->type_tag == "Dictionary") {
                auto dit = o->dict.find(name);
                if (dit != o->dict.end()) return vg_wrap_raw_value(o, name, dit->second);
                return Value::void_();
            }
            auto pit = o->props.find(name);
            if (pit != o->props.end()) return vg_wrap_raw_member(o, name, pit->second);
            std::shared_ptr<Object> root = o->is_class ? o : (o->cls ? o->cls->class_obj : nullptr);
            if (root) {
                Property* p = nullptr;
                if (find_class_prop(root, name, &p, nullptr, true) && p) return vg_wrap_raw_member(o, name, *p);
            }
            return Value::void_();
        }
        if (o->type_tag == "Dictionary") {
            auto dit = o->dict.find(t->text);
            if (dit != o->dict.end()) return vg_wrap_raw_value(o, t->text, dit->second);
            return Value::void_();
        }
        auto it = o->props.find(t->text);
        if (it != o->props.end()) return vg_wrap_raw_member(o, t->text, it->second);
        std::shared_ptr<Object> root = o->is_class ? o : (o->cls ? o->cls->class_obj : nullptr);
        if (root) {
            Property* p = nullptr;
            if (find_class_prop(root, t->text, &p, nullptr, true) && p) return vg_wrap_raw_member(o, t->text, *p);
        }
        return Value::void_();
    }
    return lvalue_get(t);
}

void Vm::raw_set(const ExprPtr& t, Value v) {
    if (!t) return;
    auto install_accessor = [&](const std::shared_ptr<Object>& o, const std::string& name) {
        Property acc;
        acc.kind = Property::Kind::Accessor;
        acc.getter = v.o->prop_getter;
        acc.setter = v.o->prop_setter;
        acc.value = Value::void_();
        o->props[name] = std::move(acc);
    };
    if (t->kind == Expr::Kind::Ident) {
        const std::string& name = t->text;
        if (!frames_.empty()) {
            Frame& f = fr();
            for (auto sc = f.scope; sc; sc = sc->parent) {
                auto it = sc->vars.find(name);
                if (it != sc->vars.end()) {
                    it->second = std::move(v);
                    return;
                }
            }
            auto o = f.this_obj;
            if (o && o != global) {
                if (o->type_tag == "Dictionary") {
                    if (o->dict.find(name) == o->dict.end()) o->dict_order.push_back(name);
                    o->dict[name] = std::move(v);
                    return;
                }
                if (v.isObj() && v.o->type_tag == "Property") {
                    install_accessor(o, name);
                    return;
                }
                Property np;
                np.kind = Property::Kind::Data;
                np.value = std::move(v);
                bool override_accessor = false;
                auto pit = o->props.find(name);
                if (pit != o->props.end()) {
                    if (pit->second.kind == Property::Kind::Accessor) override_accessor = true;
                } else if (o->cls && o->cls->class_obj) {
                    Property* p = nullptr;
                    if (find_class_prop(o->cls->class_obj, name, &p, nullptr, true) && p &&
                        p->kind == Property::Kind::Accessor)
                        override_accessor = true;
                }
                np.raw_override = override_accessor;
                o->props[name] = std::move(np);
                return;
            }
        }
        auto git = global->props.find(name);
        if (git != global->props.end()) {
            if (v.isObj() && v.o->type_tag == "Property") {
                Property acc;
                acc.kind = Property::Kind::Accessor;
                acc.getter = v.o->prop_getter;
                acc.setter = v.o->prop_setter;
                git->second = std::move(acc);
                return;
            }
            git->second.kind = Property::Kind::Data;
            git->second.getter.reset();
            git->second.setter.reset();
            git->second.raw_override = false;
            git->second.value = std::move(v);
        } else if (v.isObj() && v.o->type_tag == "Property") {
            Value pv = std::move(v);
            install_accessor(global, name);
            (void)pv;
        } else {
            Property np;
            np.kind = Property::Kind::Data;
            np.value = std::move(v);
            global->props[name] = std::move(np);
        }
        return;
    }
    if (t->kind == Expr::Kind::Member) {
        Value base = eval(t->items[0]);
        if (!base.isObj()) return;
        auto& o = base.o;
        std::string name = t->text;
        if (name.empty()) {
            Value idx = eval(t->items[1]);
            if (o->type_tag == "Array" && idx.t == VT::Int) {
                set_member_index(base, idx, std::move(v));
                return;
            }
            name = idx.asString();
        }
        if (o->type_tag == "Dictionary") {
            if (o->dict.find(name) == o->dict.end()) o->dict_order.push_back(name);
            o->dict[name] = std::move(v);
            return;
        }
        if (v.isObj() && v.o->type_tag == "Property") {
            install_accessor(o, name);
            return;
        }
        auto it = o->props.find(name);
        if (it != o->props.end() && it->second.kind == Property::Kind::Accessor) {
            Property np;
            np.kind = Property::Kind::Data;
            np.value = std::move(v);
            np.raw_override = true;
            o->props[name] = std::move(np);
            return;
        }
        bool class_accessor = false;
        if (it == o->props.end() && !o->is_class && o->cls && o->cls->class_obj) {
            Property* p = nullptr;
            if (find_class_prop(o->cls->class_obj, name, &p, nullptr, true) && p &&
                p->kind == Property::Kind::Accessor)
                class_accessor = true;
        }
        if (class_accessor) {
            Property np;
            np.kind = Property::Kind::Data;
            np.value = std::move(v);
            np.raw_override = true;
            o->props[name] = std::move(np);
            return;
        }
        set_member(base, name, std::move(v));
        return;
    }
    lvalue_set(t, std::move(v));
}

Value Vm::property_get(const std::shared_ptr<Object>& po) {
    auto target = po->ref2 ? po->ref2 : po->ref1;
    Value tv = target ? Value::object(target) : Value::object(global);
    if (po->prop_getter) return call(po->prop_getter, tv, {});
    if (!target || po->native_name.empty()) return Value::void_();
    const std::string& name = po->native_name;
    if (target->type_tag == "Dictionary") {
        auto it = target->dict.find(name);
        return it != target->dict.end() ? it->second : Value::void_();
    }
    auto it = target->props.find(name);
    if (it != target->props.end()) {
        if (it->second.kind == Property::Kind::Accessor) {
            if (it->second.getter) return call(it->second.getter, tv, {});
            return it->second.value;
        }
        Value v = it->second.value;
        if (v.isObj() && v.o && v.o->type_tag == "Property") return property_get(v.o);
        return v;
    }
    std::shared_ptr<Object> root = target->is_class ? target : (target->cls ? target->cls->class_obj : nullptr);
    if (root) {
        Property* p = nullptr;
        if (find_class_prop(root, name, &p, nullptr, true) && p) {
            if (p->kind == Property::Kind::Accessor) {
                if (p->getter) return call(p->getter, tv, {});
                return p->value;
            }
            return p->value;
        }
    }
    return Value::void_();
}

void Vm::property_set(const std::shared_ptr<Object>& po, Value v) {
    auto target = po->ref2 ? po->ref2 : po->ref1;
    Value tv = target ? Value::object(target) : Value::object(global);
    if (po->prop_setter) {
        call(po->prop_setter, tv, {std::move(v)});
        return;
    }
    if (!target || po->native_name.empty()) return;
    const std::string& name = po->native_name;
    if (target->type_tag == "Dictionary") {
        if (target->dict.find(name) == target->dict.end()) target->dict_order.push_back(name);
        target->dict[name] = std::move(v);
        return;
    }
    set_member(Value::object(target), name, std::move(v));
}

Value Vm::eval_assign(const ExprPtr& e) {
    const ExprPtr& lhs = e->items[0];
    const std::string& op = e->text;
    if (op == "=") {
        Value v = eval(e->items[1]);
        lvalue_set(lhs, v);
        return v;
    }
    Value cur = lvalue_get(lhs);
    Value rhs = eval(e->items[1]);
    // 复用二元运算
    std::string bop = op.substr(0, op.size() - 1);
    // 构造临时表达式求值
    auto tmp = std::make_shared<Expr>();
    tmp->kind = Expr::Kind::Binary;
    tmp->text = bop;
    tmp->line = e->line;
    tmp->items.push_back(std::make_shared<Expr>());
    tmp->items[0]->kind = Expr::Kind::Null;  // 占位
    // 直接计算
    Value res;
    if (bop == "+") {
        if (cur.t == VT::String || rhs.t == VT::String) res = Value::str(cur.asString() + rhs.asString());
        else if (cur.t == VT::Int && rhs.t == VT::Int) res = Value::integer(cur.i + rhs.i);
        else res = Value::real(cur.asReal() + rhs.asReal());
    } else if (bop == "-") {
        if (cur.t == VT::Int && rhs.t == VT::Int) res = Value::integer(cur.i - rhs.i);
        else res = Value::real(cur.asReal() - rhs.asReal());
    } else if (bop == "*") {
        if (cur.t == VT::Int && rhs.t == VT::Int) res = Value::integer(cur.i * rhs.i);
        else res = Value::real(cur.asReal() * rhs.asReal());
    } else if (bop == "/") {
        double a = cur.asReal(), d = rhs.asReal();
        if (d == 0.0) {
            if (a == 0.0) res = Value::real(std::numeric_limits<double>::quiet_NaN());
            else res = Value::real(a > 0 ? std::numeric_limits<double>::infinity() : -std::numeric_limits<double>::infinity());
        } else {
            res = Value::real(a / d);
        }
    } else if (bop == "\\") {
        int64_t d = rhs.asInt();
        if (d == 0) throw_error("divide by zero");
        res = Value::integer(cur.asInt() / d);
    } else if (bop == "%") {
        int64_t d = rhs.asInt();
        if (d == 0) throw_error("divide by zero");
        res = Value::integer(cur.asInt() % d);
    } else if (bop == "&") res = Value::integer(cur.asInt() & rhs.asInt());
    else if (bop == "&&") res = Value::integer((cur.truthy() && rhs.truthy()) ? 1 : 0);
    else if (bop == "||") res = Value::integer((cur.truthy() || rhs.truthy()) ? 1 : 0);
    else if (bop == "|") res = Value::integer(cur.asInt() | rhs.asInt());
    else if (bop == "^") res = Value::integer(cur.asInt() ^ rhs.asInt());
    else if (bop == "<<") res = Value::integer((int64_t)((uint64_t)cur.asInt() << (rhs.asInt() & 63)));
    else if (bop == ">>") res = Value::integer(cur.asInt() >> (rhs.asInt() & 63));
    else if (bop == ">>>") res = Value::integer((int64_t)((uint64_t)cur.asInt() >> (rhs.asInt() & 63)));
    else throw_error("unsupported assign op " + op);
    lvalue_set(lhs, res);
    return res;
}

bool Vm::value_equal(const Value& a, const Value& b, bool strict) {
    if (strict) {
        if (a.t == VT::Int && b.t == VT::Int) return a.i == b.i;
        if (a.t == VT::Real && b.t == VT::Real) return a.r == b.r;
        if (a.t != b.t) {
            // TJS2: integer/real 相等比较允许混合
            if (a.isNum() && b.isNum()) return a.asReal() == b.asReal();
            return false;
        }
        switch (a.t) {
            case VT::Void: return true;
            case VT::String: case VT::Octet: return a.s == b.s;
            case VT::Object: return a.o == b.o;
            default: return true;
        }
    }
    // 宽松比较（TJS2 NormalCompare，对齐 krkr2 tjsVariant.cpp）
    if (a.t == VT::Object || b.t == VT::Object) return a.t == VT::Object && b.t == VT::Object && a.o == b.o;
    if (a.t == VT::String || b.t == VT::String) return a.asString() == b.asString();
    if (a.t == VT::Void) {
        switch (b.t) {
            case VT::Int: return b.i == 0;
            case VT::Real: return b.r == 0;
            case VT::Void: return true;
            default: return false;
        }
    }
    if (b.t == VT::Void) {
        switch (a.t) {
            case VT::Int: return a.i == 0;
            case VT::Real: return a.r == 0;
            default: return false;
        }
    }
    return a.asReal() == b.asReal();
}

Value Vm::eval_binary(const ExprPtr& e) {
    const std::string& op = e->text;
    if (op == "instanceof") {
        Value l = eval(e->items[0]);
        Value r = eval(e->items[1]);
        return Value::integer(is_instance_of(l, r) ? 1 : 0);
    }
    if (op == "in") {
        Value l = eval(e->items[0]);
        Value r = eval(e->items[1]);
        if (r.isObj() && r.o->type_tag == "Dictionary") return Value::integer(r.o->dict.count(l.asString()) ? 1 : 0);
        if (r.isObj() && r.o->type_tag == "Array") {
            int64_t i = l.asInt();
            return Value::integer(i >= 0 && (size_t)i < r.o->arr.size() ? 1 : 0);
        }
        if (r.isObj()) return Value::integer(r.o->props.count(l.asString()) ? 1 : 0);
        return Value::integer(0);
    }
    Value l = eval(e->items[0]);
    Value r = eval(e->items[1]);
    if (op == ",") return r;  // 逗号表达式
    if (op == "+") {
        if (l.t == VT::String || r.t == VT::String) return Value::str(l.asString() + r.asString());
        if (l.t == VT::Int && r.t == VT::Int) return Value::integer(l.i + r.i);
        return Value::real(l.asReal() + r.asReal());
    }
    if (op == "-") {
        if (l.t == VT::Int && r.t == VT::Int) return Value::integer(l.i - r.i);
        return Value::real(l.asReal() - r.asReal());
    }
    if (op == "*") {
        if (l.t == VT::Int && r.t == VT::Int) return Value::integer(l.i * r.i);
        return Value::real(l.asReal() * r.asReal());
    }
    if (op == "/") {
        // TJS2: '/' 始终是实数除法，除零得到 ±inf / NaN 而不抛异常（与 krkr2 tjsVariant operator/ 一致）
        double a = l.asReal(), b = r.asReal();
        if (b == 0.0) {
            if (a == 0.0) return Value::real(std::numeric_limits<double>::quiet_NaN());
            return Value::real(a > 0 ? std::numeric_limits<double>::infinity() : -std::numeric_limits<double>::infinity());
        }
        return Value::real(a / b);
    }
    if (op == "\\") {
        int64_t d = r.asInt();
        if (d == 0) throw_error("divide by zero");
        return Value::integer(l.asInt() / d);
    }
    if (op == "%") {
        int64_t d = r.asInt();
        if (d == 0) throw_error("divide by zero");
        return Value::integer(l.asInt() % d);
    }
    if (op == "&") return Value::integer(l.asInt() & r.asInt());
    if (op == "|") return Value::integer(l.asInt() | r.asInt());
    if (op == "^") return Value::integer(l.asInt() ^ r.asInt());
    if (op == "<<") return Value::integer((int64_t)((uint64_t)l.asInt() << (r.asInt() & 63)));
    if (op == ">>") return Value::integer(l.asInt() >> (r.asInt() & 63));
    if (op == ">>>") return Value::integer((int64_t)((uint64_t)l.asInt() >> (r.asInt() & 63)));
    if (op == "==") return Value::integer(value_equal(l, r, false) ? 1 : 0);
    if (op == "!=") return Value::integer(value_equal(l, r, false) ? 0 : 1);
    if (op == "===") return Value::integer(value_equal(l, r, true) ? 1 : 0);
    if (op == "!==") return Value::integer(value_equal(l, r, true) ? 0 : 1);
    if (op == "<" || op == ">" || op == "<=" || op == ">=") {
        int cmp;
        if (l.t == VT::String && r.t == VT::String) {
            int c = l.s.compare(r.s);
            cmp = c < 0 ? -1 : (c > 0 ? 1 : 0);
        } else {
            double a = l.asReal(), b = r.asReal();
            cmp = a < b ? -1 : (a > b ? 1 : 0);
        }
        if (op == "<") return Value::integer(cmp < 0 ? 1 : 0);
        if (op == ">") return Value::integer(cmp > 0 ? 1 : 0);
        if (op == "<=") return Value::integer(cmp <= 0 ? 1 : 0);
        return Value::integer(cmp >= 0 ? 1 : 0);
    }
    throw_error("unsupported binary op " + op);
    return Value::void_();
}

Value Vm::eval_unary(const ExprPtr& e) {
    const std::string& op = e->text;
    if (op == "invalidate") {
        const ExprPtr& t = e->items[0];
        if (std::getenv("VG_TRACE_ASSIGN")) std::fprintf(stderr, "[invalidate] %s\n", t ? t->text.c_str() : "(null)");
        Value v = lvalue_get(t);
        if (v.isObj() && v.o->cls) {
            bool found = false;
            Value fin;
            if (instance_get(v.o, "finalize", &fin, &found) && fin.isObj() && fin.o->func) {
                try {
                    call(fin.o->func, v, {});
                } catch (ThrowSignal&) {
                }
            }
        }
        if (t->kind == Expr::Kind::Ident || t->kind == Expr::Kind::Member) {
            try {
                lvalue_set(t, Value::void_());
            } catch (ThrowSignal&) {
            }
        }
        return Value::void_();
    }
    if (op == "&") return raw_get(e->items[0]);
    if (op == "*") {
        Value pv = eval(e->items[0]);
        if (pv.isObj() && pv.o->type_tag == "Property") return property_get(pv.o);
        return pv;
    }
    Value v = eval(e->items[0]);
    if (op == "!") return Value::integer(v.truthy() ? 0 : 1);
    if (op == "~") return Value::integer(~v.asInt());
    if (op == "-") {
        if (v.t == VT::Int) return Value::integer(-v.i);
        return Value::real(-v.asReal());
    }
    if (op == "+") {
        if (v.t == VT::Int) return v;
        if (v.t == VT::Real) return v;
        if (v.t == VT::String) return Value::real(v.asReal());
        return Value::integer(v.asInt());
    }
    if (op == "#") {
        // TJS2 CharacterCodeOf：字符串首字符的 Unicode 码点（空串为 0）
        const std::string& s = v.asString();
        if (s.empty()) return Value::integer(0);
        unsigned char c = (unsigned char)s[0];
        uint32_t cp = c;
        if (c >= 0xF0 && s.size() >= 4)
            cp = ((uint32_t)(c & 0x07) << 18) | ((uint32_t)(s[1] & 0x3F) << 12) | ((uint32_t)(s[2] & 0x3F) << 6) | (uint32_t)(s[3] & 0x3F);
        else if (c >= 0xE0 && s.size() >= 3)
            cp = ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)(s[1] & 0x3F) << 6) | (uint32_t)(s[2] & 0x3F);
        else if (c >= 0xC0 && s.size() >= 2)
            cp = ((uint32_t)(c & 0x1F) << 6) | (uint32_t)(s[1] & 0x3F);
        return Value::integer((int64_t)cp);
    }
    if (op == "$") {
        // TJS2 CharacterCodeFrom：码点转单字符串
        uint32_t cp = (uint32_t)v.asInt();
        std::string out;
        if (cp < 0x80) out.push_back((char)cp);
        else if (cp < 0x800) { out.push_back((char)(0xC0 | (cp >> 6))); out.push_back((char)(0x80 | (cp & 0x3F))); }
        else if (cp < 0x10000) { out.push_back((char)(0xE0 | (cp >> 12))); out.push_back((char)(0x80 | ((cp >> 6) & 0x3F))); out.push_back((char)(0x80 | (cp & 0x3F))); }
        else { out.push_back((char)(0xF0 | (cp >> 18))); out.push_back((char)(0x80 | ((cp >> 12) & 0x3F))); out.push_back((char)(0x80 | ((cp >> 6) & 0x3F))); out.push_back((char)(0x80 | (cp & 0x3F))); }
        return Value::str(out);
    }
    if (op == "++" || op == "--") {
        Value nv;
        if (op == "++") {
            if (v.t == VT::Int) nv = Value::integer(v.i + 1);
            else if (v.t == VT::Real) nv = Value::real(v.r + 1.0);
            else if (v.t == VT::String) nv = Value::real(v.asReal() + 1.0);
            else nv = Value::integer(1);
        } else {
            if (v.t == VT::Int) nv = Value::integer(v.i - 1);
            else if (v.t == VT::Real) nv = Value::real(v.r - 1.0);
            else if (v.t == VT::String) nv = Value::real(v.asReal() - 1.0);
            else nv = Value::integer(-1);
        }
        lvalue_set(e->items[0], nv);
        return nv;
    }
    return v;
}

// 求值调用实参：支持 `...`（当前函数全部实参）、`Spread`（expr* 数组展开）、普通表达式与空槽
void Vm::eval_arg_list(const ExprPtr& e, size_t first, std::vector<Value>& args) {
    for (size_t i = first; i < e->items.size(); ++i) {
        const ExprPtr& a = e->items[i];
        if (!a) continue;
        if (a->kind == Expr::Kind::Omit) {
            if (!frames_.empty())
                for (auto& v : fr().args) args.push_back(v);
        } else if (a->kind == Expr::Kind::Spread) {
            if (a->items.empty()) {
                // 裸 `*` 实参：展开当前函数的未命名实参（命名参数之后；无裸 `*` 形参时即全部实参）
                if (!frames_.empty())
                    for (size_t k = fr().unnamed_args_base; k < fr().args.size(); ++k) args.push_back(fr().args[k]);
                continue;
            }
            Value v = eval(a->items[0]);
            if (v.isObj() && v.o->type_tag == "Array") {
                for (auto& el : v.o->arr) args.push_back(el);
            } else if (v.isObj() && v.o->type_tag == "Dictionary") {
                for (auto& k : v.o->dict_order) {
                    auto it = v.o->dict.find(k);
                    args.push_back(Value::str(k));
                    args.push_back(it != v.o->dict.end() ? it->second : Value::void_());
                }
            } else if (!v.isVoid()) {
                args.push_back(v);
            }
        } else {
            args.push_back(eval(a));
        }
    }
}

Value Vm::eval_call(const ExprPtr& e) {
    if (!frames_.empty()) fr().cur_line = e->line;
    const ExprPtr& callee = e->items[0];
    Value thisval;
    std::shared_ptr<Function> fn;
    if (callee->kind == Expr::Kind::Member) {
        Value base = eval(callee->items[0]);
        if (base.isObj() && base.o->type_tag == "Super") {
            bool missing = false;
            std::string mname = callee->text;
            if (mname.empty()) mname = eval(callee->items[1]).asString();  // super[expr](...) 下标形式
            Value mv = make_super_member(base.o, mname, &missing);
            thisval = Value::object(base.o->ref2);
            if (mv.isObj() && mv.o->func) fn = mv.o->func;
            else if (mv.isObj() && mv.o->native) fn = nullptr;
            else throw_error("super member not callable: " + mname);
            if (!fn && mv.isObj() && mv.o->native) {
                // 原生函数
                std::vector<Value> args;
                eval_arg_list(e, 1, args);
                return mv.o->native(*this, thisval, args);
            }
        } else {
            Value mv;
            bool missing = false;
            if (callee->text.empty()) {
                Value idx = eval(callee->items[1]);
                mv = get_member_index(base, idx);
            } else {
                mv = get_member(base, callee->text, &missing);
            }
            thisval = base;
            if (mv.isObj() && mv.o->func) {
                fn = mv.o->func;
                if (fn->is_native && base.isObj() && base.o->is_class && !frames_.empty() &&
                    is_instance_of(Value::object(fr().this_obj), base))
                    thisval = Value::object(fr().this_obj);
                else if (!fn->is_native && base.isObj() && base.o->is_class && !fn->bound_this) {
                    // 类对象上的脚本方法调用：this = 调用点 this（顶层为 global）
                    thisval = (!frames_.empty() && fr().this_obj) ? Value::object(fr().this_obj) : Value::object(global);
                }
            } else if (mv.isObj() && mv.o->native) {
                std::vector<Value> args;
                eval_arg_list(e, 1, args);
                return mv.o->native(*this, thisval, args);
            } else {
                // 宿主对象原生方法回调：obj->native(vm, this, args)，args[0] 特殊？不采用。
                std::string bi = type_of(base);
                if (base.isObj() && base.o) bi += ":" + base.o->cls_name + "/" + base.o->type_tag;
                throw_error("member not callable: " + callee->text + " on " + bi + " line=" + std::to_string(e->line));
            }
        }
    } else {
        Value cv = eval(callee);
        if (cv.isObj() && cv.o->func) fn = cv.o->func;
        else if (cv.isObj() && cv.o->native) {
            std::vector<Value> args;
            eval_arg_list(e, 1, args);
            // A bare/global call is not a method call: `this` is the global object.
            // (Member-bound functions carry fn->bound_this, which call() prefers.)
            return cv.o->native(*this, Value::object(global), args);
        } else {
            std::string cn = callee->kind == Expr::Kind::Ident ? callee->text
                              : callee->kind == Expr::Kind::Member ? ("member:" + callee->text)
                                                                   : std::string("expr");
            throw_error("not callable: " + cn + " type=" + type_of(cv) + " line=" + std::to_string(e->line));
        }
        // TJS2: calling a plain function by bare name or through a variable uses the
        // global object as `this`; method calls resolve through bind_member (bound_this).
        thisval = Value::object(global);
    }
    std::vector<Value> args;
    eval_arg_list(e, 1, args);
    return call(fn, thisval, std::move(args));
}

Value Vm::eval_new(const ExprPtr& e) {
    Value cv = eval(e->items[0]);
    std::vector<Value> args;
    eval_arg_list(e, 1, args);
    if (cv.isObj() && cv.o->is_class) return Value::object(make_instance(cv.o, std::move(args)));
    if (cv.isObj() && cv.o->type_tag == "Function" && cv.o->func) {
        auto obj = make_object();
        call(cv.o->func, Value::object(obj), std::move(args));
        return Value::object(obj);
    }
    if (cv.isObj() && cv.o->native) {
        auto obj = make_object(cv.o->cls_name);
        obj->native = cv.o->native;
        cv.o->native(*this, Value::object(obj), args);
        return Value::object(obj);
    }
    throw_error("new: not a class (callee kind=" + std::to_string((int)e->items[0]->kind) + " text=" + e->items[0]->text + ")");
    return Value::void_();
}

bool Vm::is_instance_of(const Value& v, const Value& cls) {
    if (!v.isObj()) return false;
    std::string want;
    std::shared_ptr<Object> want_cls;
    if (cls.t == VT::String) {
        want = cls.s;
    } else if (cls.isObj()) {
        if (cls.o->is_class) want_cls = cls.o;
        else want = cls.o->cls_name;
    } else return false;
    auto& o = v.o;
    if (!o->cls) {
        if (!want.empty()) return o->cls_name == want || o->type_tag == want;
        return false;
    }
    auto chain = class_chain(o->cls->class_obj);
    for (auto& c : chain) {
        if (want_cls && c == want_cls) return true;
        if (!want.empty() && c->cls_name == want) return true;
        if (!want.empty() && c->cls && c->cls->name == want) return true;
    }
    if (!want.empty() && o->cls->name == want) return true;
    return false;
}

std::shared_ptr<Object> Vm::make_instance(const std::shared_ptr<Object>& cls_obj, std::vector<Value> args) {
    if (std::getenv("VG_TRACE_NEW")) {
        std::fprintf(stderr, "[new] %s frames=%zu depth=%d\n", cls_obj ? cls_obj->cls_name.c_str() : "(null)",
                     frames_.size(), call_depth);
        std::fflush(stderr);
    }
    auto inst = make_object(cls_obj->cls_name);
    inst->cls = cls_obj->cls;
    auto chain = class_chain(cls_obj);
    // 成员变量：基类先、派生后；同一类内按声明顺序初始化（TJS2 语义：后面的初始化表达式可引用前面已初始化的成员，
    // 如 MessageFrame.tjs 的 `var BASE_Y = 498; var NAME_MSG_Y = BASE_Y - 16;`；按 map 字典序遍历会得到 void）。
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        auto& c = *it;
        if (!c->cls) continue;
        for (const auto& name : c->cls->var_order) {
            auto pv = c->props.find(name);
            if (pv == c->props.end()) continue;
            const Property& src = pv->second;
            if (c->cls->statics.count(name)) continue;
            if (src.kind == Property::Kind::Accessor) continue;
            if (src.value.isObj() && src.value.o->type_tag == "Function") continue;
            Property np;
            np.kind = Property::Kind::Data;
            auto vi = c->cls->var_inits.find(name);
            if (vi != c->cls->var_inits.end() && vi->second) {
                if (std::getenv("VG_TRACE_NEW")) {
                    std::fprintf(stderr, "[newinit] %s.%s kind=%d line=%d\n", cls_obj->cls_name.c_str(),
                                 name.c_str(), (int)vi->second->kind, vi->second->line);
                    std::fflush(stderr);
                }
                // Instance member initializer: evaluated per instance with `this` = inst.
                np.value = eval_with_this(vi->second, inst);
            } else {
                np.value = src.value;
            }
            inst->props[name] = np;
        }
        // 兼容：未经 var_order 登记的变量（如脚本层动态往类对象上挂的数据成员）仍按原逻辑复制。
        if (c->cls->var_order.empty()) {
            for (auto& kv : c->props) {
                if (c->cls->statics.count(kv.first)) continue;
                if (kv.second.kind == Property::Kind::Accessor) continue;
                if (kv.second.value.isObj() && kv.second.value.o->type_tag == "Function") continue;
                if (inst->props.count(kv.first)) continue;
                Property np;
                np.kind = Property::Kind::Data;
                np.value = kv.second.value;
                inst->props[kv.first] = np;
            }
        }
    }
    // 构造函数：与类同名的方法（沿继承链查找；找不到则用基类同名构造函数）
    std::shared_ptr<Function> ctor;
    for (auto& c : chain) {
        auto it = c->props.find(cls_obj->cls_name);
        if (it != c->props.end() && it->second.kind == Property::Kind::Data && it->second.value.isObj() &&
            it->second.value.o->func) {
            ctor = it->second.value.o->func;
            break;
        }
    }
    if (!ctor) {
        for (auto& c : chain) {
            if (c == cls_obj) continue;
            auto it = c->props.find(c->cls_name);
            if (it != c->props.end() && it->second.kind == Property::Kind::Data && it->second.value.isObj() &&
                it->second.value.o->func) {
                ctor = it->second.value.o->func;
                break;
            }
        }
    }
    if (ctor) call(ctor, Value::object(inst), std::move(args));
    return inst;
}

// ============================================================ 语句执行

void Vm::exec_body(const std::vector<StmtPtr>& body) {
    for (auto& s : body) exec(s);
}

void Vm::exec_class(const StmtPtr& s) {
    auto cls_obj = make_object(s->name);
    cls_obj->is_class = true;
    cls_obj->cls_name = s->name;
    auto cd = std::make_shared<ClassDef>();
    cd->name = s->name;
    cd->class_obj = cls_obj;
    cls_obj->cls = cd;
    for (auto& be : s->bases) {
        Value bv = eval(be);
        if (bv.isObj() && bv.o->is_class) cd->bases.push_back(bv.o);
        else cd->pending_bases.push_back(be);  // 基类此时未定义：延迟解析（见 resolve_pending_bases）
    }
    // class 体在类对象上下文中执行
    std::shared_ptr<Object> saved_this;
    bool pushed = false;
    if (frames_.empty()) {
        Frame f;
        f.scope = std::make_shared<Scope>();
        f.this_obj = cls_obj;
        frames_.push_back(std::move(f));
        pushed = true;
    } else {
        saved_this = fr().this_obj;
        fr().this_obj = cls_obj;
    }
    {
    struct Restore {
        Vm* vm;
        std::shared_ptr<Object> saved;
        bool pushed;
        ~Restore() {
            if (pushed) vm->frames_.pop_back();
            else vm->fr().this_obj = saved;
        }
    } restore{this, saved_this, pushed};

    for (auto& m : s->members) {
        if (m.kind == ClassMember::Kind::Var) {
            // TJS2: static member initializers run at class definition time; instance member
            // initializers are evaluated per instance when the object is constructed (with
            // `this` bound to the new instance). Deferring them also avoids evaluating e.g.
            // ChkGlobalFlagOn() inside ConfigWindow.tjs before sysReg exists.
            Value v = (m.is_static && m.init) ? eval(m.init) : Value::void_();
            Property p;
            p.kind = Property::Kind::Data;
            p.value = v;
            cls_obj->props[m.name] = p;
            if (m.is_static) {
                cd->statics[m.name] = true;
            } else {
                cd->var_order.push_back(m.name);
                if (m.init) cd->var_inits[m.name] = m.init;
            }
        } else if (m.kind == ClassMember::Kind::Function) {
            auto fn = std::make_shared<Function>();
            fn->name = m.name;
            fn->params = m.params;
            fn->defaults = m.param_defaults;
            fn->body = m.body;
            fn->owner_class = cls_obj;
            if (!frames_.empty()) fn->closure = fr().scope;
            Property p;
            p.kind = Property::Kind::Data;
            p.value = make_function_value(fn);
            cls_obj->props[m.name] = p;
            if (m.is_static) cd->statics[m.name] = true;
        } else if (m.kind == ClassMember::Kind::Property) {
            Property acc;
            acc.kind = Property::Kind::Accessor;
            if (m.has_getter) {
                auto gf = std::make_shared<Function>();
                gf->name = m.name + ".getter";
                gf->body = m.getter_body;
                gf->owner_class = cls_obj;
                if (!frames_.empty()) gf->closure = fr().scope;
                acc.getter = gf;
            }
            if (m.has_setter) {
                auto sf = std::make_shared<Function>();
                sf->name = m.name + ".setter";
                if (!m.setter_param.empty()) sf->params.push_back(m.setter_param);
                sf->body = m.setter_body;
                sf->owner_class = cls_obj;
                if (!frames_.empty()) sf->closure = fr().scope;
                acc.setter = sf;
            }
            if (m.init) acc.value = eval(m.init);
            if (m.is_static) {
                cls_obj->props[m.name] = acc;
                cd->statics[m.name] = true;
            } else {
                cd->accessors[m.name] = acc;
            }
        } else {
            for (auto& st : m.body) exec(st);
        }
    }
    }
    assign_var(s->name, Value::object(cls_obj));
}

std::string Vm::stack_trace() const {
    std::string out;
    for (size_t i = frames_.size(); i-- > 0;) {
        const Frame& f = frames_[i];
        out += "  #" + std::to_string(frames_.size() - 1 - i) + " " + (f.fn_name.empty() ? "<top>" : f.fn_name) +
               " @ line " + std::to_string(f.cur_line) + "\n";
    }
    return out;
}

void Vm::exec(const StmtPtr& s) {
    if (!s) return;
    if (!frames_.empty()) fr().cur_line = s->line;
    switch (s->kind) {
        case Stmt::Kind::Block: exec_body(s->body); break;
        case Stmt::Kind::Empty: break;
        case Stmt::Kind::Expr: eval(s->expr); break;
        case Stmt::Kind::VarDecl: {
            for (auto& d : s->decls) {
                Value v;
                if (d.second) v = eval(d.second);
                if (!frames_.empty() && !fr().is_script_top) {
                    fr().scope->vars[d.first] = v;
                } else {
                    assign_var(d.first, v);
                }
            }
            break;
        }
        case Stmt::Kind::If: {
            if (eval(s->expr).truthy()) exec_body(s->body);
            else exec_body(s->body2);
            break;
        }
        case Stmt::Kind::While: {
            while (eval(s->expr).truthy()) {
                try {
                    exec_body(s->body);
                } catch (BreakSignal&) {
                    break;
                } catch (ContinueSignal&) {
                    continue;
                }
            }
            break;
        }
        case Stmt::Kind::DoWhile: {
            do {
                try {
                    exec_body(s->body);
                } catch (BreakSignal&) {
                    break;
                } catch (ContinueSignal&) {
                    continue;
                }
            } while (eval(s->expr).truthy());
            break;
        }
        case Stmt::Kind::For: {
            bool var_init = !s->body.empty() && s->body[0]->kind == Stmt::Kind::VarDecl;
            if (var_init) {
                exec(s->body[0]);
            } else if (s->expr) {
                eval(s->expr);
            }
            const ExprPtr& cond = var_init ? s->expr : s->expr2;
            const ExprPtr& step = var_init ? s->expr2 : s->expr3;
            const StmtPtr& loop_body = s->body.back();
            for (;;) {
                if (cond && !eval(cond).truthy()) break;
                try {
                    exec(loop_body);
                } catch (BreakSignal&) {
                    break;
                } catch (ContinueSignal&) {
                }
                if (step) eval(step);
            }
            break;
        }
        case Stmt::Kind::ForIn: {
            Value obj = eval(s->expr);
            std::vector<Value> keys;
            if (obj.isObj()) {
                auto& o = obj.o;
                if (o->type_tag == "Array") {
                    for (size_t i = 0; i < o->arr.size(); ++i) keys.push_back(Value::integer((int64_t)i));
                } else if (o->type_tag == "Dictionary") {
                    for (auto& k : o->dict_order) keys.push_back(Value::str(k));
                } else {
                    for (auto& kv : o->props) keys.push_back(Value::str(kv.first));
                    if (o->cls && o->cls->class_obj) {
                        for (auto& c : class_chain(o->cls->class_obj))
                            for (auto& kv : c->props) keys.push_back(Value::str(kv.first));
                    }
                }
            }
            for (auto& k : keys) {
                assign_var(s->name, k);
                try {
                    exec_body(s->body);
                } catch (BreakSignal&) {
                    break;
                } catch (ContinueSignal&) {
                    continue;
                }
            }
            break;
        }
        case Stmt::Kind::Switch: {
            Value v = eval(s->expr);
            int match = -1;
            int def = -1;
            for (size_t i = 0; i < s->cases.size(); ++i) {
                if (s->cases[i].is_default) {
                    def = (int)i;
                    continue;
                }
                if (match < 0 && value_equal(v, eval(s->cases[i].value), false)) match = (int)i;
            }
            if (match < 0) match = def;
            if (match < 0) break;
            try {
                for (size_t i = (size_t)match; i < s->cases.size(); ++i) {
                    for (auto& st : s->cases[i].stmts) exec(st);
                }
            } catch (BreakSignal&) {
            }
            break;
        }
        case Stmt::Kind::Break: throw BreakSignal{};
        case Stmt::Kind::Continue: throw ContinueSignal{};
        case Stmt::Kind::Return: {
            Value v;
            if (s->expr) v = eval(s->expr);
            throw ReturnSignal{v};
        }
        case Stmt::Kind::Throw: {
            Value v = eval(s->expr);
            if (std::getenv("VG_TRACE_TJS_THROW")) {
                std::string msg = v.asString();
                if (v.isObj()) {
                    Value m = get_property(v, "message");
                    if (!m.isVoid()) msg = m.asString();
                }
                std::fprintf(stderr, "[tjs throw stmt] %s\n%s", msg.c_str(), stack_trace().c_str());
            }
            throw ThrowSignal{v};
        }
        case Stmt::Kind::Try: {
            bool caught = false;
            try {
                exec_body(s->body);
            } catch (ThrowSignal& ts) {
                if (!s->body3.empty()) {
                    if (!s->name.empty()) {
                        if (!frames_.empty()) fr().scope->vars[s->name] = ts.v;
                    }
                    try {
                        exec_body(s->body3);
                    } catch (...) {
                        if (!s->body2.empty()) exec_body(s->body2);
                        throw;
                    }
                    caught = true;
                } else {
                    if (!s->body2.empty()) exec_body(s->body2);
                    throw;
                }
            } catch (...) {
                if (!s->body2.empty()) exec_body(s->body2);
                throw;
            }
            if (!s->body2.empty()) exec_body(s->body2);
            (void)caught;
            break;
        }
        case Stmt::Kind::FuncDecl: {
            auto fn = std::make_shared<Function>();
            fn->name = s->name;
            fn->params = s->params;
            fn->defaults = s->param_defaults;
            fn->body = s->body;
            if (!frames_.empty()) {
                fn->closure = fr().scope;
                fn->owner_class = fr().cur_class_obj;
            }
            Value fv = make_function_value(fn);
            if (!frames_.empty() && !fr().is_script_top) fr().scope->vars[s->name] = fv;
            else assign_var(s->name, fv);
            break;
        }
        case Stmt::Kind::ClassDecl: exec_class(s); break;
        case Stmt::Kind::With: {
            Value obj = eval(s->expr);
            if (!frames_.empty() && obj.isObj()) {
                fr().with_objs.push_back(obj.o);
                try {
                    exec_body(s->body);
                } catch (...) {
                    fr().with_objs.pop_back();
                    throw;
                }
                fr().with_objs.pop_back();
            } else {
                exec_body(s->body);
            }
            break;
        }
        case Stmt::Kind::PropertyDecl: {
            if (s->members.empty()) break;
            const ClassMember& m = s->members[0];
            Property acc;
            acc.kind = Property::Kind::Accessor;
            if (m.has_getter) {
                auto gf = std::make_shared<Function>();
                gf->name = s->name + ".getter";
                gf->body = m.getter_body;
                if (!frames_.empty()) {
                    gf->closure = fr().scope;
                    gf->owner_class = fr().cur_class_obj;
                }
                acc.getter = gf;
            }
            if (m.has_setter) {
                auto sf = std::make_shared<Function>();
                sf->name = s->name + ".setter";
                if (!m.setter_param.empty()) sf->params.push_back(m.setter_param);
                sf->body = m.setter_body;
                if (!frames_.empty()) {
                    sf->closure = fr().scope;
                    sf->owner_class = fr().cur_class_obj;
                }
                acc.setter = sf;
            }
            if (m.init) acc.value = eval(m.init);
            auto target = resolve_context();
            if (target->cls) {
                target->cls->accessors[s->name] = acc;
            } else {
                target->props[s->name] = acc;
            }
            break;
        }
    }
}

Value Vm::eval_script_body(const std::vector<StmtPtr>& body) {
    Value ret;
    try {
        exec_body(body);
    } catch (ReturnSignal& r) {
        ret = r.v;
    } catch (BreakSignal&) {
    } catch (ContinueSignal&) {
    }
    return ret;
}

Value Vm::eval_script(const std::string& utf8_src, const std::string& name) {
    Script sc;
    try {
        sc = parse_script(utf8_src);
    } catch (const TjsError& e) {
        last_error = name + " line " + std::to_string(e.line) + ": " + e.message;
        auto obj = make_object("Exception");
        Property p;
        p.kind = Property::Kind::Data;
        p.value = Value::str(last_error);
        obj->props["message"] = p;
        return Value::object(obj);
    }
    Frame f;
    f.scope = std::make_shared<Scope>();
    f.this_obj = global;
    f.is_script_top = true;
    frames_.push_back(std::move(f));
    Value r;
    try {
        r = eval_script_body(sc.body);
    } catch (ThrowSignal& ts) {
        frames_.pop_back();
        last_error = ts.v.asString();
        if (ts.v.isObj()) {
            bool found = false;
            Value m;
            if (instance_get(ts.v.o, "message", &m, &found) && !m.isVoid()) last_error = m.asString();
        }
        throw;
    } catch (...) {
        frames_.pop_back();
        throw;
    }
    frames_.pop_back();
    return r;
}

Value Vm::eval_expr_in(const std::string& code, const std::shared_ptr<Object>& this_obj) {
    ExprPtr e;
    try {
        e = parse_expression(code);
    } catch (const TjsError& te) {
        throw_error("expr error: " + te.message + " in '" + code + "'");
        return Value::void_();
    }
    return eval_with_this(e, this_obj);
}

std::string Vm::interpolate_string(const std::string& text) {
    std::string out;
    out.reserve(text.size() + 16);
    for (size_t i = 0; i < text.size();) {
        if (text[i] == '$' && i + 1 < text.size() && text[i + 1] == '{') {
            size_t j = i + 2;
            int depth = 1;
            bool in_str = false;
            char q = 0;
            while (j < text.size() && depth > 0) {
                char c = text[j];
                if (in_str) {
                    if (c == '\\' && j + 1 < text.size()) { j += 2; continue; }
                    if (c == q) in_str = false;
                } else if (c == '"' || c == '\'') {
                    in_str = true;
                    q = c;
                } else if (c == '{') {
                    ++depth;
                } else if (c == '}') {
                    --depth;
                }
                ++j;
            }
            std::string expr = text.substr(i + 2, (j > i + 2 ? j - 1 : i + 2) - (i + 2));
            try {
                out += eval_eval_string(expr).asString();
            } catch (ThrowSignal&) {
                throw;
            }
            i = j;
            continue;
        }
        out.push_back(text[i]);
        ++i;
    }
    return out;
}

Value Vm::eval_eval_string(const std::string& code) {
    // 空串/纯空白 → void
    bool non_ws = false;
    for (char c : code) if (!std::isspace((unsigned char)c)) { non_ws = true; break; }
    if (!non_ws) return Value::void_();
    std::shared_ptr<Object> ctx_this = (!frames_.empty() && fr().this_obj) ? fr().this_obj : global;
    std::shared_ptr<Object> saved_ctx_class = frames_.empty() ? nullptr : fr().cur_class_obj;
    // 优先级 1：单表达式（如 @"function(*) { ... }"）
    try {
        ExprPtr e = parse_expression(code);
        return eval_with_this(e, ctx_this);
    } catch (const TjsError&) {
        // 落到脚本模式
    }
    Script sc;
    try {
        sc = parse_script(code);
    } catch (const TjsError& te) {
        throw_error(std::string("eval: line ") + std::to_string(te.line) + ": " + te.message);
        return Value::void_();
    }
    Frame f;
    f.scope = std::make_shared<Scope>();
    f.this_obj = ctx_this;
    f.is_script_top = true;
    f.cur_class_obj = saved_ctx_class;
    frames_.push_back(std::move(f));
    Value ret;
    bool have = false;
    try {
        for (auto& s : sc.body) {
            if (!s) continue;
            if (s->kind == Stmt::Kind::Expr) {
                ret = eval(s->expr);
                have = true;
            } else {
                exec(s);
            }
        }
    } catch (...) {
        frames_.pop_back();
        throw;
    }
    frames_.pop_back();
    return have ? ret : Value::void_();
}

Value Vm::eval_file(const std::string& path) {
    std::vector<uint8_t> raw;
    if (!read_file_utf8(path, raw)) {
        last_error = "cannot read " + path;
        return Value::void_();
    }
    std::string src = decode_script_text(raw);
    return eval_script(src, path);
}

// ============================================================ 内建对象

// （内建实现在文件后半部分）
#include "tjs2_builtins.inc"

}  // namespace tjs2
}  // namespace vgemu
