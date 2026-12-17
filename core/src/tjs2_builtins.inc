// TJS2 内建对象（被 tjs2_vm.cpp 末尾 #include）
// 注意：本文件位于 namespace vgemu::tjs2 内部，可直接访问 Vm 私有成员。

static std::shared_ptr<std::regex> tjs_compile_regex(const std::string& src, const std::string& flags) {
    auto f = std::regex::ECMAScript;
    if (flags.find('i') != std::string::npos) f |= std::regex::icase;
    if (flags.find('m') != std::string::npos) f |= std::regex_constants::multiline;
    try {
        return std::make_shared<std::regex>(src, f);
    } catch (...) {
        return nullptr;
    }
}

std::string tjs_format(const std::string& fmt, const std::vector<Value>& args) {
    // 极简 sprintf：%d %i %u %x %X %f %s %c %%
    std::string out;
    size_t ai = 0;
    for (size_t i = 0; i < fmt.size(); ++i) {
        if (fmt[i] != '%' || i + 1 >= fmt.size()) {
            out.push_back(fmt[i]);
            continue;
        }
        size_t j = i + 1;
        // 跳过标志/宽度/精度
        while (j < fmt.size() && (std::isdigit((unsigned char)fmt[j]) || fmt[j] == '-' || fmt[j] == '+' ||
                                  fmt[j] == '.' || fmt[j] == ' ' || fmt[j] == '#' || fmt[j] == '0'))
            ++j;
        if (j >= fmt.size()) break;
        char c = fmt[j];
        Value v = ai < args.size() ? args[ai++] : Value::void_();
        char buf[128];
        switch (c) {
            case 'd':
            case 'i': std::snprintf(buf, sizeof buf, "%lld", (long long)v.asInt()); out += buf; break;
            case 'u': std::snprintf(buf, sizeof buf, "%llu", (unsigned long long)v.asInt()); out += buf; break;
            case 'x': std::snprintf(buf, sizeof buf, "%llx", (unsigned long long)v.asInt()); out += buf; break;
            case 'X': std::snprintf(buf, sizeof buf, "%llX", (unsigned long long)v.asInt()); out += buf; break;
            case 'f': std::snprintf(buf, sizeof buf, "%f", v.asReal()); out += buf; break;
            case 's': out += v.asString(); break;
            case 'c': out.push_back((char)v.asInt()); break;
            case '%': out.push_back('%'); break;
            default: out.push_back('%'); out.push_back(c); break;
        }
        i = j;
    }
    return out;
}

void Vm::init_builtins() {
    array_methods_ = make_object("ArrayMethods");
    dict_methods_ = make_object("DictionaryMethods");
    string_methods_ = make_object("StringMethods");
    math_obj_ = make_object("Math");
    date_methods_ = make_object("DateMethods");
    regexp_methods_ = make_object("RegExpMethods");
    function_methods_ = make_object("FunctionMethods");
    register_array_methods();
    register_string_methods();
    register_dict_methods();
    register_math();
    register_regexp();
    register_date();
    register_exception();
    register_globals();
}

// ---------------------------------------------------------------- Array 方法

void Vm::register_array_methods() {
    define_native_method(array_methods_, "add", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (!tv.isObj() || tv.o->type_tag != "Array") return Value::void_();
        tv.o->arr.push_back(args.size() > 0 ? args[0] : Value::void_());
        return Value::integer((int64_t)tv.o->arr.size());
    });
    define_native_method(array_methods_, "insert", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (!tv.isObj() || tv.o->type_tag != "Array") return Value::void_();
        Value v = args.size() > 0 ? args[0] : Value::void_();
        int64_t idx = args.size() > 1 ? args[1].asInt() : (int64_t)tv.o->arr.size();
        if (idx < 0) idx = 0;
        if ((size_t)idx > tv.o->arr.size()) idx = (int64_t)tv.o->arr.size();
        tv.o->arr.insert(tv.o->arr.begin() + idx, v);
        return Value::void_();
    });
    define_native_method(array_methods_, "erase", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (!tv.isObj() || tv.o->type_tag != "Array" || args.empty()) return Value::void_();
        int64_t idx = args[0].asInt();
        if (idx >= 0 && (size_t)idx < tv.o->arr.size()) tv.o->arr.erase(tv.o->arr.begin() + idx);
        return Value::void_();
    });
    define_native_method(array_methods_, "remove", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (!tv.isObj() || tv.o->type_tag != "Array" || args.empty()) return Value::void_();
        bool all = args.size() > 1 && args[1].truthy();
        for (size_t i = 0; i < tv.o->arr.size();) {
            if (vm.value_equal(tv.o->arr[i], args[0], false)) {
                tv.o->arr.erase(tv.o->arr.begin() + i);
                if (!all) break;
            } else ++i;
        }
        return Value::void_();
    });
    define_native_method(array_methods_, "clear", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (tv.isObj() && tv.o->type_tag == "Array") tv.o->arr.clear();
        return Value::void_();
    });
    define_native_method(array_methods_, "reverse", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (tv.isObj() && tv.o->type_tag == "Array") std::reverse(tv.o->arr.begin(), tv.o->arr.end());
        return Value::void_();
    });
    define_native_method(array_methods_, "find", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (!tv.isObj() || tv.o->type_tag != "Array" || args.empty()) return Value::integer(-1);
        for (size_t i = 0; i < tv.o->arr.size(); ++i)
            if (vm.value_equal(tv.o->arr[i], args[0], false)) return Value::integer((int64_t)i);
        return Value::integer(-1);
    });
    define_native_method(array_methods_, "join", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (!tv.isObj() || tv.o->type_tag != "Array") return Value::str("");
        std::string sep = args.empty() ? "," : args[0].asString();
        std::string out;
        for (size_t i = 0; i < tv.o->arr.size(); ++i) {
            if (i) out += sep;
            out += tv.o->arr[i].asString();
        }
        return Value::str(out);
    });
    define_native_method(array_methods_, "sort", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (!tv.isObj() || tv.o->type_tag != "Array") return Value::void_();
        auto& a = tv.o->arr;
        std::shared_ptr<Function> cmpfn;
        if (!args.empty() && args[0].isObj() && args[0].o->func) cmpfn = args[0].o->func;
        if (cmpfn) {
            std::stable_sort(a.begin(), a.end(), [&](const Value& x, const Value& y) {
                auto f = cmpfn;
                Value r = vm.call(f, Value::object(vm.global), {x, y});
                return r.asReal() < 0;
            });
        } else {
            std::stable_sort(a.begin(), a.end(), [](const Value& x, const Value& y) {
                if (x.isNum() || y.isNum()) return x.asReal() < y.asReal();
                if (x.t == VT::String && y.t == VT::String) {
                    // 尝试数值比较
                    const std::string& xs = x.s;
                    const std::string& ys = y.s;
                    char* ex = nullptr;
                    char* ey = nullptr;
                    double xv = std::strtod(xs.c_str(), &ex);
                    double yv = std::strtod(ys.c_str(), &ey);
                    bool xnum = ex && *ex == 0 && !xs.empty();
                    bool ynum = ey && *ey == 0 && !ys.empty();
                    if (xnum && ynum) return xv < yv;
                    return xs < ys;
                }
                return x.asReal() < y.asReal();
            });
        }
        return Value::void_();
    });
    define_native_method(array_methods_, "split", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (!tv.isObj() || tv.o->type_tag != "Array") return Value::void_();
        if (args.size() < 2) return Value::void_();
        auto& out = tv.o->arr;
        out.clear();
        std::string str = args[1].asString();
        bool purgeempty = args.size() >= 4 && !args[3].isVoid() && args[3].truthy();
        if (args[0].isObj() && args[0].o->type_tag == "RegExp") {
            auto re = tjs_compile_regex(args[0].o->regex_src, args[0].o->regex_flags);
            if (!re) return Value::void_();
            size_t last = 0;
            auto begin = std::sregex_iterator(str.begin(), str.end(), *re);
            auto end = std::sregex_iterator();
            for (auto it = begin; it != end; ++it) {
                size_t pos = (size_t)it->position();
                size_t len = (size_t)it->length();
                if (len == 0) continue;
                std::string tok = str.substr(last, pos - last);
                if (!purgeempty || !tok.empty()) out.push_back(Value::str(tok));
                last = pos + len;
            }
            std::string tok = str.substr(last);
            if (!purgeempty || !tok.empty()) out.push_back(Value::str(tok));
            return Value::object(tv.o);
        }
        std::string delim = args[0].asString();
        size_t start = 0;
        for (size_t i = 0; i <= str.size(); ++i) {
            if (i == str.size() || delim.find(str[i]) != std::string::npos) {
                std::string tok = str.substr(start, i - start);
                if (!purgeempty || !tok.empty()) out.push_back(Value::str(tok));
                start = i + 1;
            }
        }
        return Value::object(tv.o);
    });
    define_native_method(array_methods_, "each", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (!tv.isObj() || tv.o->type_tag != "Array" || args.empty()) return Value::void_();
        if (!(args[0].isObj() && args[0].o->func)) return Value::void_();
        auto fn = args[0].o->func;
        auto snapshot = tv.o->arr;
        for (size_t i = 0; i < snapshot.size(); ++i) {
            vm.call(fn, Value::object(vm.global), {snapshot[i], Value::integer((int64_t)i)});
        }
        return Value::void_();
    });
    define_native_method(array_methods_, "map", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        auto res = vm.make_array();
        if (!tv.isObj() || tv.o->type_tag != "Array" || args.empty()) return Value::object(res);
        if (!(args[0].isObj() && args[0].o->func)) return Value::object(res);
        auto fn = args[0].o->func;
        auto snapshot = tv.o->arr;
        for (size_t i = 0; i < snapshot.size(); ++i) {
            res->arr.push_back(vm.call(fn, Value::object(vm.global), {snapshot[i], Value::integer((int64_t)i)}));
        }
        return Value::object(res);
    });
}

// ---------------------------------------------------------------- Dictionary 方法

void Vm::register_dict_methods() {
    define_native_method(dict_methods_, "clear", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (tv.isObj() && tv.o->type_tag == "Dictionary") {
            tv.o->dict.clear();
            tv.o->dict_order.clear();
        }
        return Value::void_();
    });
    define_native_method(dict_methods_, "erase", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (tv.isObj() && tv.o->type_tag == "Dictionary" && !args.empty()) {
            std::string k = args[0].asString();
            tv.o->dict.erase(k);
            tv.o->dict_order.erase(std::remove(tv.o->dict_order.begin(), tv.o->dict_order.end(), k),
                                   tv.o->dict_order.end());
        }
        return Value::void_();
    });
    define_native_method(dict_methods_, "assign", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (tv.isObj() && tv.o->type_tag == "Dictionary" && !args.empty() && args[0].isObj() &&
            args[0].o->type_tag == "Dictionary") {
            for (auto& k : args[0].o->dict_order) {
                if (tv.o->dict.find(k) == tv.o->dict.end()) tv.o->dict_order.push_back(k);
                tv.o->dict[k] = args[0].o->dict[k];
            }
        }
        return Value::void_();
    });
}

// ---------------------------------------------------------------- String 方法

static std::string regex_replace_impl(const std::string& s, const std::shared_ptr<std::regex>& re,
                                      const std::string& repl, bool global) {
    std::string out;
    size_t last = 0;
    auto begin = std::sregex_iterator(s.begin(), s.end(), *re);
    auto end = std::sregex_iterator();
    bool any = false;
    for (auto it = begin; it != end; ++it) {
        any = true;
        const std::smatch& m = *it;
        size_t pos = (size_t)m.position();
        out += s.substr(last, pos - last);
        // 替换串：$0/$& 整个匹配，$1..$9 分组
        for (size_t i = 0; i < repl.size(); ++i) {
            if (repl[i] == '$' && i + 1 < repl.size()) {
                char c = repl[i + 1];
                if (c >= '0' && c <= '9') {
                    int gi = c - '0';
                    if (gi == 0) out += m.str(0);
                    else if ((size_t)gi < m.size()) out += m.str((size_t)gi);
                    ++i;
                    continue;
                }
                if (c == '&') {
                    out += m.str(0);
                    ++i;
                    continue;
                }
            }
            out.push_back(repl[i]);
        }
        last = pos + (size_t)m.length();
        if (!global) break;
    }
    if (!any) return s;
    out += s.substr(last);
    return out;
}

void Vm::register_string_methods() {
    define_native_method(string_methods_, "substring", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (tv.t != VT::String) return Value::str("");
        size_t n = utf8_len(tv.s);
        int64_t start = args.size() > 0 ? args[0].asInt() : 0;
        int64_t end = args.size() > 1 && !args[1].isVoid() ? args[1].asInt() : (int64_t)n;
        if (start < 0) start = 0;
        if (end < 0) end = 0;
        if ((size_t)start > n) start = (int64_t)n;
        if ((size_t)end > n) end = (int64_t)n;
        if (end < start) end = start;
        return Value::str(utf8_substr(tv.s, (size_t)start, (size_t)end));
    });
    define_native_method(string_methods_, "substr", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (tv.t != VT::String) return Value::str("");
        size_t n = utf8_len(tv.s);
        int64_t start = args.size() > 0 ? args[0].asInt() : 0;
        if (start < 0) start = (int64_t)n + start;
        if (start < 0) start = 0;
        if ((size_t)start > n) start = (int64_t)n;
        int64_t len = args.size() > 1 && !args[1].isVoid() ? args[1].asInt() : (int64_t)n - start;
        if (len < 0) len = 0;
        int64_t end = start + len;
        if ((size_t)end > n) end = (int64_t)n;
        return Value::str(utf8_substr(tv.s, (size_t)start, (size_t)end));
    });
    define_native_method(string_methods_, "charAt", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (tv.t != VT::String) return Value::str("");
        int64_t i = args.empty() ? 0 : args[0].asInt();
        size_t n = utf8_len(tv.s);
        if (i < 0 || (size_t)i >= n) return Value::str("");
        return Value::str(utf8_substr(tv.s, (size_t)i, (size_t)i + 1));
    });
    define_native_method(string_methods_, "indexOf", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (tv.t != VT::String || args.empty()) return Value::integer(-1);
        std::string sub = args[0].asString();
        size_t from = args.size() > 1 ? (size_t)std::max<int64_t>(0, args[1].asInt()) : 0;
        // 按字节找，返回字符索引
        size_t p = tv.s.find(sub, from);
        if (p == std::string::npos) return Value::integer(-1);
        return Value::integer((int64_t)utf8_len(tv.s.substr(0, p)));
    });
    define_native_method(string_methods_, "lastIndexOf", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (tv.t != VT::String || args.empty()) return Value::integer(-1);
        std::string sub = args[0].asString();
        size_t p = tv.s.rfind(sub);
        if (p == std::string::npos) return Value::integer(-1);
        return Value::integer((int64_t)utf8_len(tv.s.substr(0, p)));
    });
    define_native_method(string_methods_, "toLowerCase", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (tv.t != VT::String) return Value::str("");
        std::string s = tv.s;
        for (auto& c : s)
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        return Value::str(s);
    });
    define_native_method(string_methods_, "toUpperCase", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (tv.t != VT::String) return Value::str("");
        std::string s = tv.s;
        for (auto& c : s)
            if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        return Value::str(s);
    });
    define_native_method(string_methods_, "trim", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (tv.t != VT::String) return Value::str("");
        const std::string& s = tv.s;
        size_t a = 0, b = s.size();
        while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
        while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
        return Value::str(s.substr(a, b - a));
    });
    define_native_method(string_methods_, "replace", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (tv.t != VT::String || args.size() < 2) return tv;
        std::string s = tv.s;
        std::string repl = args[1].isObj() ? "" : args[1].asString();
        if (args[0].isObj() && args[0].o->type_tag == "RegExp") {
            auto re = tjs_compile_regex(args[0].o->regex_src, args[0].o->regex_flags);
            if (!re) return Value::str(s);
            bool global = args[0].o->regex_flags.find('g') != std::string::npos;
            if (args[1].isObj() && args[1].o->func) {
                // 回调形式
                auto fn = args[1].o->func;
                std::string out;
                size_t last = 0;
                auto begin = std::sregex_iterator(s.begin(), s.end(), *re);
                auto end = std::sregex_iterator();
                bool any = false;
                for (auto it = begin; it != end; ++it) {
                    any = true;
                    const std::smatch& m = *it;
                    out += s.substr(last, (size_t)m.position() - last);
                    std::vector<Value> cargs;
                    cargs.push_back(Value::str(m.str(0)));
                    for (size_t g = 1; g < m.size(); ++g) cargs.push_back(m[g].matched ? Value::str(m[g].str()) : Value::void_());
                    out += vm.call(fn, Value::object(vm.global), cargs).asString();
                    last = (size_t)m.position() + (size_t)m.length();
                    if (!global) break;
                }
                if (!any) return Value::str(s);
                out += s.substr(last);
                return Value::str(out);
            }
            return Value::str(regex_replace_impl(s, re, repl, global));
        }
        // 普通字符串替换（替换第一个）
        std::string pat = args[0].asString();
        size_t p = s.find(pat);
        if (p != std::string::npos) s.replace(p, pat.size(), repl);
        return Value::str(s);
    });
    define_native_method(string_methods_, "split", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        auto res = vm.make_array();
        if (tv.t != VT::String) return Value::object(res);
        std::string delim = args.empty() ? "" : args[0].asString();
        const std::string& s = tv.s;
        if (delim.empty()) {
            res->arr.push_back(Value::str(s));
            return Value::object(res);
        }
        size_t start = 0;
        for (;;) {
            size_t p = s.find(delim, start);
            if (p == std::string::npos) {
                res->arr.push_back(Value::str(s.substr(start)));
                break;
            }
            res->arr.push_back(Value::str(s.substr(start, p - start)));
            start = p + delim.size();
        }
        return Value::object(res);
    });
    define_native_method(string_methods_, "sprintf", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        return Value::str(tjs_format(tv.asString(), args));
    });
    define_native_method(string_methods_, "match", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        auto res = vm.make_array();
        if (tv.t != VT::String || args.empty()) return Value::object(res);
        std::string src, flags;
        if (args[0].isObj() && args[0].o->type_tag == "RegExp") {
            src = args[0].o->regex_src;
            flags = args[0].o->regex_flags;
        } else {
            src = args[0].asString();
        }
        auto re = tjs_compile_regex(src, flags);
        if (!re) return Value::object(res);
        bool global = flags.find('g') != std::string::npos;
        auto begin = std::sregex_iterator(tv.s.begin(), tv.s.end(), *re);
        auto end = std::sregex_iterator();
        for (auto it = begin; it != end; ++it) {
            if (global) res->arr.push_back(Value::str((*it).str(0)));
            else {
                for (size_t g = 0; g < it->size(); ++g)
                    res->arr.push_back((*it)[g].matched ? Value::str((*it)[g].str()) : Value::void_());
                break;
            }
        }
        return Value::object(res);
    });
}

// ---------------------------------------------------------------- Math

void Vm::register_math() {
    auto setm = [&](const std::string& n, double v) {
        Property p;
        p.kind = Property::Kind::Data;
        p.value = Value::real(v);
        math_obj_->props[n] = p;
    };
    setm("PI", 3.14159265358979323846);
    setm("E", 2.7182818284590452354);
    setm("LN2", 0.69314718055994530942);
    setm("LN10", 2.30258509299404568402);
    setm("SQRT2", 1.41421356237309504880);
    define_native_method(math_obj_, "random", [](Vm& vm, const Value&, std::vector<Value>&) {
        return Value::real((double)std::rand() / ((double)RAND_MAX + 1.0));
    });
    define_native_method(math_obj_, "floor", [](Vm& vm, const Value&, std::vector<Value>& a) {
        return Value::integer((int64_t)std::floor(a.empty() ? 0.0 : a[0].asReal()));
    });
    define_native_method(math_obj_, "ceil", [](Vm& vm, const Value&, std::vector<Value>& a) {
        return Value::integer((int64_t)std::ceil(a.empty() ? 0.0 : a[0].asReal()));
    });
    define_native_method(math_obj_, "round", [](Vm& vm, const Value&, std::vector<Value>& a) {
        return Value::integer((int64_t)std::floor((a.empty() ? 0.0 : a[0].asReal()) + 0.5));
    });
    define_native_method(math_obj_, "abs", [](Vm& vm, const Value&, std::vector<Value>& a) {
        if (a.empty()) return Value::integer(0);
        if (a[0].t == VT::Int) return Value::integer(a[0].i < 0 ? -a[0].i : a[0].i);
        return Value::real(std::fabs(a[0].asReal()));
    });
    define_native_method(math_obj_, "max", [](Vm& vm, const Value&, std::vector<Value>& a) {
        if (a.empty()) return Value::void_();
        Value best = a[0];
        for (size_t i = 1; i < a.size(); ++i)
            if (a[i].asReal() > best.asReal()) best = a[i];
        return best;
    });
    define_native_method(math_obj_, "min", [](Vm& vm, const Value&, std::vector<Value>& a) {
        if (a.empty()) return Value::void_();
        Value best = a[0];
        for (size_t i = 1; i < a.size(); ++i)
            if (a[i].asReal() < best.asReal()) best = a[i];
        return best;
    });
    define_native_method(math_obj_, "pow", [](Vm& vm, const Value&, std::vector<Value>& a) {
        return Value::real(std::pow(a.size() > 0 ? a[0].asReal() : 0.0, a.size() > 1 ? a[1].asReal() : 0.0));
    });
    define_native_method(math_obj_, "sqrt", [](Vm& vm, const Value&, std::vector<Value>& a) {
        return Value::real(std::sqrt(a.empty() ? 0.0 : a[0].asReal()));
    });
    define_native_method(math_obj_, "sin", [](Vm& vm, const Value&, std::vector<Value>& a) {
        return Value::real(std::sin(a.empty() ? 0.0 : a[0].asReal()));
    });
    define_native_method(math_obj_, "cos", [](Vm& vm, const Value&, std::vector<Value>& a) {
        return Value::real(std::cos(a.empty() ? 0.0 : a[0].asReal()));
    });
    define_native_method(math_obj_, "tan", [](Vm& vm, const Value&, std::vector<Value>& a) {
        return Value::real(std::tan(a.empty() ? 0.0 : a[0].asReal()));
    });
    define_native_method(math_obj_, "asin", [](Vm& vm, const Value&, std::vector<Value>& a) {
        return Value::real(std::asin(a.empty() ? 0.0 : a[0].asReal()));
    });
    define_native_method(math_obj_, "acos", [](Vm& vm, const Value&, std::vector<Value>& a) {
        return Value::real(std::acos(a.empty() ? 0.0 : a[0].asReal()));
    });
    define_native_method(math_obj_, "atan", [](Vm& vm, const Value&, std::vector<Value>& a) {
        return Value::real(std::atan(a.empty() ? 0.0 : a[0].asReal()));
    });
    define_native_method(math_obj_, "atan2", [](Vm& vm, const Value&, std::vector<Value>& a) {
        return Value::real(std::atan2(a.size() > 0 ? a[0].asReal() : 0.0, a.size() > 1 ? a[1].asReal() : 0.0));
    });
    define_native_method(math_obj_, "exp", [](Vm& vm, const Value&, std::vector<Value>& a) {
        return Value::real(std::exp(a.empty() ? 0.0 : a[0].asReal()));
    });
    define_native_method(math_obj_, "log", [](Vm& vm, const Value&, std::vector<Value>& a) {
        return Value::real(std::log(a.empty() ? 1.0 : a[0].asReal()));
    });
    define_native_method(math_obj_, "log10", [](Vm& vm, const Value&, std::vector<Value>& a) {
        return Value::real(std::log10(a.empty() ? 1.0 : a[0].asReal()));
    });
}

// ---------------------------------------------------------------- RegExp

void Vm::register_regexp() {
    define_native_method(regexp_methods_, "test", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (!tv.isObj() || tv.o->type_tag != "RegExp" || args.empty()) return Value::integer(0);
        auto re = tjs_compile_regex(tv.o->regex_src, tv.o->regex_flags);
        if (!re) return Value::integer(0);
        std::string s = args[0].asString();
        return Value::integer(std::regex_search(s, *re) ? 1 : 0);
    });
    define_native_method(regexp_methods_, "exec", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (!tv.isObj() || tv.o->type_tag != "RegExp" || args.empty()) return Value::void_();
        auto re = tjs_compile_regex(tv.o->regex_src, tv.o->regex_flags);
        if (!re) return Value::void_();
        std::string s = args[0].asString();
        std::smatch m;
        if (!std::regex_search(s, m, *re)) return Value::void_();
        auto arr = vm.make_array();
        for (size_t i = 0; i < m.size(); ++i)
            arr->arr.push_back(m[i].matched ? Value::str(m[i].str()) : Value::void_());
        Property p;
        p.kind = Property::Kind::Data;
        p.value = Value::integer((int64_t)m.position());
        arr->props["index"] = p;
        return Value::object(arr);
    });
}

// ---------------------------------------------------------------- Date

void Vm::register_date() {
    auto gettm = [](const Value& tv, struct tm* out) {
        time_t t = (time_t)(tv.isObj() ? tv.o->date_ms / 1000.0 : 0);
#ifdef _WIN32
        localtime_s(out, &t);
#else
        localtime_r(&t, out);
#endif
    };
    define_native_method(date_methods_, "getTime", [](Vm& vm, const Value& tv, std::vector<Value>&) {
        return Value::real(tv.isObj() ? tv.o->date_ms : 0.0);
    });
    define_native_method(date_methods_, "getFullYear", [&](Vm& vm, const Value& tv, std::vector<Value>&) {
        struct tm t {};
        gettm(tv, &t);
        return Value::integer(t.tm_year + 1900);
    });
    define_native_method(date_methods_, "getMonth", [&](Vm& vm, const Value& tv, std::vector<Value>&) {
        struct tm t {};
        gettm(tv, &t);
        return Value::integer(t.tm_mon + 1);
    });
    define_native_method(date_methods_, "getDate", [&](Vm& vm, const Value& tv, std::vector<Value>&) {
        struct tm t {};
        gettm(tv, &t);
        return Value::integer(t.tm_mday);
    });
    define_native_method(date_methods_, "getDay", [&](Vm& vm, const Value& tv, std::vector<Value>&) {
        struct tm t {};
        gettm(tv, &t);
        return Value::integer(t.tm_wday);
    });
    define_native_method(date_methods_, "getHours", [&](Vm& vm, const Value& tv, std::vector<Value>&) {
        struct tm t {};
        gettm(tv, &t);
        return Value::integer(t.tm_hour);
    });
    define_native_method(date_methods_, "getMinutes", [&](Vm& vm, const Value& tv, std::vector<Value>&) {
        struct tm t {};
        gettm(tv, &t);
        return Value::integer(t.tm_min);
    });
    define_native_method(date_methods_, "getSeconds", [&](Vm& vm, const Value& tv, std::vector<Value>&) {
        struct tm t {};
        gettm(tv, &t);
        return Value::integer(t.tm_sec);
    });
    define_native_method(date_methods_, "toString", [&](Vm& vm, const Value& tv, std::vector<Value>&) {
        struct tm t {};
        gettm(tv, &t);
        char buf[64];
        std::snprintf(buf, sizeof buf, "%04d/%02d/%02d %02d:%02d:%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
                      t.tm_hour, t.tm_min, t.tm_sec);
        return Value::str(buf);
    });
}

// ---------------------------------------------------------------- Exception

void Vm::register_exception() {
    exception_class_ = define_native_class("Exception", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (tv.isObj()) {
            Property p;
            p.kind = Property::Kind::Data;
            p.value = args.empty() ? Value::str("") : Value::str(args[0].asString());
            tv.o->props["message"] = p;
        }
        return Value::void_();
    });
    define_native_method(exception_class_, "finalize", [](Vm& vm, const Value&, std::vector<Value>&) {
        return Value::void_();
    });
}

// ---------------------------------------------------------------- 全局

void Vm::register_globals() {
    auto setg = [&](const std::string& n, Value v) { set_global(n, std::move(v)); };
    setg("Math", Value::object(math_obj_));
    setg("Exception", Value::object(exception_class_));

    // Array 类（new Array()）
    auto arr_cls = define_native_class("Array", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (tv.isObj()) {
            tv.o->type_tag = "Array";
            if (!args.empty() && args[0].t == VT::Int && args[0].i > 0) tv.o->arr.resize((size_t)args[0].i);
        }
        return Value::void_();
    });
    setg("Array", Value::object(arr_cls));

    // Dictionary 类
    auto dict_cls = define_native_class("Dictionary", [](Vm& vm, const Value& tv, std::vector<Value>&) {
        if (tv.isObj()) tv.o->type_tag = "Dictionary";
        return Value::void_();
    });
    setg("Dictionary", Value::object(dict_cls));

    // Date 类
    auto date_cls = define_native_class("Date", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (tv.isObj()) {
            tv.o->type_tag = "Date";
            if (!args.empty() && !args[0].isVoid()) tv.o->date_ms = args[0].asReal();
            else {
                auto now = std::chrono::system_clock::now();
                tv.o->date_ms = (double)std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
            }
        }
        return Value::void_();
    });
    setg("Date", Value::object(date_cls));

    // RegExp 类
    auto re_cls = define_native_class("RegExp", [](Vm& vm, const Value& tv, std::vector<Value>& args) {
        if (tv.isObj()) {
            tv.o->type_tag = "RegExp";
            tv.o->regex_src = args.size() > 0 ? args[0].asString() : "";
            tv.o->regex_flags = args.size() > 1 ? args[1].asString() : "";
        }
        return Value::void_();
    });
    setg("RegExp", Value::object(re_cls));

    // 全局转换函数 int() / real() / string()
    setg("int", make_native_value("int", [](Vm& vm, const Value&, std::vector<Value>& a) {
        return Value::integer(a.empty() ? 0 : a[0].asInt());
    }));
    setg("real", make_native_value("real", [](Vm& vm, const Value&, std::vector<Value>& a) {
        return Value::real(a.empty() ? 0.0 : a[0].asReal());
    }));
    setg("string", make_native_value("string", [](Vm& vm, const Value&, std::vector<Value>& a) {
        return Value::str(a.empty() ? "" : a[0].asString());
    }));
    setg("isNaN", make_native_value("isNaN", [](Vm& vm, const Value&, std::vector<Value>& a) {
        double d = a.empty() ? 0.0 : a[0].asReal();
        return Value::integer(std::isnan(d) ? 1 : 0);
    }));
    // 全局 eval：执行一段 TJS2 源码（在当前上下文中）
    setg("eval", make_native_value("eval", [](Vm& vm, const Value&, std::vector<Value>& a) {
        if (a.empty()) return Value::void_();
        std::string src = a[0].asString();
        Script sc;
        try {
            sc = parse_script(src);
        } catch (const TjsError& e) {
            vm.throw_error(std::string("eval parse error: ") + e.message);
        }
        return vm.eval_script_body(sc.body);
    }));
    setg("global", Value::object(global));
}
