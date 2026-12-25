// VGEmu core — TJS2 脚本运行时（AST 解释器）
// 说明：KiriKiri 的脚本语言是 TJS2。本模块在 tjs2.h 的词法/语法分析之上实现解释执行：
//   - 值模型（void / integer / real / string / octet / object）
//   - 对象/类/多继承/属性访问器/方法/静态成员/构造函数（与类同名的方法）
//   - 函数与闭包、incontextof 绑定、with、super、. 上下文成员、... 省略实参
//   - 内建对象：Array、Dictionary、String 方法、Math、Date、RegExp（std::regex 近似）、Exception
//   - 原生扩展接口：C++ 注册全局函数/类（供 KrkrEngine 实现 Kirikiri2 原生类）
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "vgemu/tjs2.h"

namespace vgemu {
namespace tjs2 {

struct Object;
struct Function;
struct Scope;
struct ClassDef;
class Vm;

enum class VT { Void, Int, Real, String, Octet, Object };

struct Value {
    VT t = VT::Void;
    int64_t i = 0;
    double r = 0.0;
    std::string s;  // String / Octet
    std::shared_ptr<Object> o;

    static Value void_() { return Value(); }
    static Value integer(int64_t v) {
        Value x;
        x.t = VT::Int;
        x.i = v;
        return x;
    }
    static Value real(double v) {
        Value x;
        x.t = VT::Real;
        x.r = v;
        return x;
    }
    static Value str(std::string v) {
        Value x;
        x.t = VT::String;
        x.s = std::move(v);
        return x;
    }
    static Value octet(std::string v) {
        Value x;
        x.t = VT::Octet;
        x.s = std::move(v);
        return x;
    }
    static Value object(std::shared_ptr<Object> obj) {
        Value x;
        x.t = VT::Object;
        x.o = std::move(obj);
        return x;
    }
    bool isVoid() const { return t == VT::Void; }
    bool isObj() const { return t == VT::Object && o != nullptr; }
    bool isNum() const { return t == VT::Int || t == VT::Real; }
    bool truthy() const;
    int64_t asInt() const;
    double asReal() const;
    std::string asString() const;  // TJS2 字符串化
};

using NativeFn = std::function<Value(Vm&, const Value& thisval, std::vector<Value>& args)>;

struct Property {
    enum class Kind { Data, Accessor } kind = Kind::Data;
    Value value;
    std::shared_ptr<Function> getter, setter;
    bool raw_override = false;  // `&name = v`（TJS_IGNOREPROP）写入的实例数据，优先于类 accessor
};

struct Function {
    std::string name;
    std::vector<std::string> params;
    std::vector<ExprPtr> defaults;
    std::vector<StmtPtr> body;
    std::shared_ptr<Scope> closure;
    std::shared_ptr<Object> bound_this;   // incontextof 绑定对象
    std::shared_ptr<Object> owner_class;  // 定义时所属类对象（super 解析）
    bool is_native = false;
    NativeFn native;
};

struct Object {
    std::string cls_name;     // 类名（实例/类对象/内建类型名）
    std::string type_tag;     // 内建类型标签：Array/Dictionary/Function/RegExp/Date/Exception/Super...
    std::map<std::string, Property> props;
    bool is_class = false;    // 此对象是类对象
    std::shared_ptr<ClassDef> cls;  // 实例所属类
    std::vector<Value> arr;         // Array
    std::map<std::string, Value> dict;  // Dictionary
    std::vector<std::string> dict_order;
    std::shared_ptr<Function> func;     // type_tag == "Function"
    NativeFn native;                    // 宿主原生对象回调（可选）
    std::string native_name;
    // RegExp
    std::string regex_src, regex_flags;
    // Date
    double date_ms = 0;
    // Math.RandomGenerator 状态（xorshift64*）
    uint64_t rng_state = 0;
    // 宿主对象句柄（KrkrEngine 的 Layer/Window 等）
    intptr_t host_id = 0;
    std::shared_ptr<Object> ref1, ref2;  // 通用辅助引用（super 代理：ref1=当前类对象，ref2=this）
    // Property 对象（type_tag=="Property"）：`&obj.member` / `&ident` 原始读取得到的属性闭包。
    // ref1=存储所属对象；ref2=incontextof 绑定的 objthis（空则用 ref1）；native_name=成员名；
    // prop_getter/prop_setter=accessor 快照（无快照时按 native_name 读写数据成员）。
    std::shared_ptr<Function> prop_getter, prop_setter;
};

struct Scope {
    std::map<std::string, Value> vars;
    std::shared_ptr<Scope> parent;
};

struct ClassDef {
    std::string name;
    std::shared_ptr<Object> class_obj;
    std::vector<std::shared_ptr<Object>> bases;  // 基类（类对象）
    std::map<std::string, ExprPtr> var_inits;    // 实例变量初始化表达式
    std::vector<std::string> var_order;          // 实例变量声明顺序（TJS2 按声明顺序求值初始化表达式）
    std::map<std::string, Property> accessors;   // 实例属性访问器
    std::map<std::string, bool> statics;         // 静态成员名集合
    std::vector<ExprPtr> pending_bases;          // 类定义时基类尚未定义（延迟到首次需要继承链时再解析）
};

// 执行控制流信号（内部用 C++ 异常实现）
struct ThrowSignal {
    Value v;
};
struct ReturnSignal {
    Value v;
};
struct BreakSignal {};
struct ContinueSignal {};

class Vm {
public:
    Vm();
    ~Vm();

    // 执行脚本源码 / 文件
    Value eval_script(const std::string& utf8_src, const std::string& name = "<script>");
    Value eval_file(const std::string& path);
    // 在指定对象的上下文中求值一个表达式（KAG 的 exp="..." / 属性实体 &expr）
    Value eval_expr_in(const std::string& code, const std::shared_ptr<Object>& this_obj);
    // TJS2 `expr!`（VM_EVAL）：把字符串作为表达式/脚本在当前 this 上下文求值并返回结果值
    Value eval_eval_string(const std::string& code);
    // TJS2 插值字符串 @"...${expr}..." 展开
    std::string interpolate_string(const std::string& text);

    // 调用函数（脚本函数或原生函数）
    Value call(const std::shared_ptr<Function>& fn, const Value& thisval, std::vector<Value> args);

    // 全局对象访问
    std::shared_ptr<Object> global;
    void set_global(const std::string& name, Value v);
    Value get_global(const std::string& name);
    bool has_global(const std::string& name) const;

    // 抛出 TJS 异常（供原生扩展使用）
    void raise(const std::string& msg) { throw_error(msg); }

    // 原生扩展辅助
    Value new_instance(const std::shared_ptr<Object>& cls_obj, std::vector<Value> args) {
        return Value::object(make_instance(cls_obj, std::move(args)));
    }
    std::shared_ptr<Object> make_object(const std::string& cls_name = "");
    std::shared_ptr<Object> make_array();
    std::shared_ptr<Object> make_dict();
    std::shared_ptr<Function> make_native(const std::string& name, NativeFn fn);
    Value make_native_value(const std::string& name, NativeFn fn);
    void define_native_method(const std::shared_ptr<Object>& obj, const std::string& name, NativeFn fn);
    // 原生类注册：类对象带构造函数（native ctor）与静态/实例方法
    std::shared_ptr<Object> define_native_class(const std::string& name, NativeFn ctor = nullptr);

    std::string last_error;  // 最近一次异常信息（未捕获）
    std::string stack_trace() const;  // 当前 TJS2 调用栈（调试用）
    int call_depth = 0;
    void* userdata = nullptr;  // 宿主指针（KrkrHost）
    // 成员写入观察钩子（KrkrHost 用于跟踪脚本对 layer.visible 的显式赋值；只在 set_member 入口调用一次）
    std::function<void(Object*, const std::string&)> prop_write_hook;

    // 供宿主/内建模块访问内部工具
    Value get_property(const Value& obj, const std::string& name);
    void set_property(const Value& obj, const std::string& name, Value v);
    Value call_method(const Value& obj, const std::string& name, std::vector<Value> args);
    std::string type_of(const Value& v, bool missing = false);

private:
    struct Frame {
        std::shared_ptr<Scope> scope;
        std::shared_ptr<Object> this_obj;
        std::vector<Value> args;                       // 当前函数实参（... 用）
        size_t unnamed_args_base = 0;                  // 裸 `*` 展开起点：命名参数之后（function f(a, *)）
        std::shared_ptr<Object> cur_class_obj;         // 当前方法所属类对象（super 用）
        std::vector<std::shared_ptr<Object>> with_objs;
        bool is_script_top = false;                    // 顶层脚本帧（var/function 定义到全局对象）
        std::string fn_name;                           // 当前函数名（调试用）
        int cur_line = 0;                              // 当前执行行号（调试用）
    };
    std::vector<Frame> frames_;
    Frame& fr() { return frames_.back(); }

    // 求值
    Value eval(const ExprPtr& e);
    Value eval_ident(const std::string& name, bool* found = nullptr);
    Value eval_member(const ExprPtr& e, bool* missing = nullptr);
    Value eval_call(const ExprPtr& e);
    Value eval_new(const ExprPtr& e);
    Value eval_assign(const ExprPtr& e);
    Value eval_binary(const ExprPtr& e);
    Value eval_unary(const ExprPtr& e);
    Value eval_func_expr(const ExprPtr& e);
    Value eval_regex_literal(const ExprPtr& e);

    // 执行语句（返回是否有返回值之类由信号异常处理）
    void exec(const StmtPtr& s);
    void exec_body(const std::vector<StmtPtr>& body);
    void exec_class(const StmtPtr& s);

    // 成员/变量工具
    bool lookup_var(const std::string& name, Value* out);
    void assign_var(const std::string& name, Value v);
    std::shared_ptr<Object> resolve_context();  // . 运算符：with 对象 → this → global
    bool class_lookup(const std::shared_ptr<Object>& cls_obj, const std::string& name, Value* out, bool* found);
    bool instance_get(const std::shared_ptr<Object>& inst, const std::string& name, Value* out, bool* found);
    bool instance_set(const std::shared_ptr<Object>& inst, const std::string& name, Value v);
    std::shared_ptr<Object> make_instance(const std::shared_ptr<Object>& cls_obj, std::vector<Value> args);
    Value make_super_proxy();

    // 成员访问 / 运算辅助
    Value get_member(const Value& base, const std::string& name, bool* missing = nullptr);
    Value get_member_index(const Value& base, const Value& idx);
    void set_member(const Value& base, const std::string& name, Value v);
    void set_member_index(const Value& base, const Value& idx, Value v);
    bool is_instance_of(const Value& v, const Value& cls);
    bool value_equal(const Value& a, const Value& b, bool strict);
    std::vector<std::shared_ptr<Object>> class_chain(const std::shared_ptr<Object>& cls);
    bool resolve_pending_bases(const std::shared_ptr<Object>& cls_obj);
    bool resolving_bases_ = false;
    bool find_class_prop(const std::shared_ptr<Object>& cls, const std::string& name, Property** out,
                         std::shared_ptr<Object>* owner, bool include_self);
    Value make_function_value(const std::shared_ptr<Function>& fn);
    Value bind_member(Value v, const Value& thisv);
    Value lvalue_get(const ExprPtr& e);
    void lvalue_set(const ExprPtr& e, Value v);
    Value raw_get(const ExprPtr& t);             // `&lvalue` 读取：忽略属性访问器
    void raw_set(const ExprPtr& t, Value v);     // `&lvalue = v` 写入：忽略属性访问器
    Value property_get(const std::shared_ptr<Object>& po);       // `*prop` 读取属性闭包
    void property_set(const std::shared_ptr<Object>& po, Value v);  // `*prop = v` 写入属性闭包
    Value eval_with_this(const ExprPtr& e, const std::shared_ptr<Object>& this_obj);
    Value eval_script_body(const std::vector<StmtPtr>& body);
    Value call_value(const Value& callee, const std::vector<ExprPtr>& arg_exprs, size_t first_arg);
    // 求值调用实参列表（e->items[first..]）：支持 ... 省略实参、Spread（expr*）数组展开、空槽
    void eval_arg_list(const ExprPtr& e, size_t first, std::vector<Value>& args);
    Value make_super_member(const std::shared_ptr<Object>& proxy, const std::string& name, bool* missing);

    // 内建对象表
    std::shared_ptr<Object> array_methods_, dict_methods_, string_methods_, math_obj_, date_methods_,
        regexp_methods_, exception_class_, function_methods_, array_class_, dict_class_;
    void init_builtins();
    void throw_error(const std::string& msg);
    void register_array_methods();
    void register_string_methods();
    void register_dict_methods();
    void register_math();
    void register_random_generator();
    void register_regexp();
    void register_date();
    void register_exception();
    void register_globals();
};

// 供内建模块使用的字符串/数值转换工具
std::string tjs_number_to_string(double v);
std::string tjs_format(const std::string& fmt, const std::vector<Value>& args);

}  // namespace tjs2
}  // namespace vgemu
