// VGEmu core — KAG3 场景解析器实现（参照 krkr2 KAGParserEx.cpp 移植）
#include "vgemu/kag_parser.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "vgemu/tjs2.h"

namespace vgemu {

using tjs2::Value;
using tjs2::VT;

namespace {

inline bool is_ws(char c) { return c == ' ' || c == '\t'; }

inline void to_lower(std::string& s) {
    for (auto& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
}

inline size_t utf8_char_len(unsigned char c) {
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

std::vector<std::string> split_scenario_lines(const std::string& buf) {
    std::vector<std::string> out;
    size_t n = buf.size();
    size_t ls = 0;
    while (ls < n) {
        while (ls < n && buf[ls] == '\t') ++ls;  // 跳过行首 Tab（krkr2 pass2）
        size_t p = ls;
        while (p < n && buf[p] != '\r' && buf[p] != '\n') ++p;
        out.push_back(buf.substr(ls, p - ls));
        if (p >= n) break;
        if (buf[p] == '\r' && p + 1 < n && buf[p + 1] == '\n') ++p;
        ++p;
        ls = p;
    }
    return out;
}

std::string extract_short_name(const std::string& name) {
    size_t p = name.find_last_of("/\\>");
    return p == std::string::npos ? name : name.substr(p + 1);
}

std::string int_stack_to_hex(const std::vector<int>& st) {
    static const char* hex = "0123456789abcdef";
    std::string s;
    for (int v : st) {
        for (int sh = 28; sh >= 0; sh -= 4) s.push_back(hex[(v >> sh) & 0xF]);
    }
    return s;
}
std::vector<int> hex_to_int_stack(const std::string& s) {
    std::vector<int> st;
    auto nib = [](char c) -> int { return c <= '9' ? (c - '0') : (c - 'a' + 10); };
    for (size_t i = 0; i + 8 <= s.size(); i += 8) {
        int v = 0;
        for (int k = 0; k < 8; ++k) v = (v << 4) | nib(s[i + k]);
        st.push_back(v);
    }
    return st;
}
std::string bool_stack_to_str(const std::vector<bool>& st) {
    std::string s;
    for (bool b : st) s.push_back(b ? '1' : '0');
    return s;
}
std::vector<bool> str_to_bool_stack(const std::string& s) {
    std::vector<bool> st;
    for (char c : s) st.push_back(c == '1');
    return st;
}

enum KagTagKind {
    TAG_OTHER = 0, TAG_IF, TAG_ELSE, TAG_ELSIF, TAG_IGNORE, TAG_ENDIF, TAG_ENDIGNORE, TAG_EMB,
    TAG_MACRO, TAG_ENDMACRO, TAG_MACROPOP, TAG_ERASEMACRO, TAG_PMACRO, TAG_ERASEPMACRO,
    TAG_JUMP, TAG_CALL, TAG_RETURN
};

KagTagKind special_kind(const std::string& t) {
    if (t == "if") return TAG_IF;
    if (t == "else") return TAG_ELSE;
    if (t == "elsif") return TAG_ELSIF;
    if (t == "ignore") return TAG_IGNORE;
    if (t == "endif") return TAG_ENDIF;
    if (t == "endignore") return TAG_ENDIGNORE;
    if (t == "emb") return TAG_EMB;
    if (t == "macro") return TAG_MACRO;
    if (t == "endmacro") return TAG_ENDMACRO;
    if (t == "macropop") return TAG_MACROPOP;
    if (t == "erasemacro") return TAG_ERASEMACRO;
    if (t == "pmacro") return TAG_PMACRO;
    if (t == "erasepmacro") return TAG_ERASEPMACRO;
    if (t == "jump") return TAG_JUMP;
    if (t == "call") return TAG_CALL;
    if (t == "return") return TAG_RETURN;
    return TAG_OTHER;
}

}  // namespace

KagParser::KagParser(tjs2::Vm& vm, tjs2::Value owner) : vm_(vm), owner_(std::move(owner)) {
    macros_ = Value::object(vm_.make_dict());
    param_macros_ = Value::object(vm_.make_dict());
}

KagParser::~KagParser() = default;

const std::string& KagParser::current_line() const {
    static const std::string kEmpty;
    if (line_buffer_using_) return line_buffer_;
    if (cur_line_ >= 0 && cur_line_ < (int)lines_.size()) return lines_[cur_line_];
    return kEmpty;
}

Value KagParser::dict_get(const Value& dic, const std::string& key) const {
    if (!dic.isObj()) return Value::void_();
    if (dic.o->type_tag == "Dictionary") {
        auto it = dic.o->dict.find(key);
        if (it != dic.o->dict.end()) return it->second;
        return Value::void_();
    }
    return vm_.get_property(dic, key);
}

void KagParser::dict_set(const Value& dic, const std::string& key, const Value& v) const {
    if (!dic.isObj()) return;
    if (dic.o->type_tag == "Dictionary") {
        if (dic.o->dict.find(key) == dic.o->dict.end()) dic.o->dict_order.push_back(key);
        dic.o->dict[key] = v;
        return;
    }
    vm_.set_property(dic, key, v);
}

Value KagParser::macro_top() const {
    if (macro_arg_stack_depth_ == 0) return Value::void_();
    if (macro_arg_stack_depth_ > macro_args_.size()) return Value::void_();
    return macro_args_[macro_arg_stack_depth_ - 1];
}

Value KagParser::macro_params() const { return macro_top(); }

Value KagParser::eval_expr_str(const std::string& code) {
    return vm_.eval_expr_in(code, owner_.isObj() ? owner_.o : vm_.global);
}

// 调用 owner（Conductor 实例）上的回调；不存在时返回 void
static Value call_owner_method(tjs2::Vm& vm, const Value& owner, const char* name, std::vector<Value> args) {
    if (!owner.isObj()) return Value::void_();
    Value m = vm.get_property(owner, name);
    if (!(m.isObj() && (m.o->func || m.o->native))) return Value::void_();
    return vm.call_method(owner, name, std::move(args));
}

bool KagParser::fire_callback(const char* name, std::vector<Value> args, bool default_result) {
    if (!owner_.isObj()) return default_result;
    Value m = vm_.get_property(owner_, name);
    if (!(m.isObj() && (m.o->func || m.o->native))) return default_result;
    Value r = vm_.call_method(owner_, name, std::move(args));
    return r.truthy();
}

void KagParser::ensure_label_cache() {
    if (labels_cached_) return;
    label_aliases_.assign(lines_.size(), "");
    label_lines_.clear();
    std::map<std::string, int> dup_count;
    std::string prevlabel;
    for (int i = 0; i < (int)lines_.size(); ++i) {
        const std::string& p = lines_[i];
        if (p.size() >= 2 && p[0] == '*') {
            size_t bar = p.find('|');
            std::string label = bar == std::string::npos ? p : p.substr(0, bar);
            if (label.size() < 2) {
                if (prevlabel.empty()) vm_.raise("KAG: cannot omit first label name");
                label = prevlabel;
            }
            prevlabel = label;
            auto it = label_lines_.find(label);
            if (it != label_lines_.end()) {
                int& c = dup_count[label];
                ++c;
                label = label + ":" + std::to_string(c);
            }
            label_aliases_[i] = label;
            label_lines_[label] = i;
        }
    }
    labels_cached_ = true;
}

void KagParser::rewind() {
    cur_line_ = 0;
    cur_pos_ = 0;
    line_buffer_using_ = false;
    line_buffer_.clear();
    break_condition_and_macro();
}

void KagParser::break_condition_and_macro() {
    recording_macro_ = false;
    exclude_level_ = -1;
    exclude_level_stack_.clear();
    if_level_executed_stack_.clear();
    if_level_ = 0;
    pop_macro_args_to(macro_arg_stack_base_);
}

void KagParser::clear_buffer() {
    lines_.clear();
    storage_name_.clear();
    storage_short_name_.clear();
    labels_cached_ = false;
    label_aliases_.clear();
    label_lines_.clear();
    cur_label_.clear();
    cur_page_.clear();
    cur_line_ = 0;
    cur_pos_ = 0;
    line_buffer_using_ = false;
    line_buffer_.clear();
    break_condition_and_macro();
}

void KagParser::clear_macro_args() {
    macro_args_.clear();
    macro_arg_stack_depth_ = 0;
}

void KagParser::pop_macro_args_to(uint32_t base) { macro_arg_stack_depth_ = base; }

void KagParser::push_macro_args(const Value& args) {
    if (macro_args_.size() > macro_arg_stack_depth_) {
        // 复用
    } else {
        macro_args_.push_back(Value::object(vm_.make_dict()));
    }
    ++macro_arg_stack_depth_;
    Value& dsp = macro_args_[macro_arg_stack_depth_ - 1];
    if (!dsp.isObj()) dsp = Value::object(vm_.make_dict());
    dsp.o->dict.clear();
    dsp.o->dict_order.clear();
    if (args.isObj()) {
        for (const auto& k : args.o->dict_order) {
            auto it = args.o->dict.find(k);
            if (it == args.o->dict.end()) continue;
            dsp.o->dict_order.push_back(k);
            dsp.o->dict[k] = it->second;
        }
    }
}

void KagParser::pop_macro_args() {
    if (macro_arg_stack_depth_ == 0) vm_.raise("KAG syntax error (macropop)");
    --macro_arg_stack_depth_;
}

void KagParser::clear_call_stack() {
    call_stack_.clear();
    macro_arg_stack_base_ = 0;
    pop_macro_args_to(0);
}

void KagParser::find_nearest_label(int start, int& labelline, std::string& labelname) {
    ensure_label_cache();
    start--;
    while (start >= 0) {
        if (!lines_[start].empty() && lines_[start][0] == '*') {
            labelname = label_aliases_[start];
            break;
        }
        --start;
    }
    labelline = start;
    if (labelline == -1) labelname.clear();
}

void KagParser::push_call_stack() {
    int labelline;
    std::string labelname;
    find_nearest_label(cur_line_, labelline, labelname);
    if (labelline < 0) labelline = 0;
    std::string curline_content = cur_line_ < (int)lines_.size() ? lines_[cur_line_] : "";
    KagCallStackData d;
    d.storage = storage_name_;
    d.label = labelname;
    d.offset = cur_line_ - labelline;
    d.org_line_str = curline_content;
    d.line_buffer = line_buffer_;
    d.pos = cur_pos_;
    d.line_buffer_using = line_buffer_using_;
    d.macro_arg_stack_base = macro_arg_stack_base_;
    d.macro_arg_stack_depth = macro_arg_stack_depth_;
    d.exclude_level_stack = exclude_level_stack_;
    d.exclude_level = exclude_level_;
    d.if_level_executed_stack = if_level_executed_stack_;
    d.if_level = if_level_;
    call_stack_.push_back(std::move(d));
    macro_arg_stack_base_ = macro_arg_stack_depth_;
}

void KagParser::pop_call_stack(const std::string& storage, const std::string& label) {
    if (call_stack_.empty()) {
        if (std::getenv("VG_TRACE_KAG"))
            std::fprintf(stderr, "[kag] underflow at %s:%d\n", storage_name_.c_str(), cur_line_ + 1);
        vm_.raise("KAG call stack underflow");
    }
    KagCallStackData data = call_stack_.back();
    macro_arg_stack_base_ = data.macro_arg_stack_depth;
    pop_macro_args_to(data.macro_arg_stack_depth);

    if (!storage.empty() || !label.empty()) {
        go_to_storage_and_label(storage, label);
    } else {
        load_scenario(data.storage);
        if (!data.label.empty()) go_to_label(data.label);
        cur_line_ += data.offset;
        if (cur_line_ > (int)lines_.size()) vm_.raise("KAG return lost sync");
        if (cur_line_ < (int)lines_.size() && data.org_line_str != lines_[cur_line_])
            vm_.raise("KAG return lost sync");
        if (data.line_buffer_using) {
            line_buffer_ = data.line_buffer;
            line_buffer_using_ = true;
        } else {
            if (cur_line_ < (int)lines_.size()) line_buffer_using_ = false;
        }
        cur_pos_ = data.pos;
        exclude_level_stack_ = data.exclude_level_stack;
        exclude_level_ = data.exclude_level;
        if_level_executed_stack_ = data.if_level_executed_stack;
        if_level_ = data.if_level;
    }
    macro_arg_stack_base_ = data.macro_arg_stack_base;
    call_stack_.pop_back();
    fire_callback("onAfterReturn", {}, false);
}

void KagParser::go_to_label(const std::string& name) {
    if (name.empty()) return;
    ensure_label_cache();
    auto it = label_lines_.find(name);
    if (it == label_lines_.end()) vm_.raise("KAG label not found: " + name + " in " + storage_name_);
    int line = it->second;
    const std::string& p = lines_[line];
    cur_label_ = label_aliases_[line];
    size_t bar = p.find('|');
    cur_page_ = bar == std::string::npos ? std::string() : p.substr(bar + 1);
    cur_line_ = line;
    cur_pos_ = 0;
    line_buffer_using_ = false;
    break_condition_and_macro();
}

void KagParser::go_to_storage_and_label(const std::string& storage, const std::string& label) {
    if (!storage.empty()) load_scenario(storage);
    if (!label.empty()) go_to_label(label);
}

void KagParser::call_label(const std::string& name) {
    push_call_stack();
    go_to_label(name);
}

void KagParser::clear() {
    clear_buffer();
    clear_macro_args();
    clear_call_stack();
}

void KagParser::load_scenario(const std::string& name) {
    break_condition_and_macro();
    if (storage_name_ == name) {
        rewind();
    } else {
        clear_buffer();
        // onScenarioLoad：返回字符串时当作场景文本
        Value r = call_owner_method(vm_, owner_, "onScenarioLoad", {Value::str(name)});
        std::string src;
        if (r.t == VT::String) {
            src = r.s;
        } else {
            std::vector<uint8_t> raw;
            if (!read_storage || !read_storage(name, raw)) {
                vm_.raise("KAG scenario not found: " + name);
                return;
            }
            src = tjs2::decode_script_text(raw);
        }
        if (const char* dd = std::getenv("VG_DUMP_SCENARIO")) {
            std::string safe = name;
            for (auto& ch : safe)
                if (ch == '/' || ch == '\\' || ch == ':' || ch == '>' || ch == '<' || ch == '*' || ch == '?' || ch == '"' || ch == '|')
                    ch = '_';
            FILE* fp = std::fopen((std::string(dd) + "/" + safe).c_str(), "wb");
            if (fp) { std::fwrite(src.data(), 1, src.size(), fp); std::fclose(fp); }
        }
        lines_ = split_scenario_lines(src);
        if (lines_.empty()) vm_.raise("KAG scenario has no lines: " + name);
        labels_cached_ = false;
        label_aliases_.clear();
        label_lines_.clear();
        rewind();
        storage_name_ = name;
        storage_short_name_ = extract_short_name(name);
        if (debug_level >= 1 && log) log("Scenario loaded : " + name);
    }
    call_owner_method(vm_, owner_, "onScenarioLoaded", {Value::str(storage_name_)});
}

bool KagParser::skip_comment_or_label() {
    ensure_label_cache();
    cur_pos_ = 0;
    if (cur_line_ >= (int)lines_.size()) return false;
    for (; cur_line_ < (int)lines_.size(); cur_line_++) {
        std::string p = lines_[cur_line_];
        if (p.empty()) break;
        if (p[0] == ';') continue;
        if (p[0] == '*') {
            if (recording_macro_) vm_.raise("KAG: label in macro");
            size_t bar = p.find('|');
            bool pagename = bar != std::string::npos;
            cur_label_ = label_aliases_[cur_line_];
            cur_page_ = pagename ? p.substr(bar + 1) : std::string();
            call_owner_method(vm_, owner_, "onLabel",
                              {Value::str(cur_label_), pagename ? Value::str(cur_page_) : Value::void_()});
            continue;
        }
        if (p == "[iscript]" || p == "[iscript]\\" || p == "@iscript") {
            if (recording_macro_) vm_.raise("KAG: iscript in macro");
            std::string script;
            ++cur_line_;
            int script_start = cur_line_;
            for (; cur_line_ < (int)lines_.size(); ++cur_line_) {
                const std::string& q = lines_[cur_line_];
                if (q == "[endscript]" || q == "[endscript]\\" || q == "@endscript") break;
                if (exclude_level_ == -1) {
                    script += q;
                    script += "\r\n";
                }
            }
            if (cur_line_ == (int)lines_.size()) vm_.raise("KAG inline script not ended");
            if (exclude_level_ == -1) {
                call_owner_method(vm_, owner_, "onScript",
                                  {Value::str(script), Value::str(storage_short_name_), Value::integer(script_start)});
            }
            continue;
        }
        break;
    }
    if (cur_line_ >= (int)lines_.size()) return false;
    cur_pos_ = 0;
    line_buffer_using_ = false;
    if (debug_level >= 2 && log) log(storage_short_name_ + " : " + lines_[cur_line_]);
    return true;
}

Value KagParser::get_next_tag() {
    auto S = [](const std::string& s) { return Value::str(s); };

    for (;;) {  // parse_start
        Value dic;
        pending_param_macro_keys_.clear();
        pending_param_macro_vals_.clear();
        pending_param_macro_ = false;

        auto set_member = [&](const std::string& name, const Value& v) {
            dict_set(dic, name, v);
            if (pending_param_macro_ && name != "name" && name != "tagname") {
                pending_param_macro_keys_.push_back(name);
                pending_param_macro_vals_.push_back(v);
            }
        };
        auto cur = [&]() -> char {
            const std::string& s = current_line();
            return cur_pos_ < (int)s.size() ? s[cur_pos_] : '\0';
        };
        auto at = [&](size_t off) -> char {
            const std::string& s = current_line();
            size_t i = (size_t)cur_pos_ + off;
            return i < s.size() ? s[i] : '\0';
        };

        while (true) {
            dic = Value::object(vm_.make_dict());  // krkr2 每次取标签前 DicClear
            if (interrupted_) {
                dict_set(dic, "tagname", S("interrupt"));
                interrupted_ = false;
                return dic;
            }
            if (cur_line_ >= (int)lines_.size()) return Value::void_();

            int tagstartpos = cur_pos_;
            if (!line_buffer_using_ && cur_pos_ == 0) {
                if (!skip_comment_or_label()) return Value::void_();
            }

            if (!ignore_cr) {
                bool line_end_backslash = (cur() == '\\' && at(1) == '\0');
                bool ends_with_p = false;
                if (cur() == '\0' && cur_pos_ >= 3) {
                    const std::string& s = current_line();
                    ends_with_p = s[cur_pos_ - 3] == '[' && s[cur_pos_ - 2] == 'p' && s[cur_pos_ - 1] == ']';
                }
                if (line_end_backslash || ends_with_p) {
                    ++cur_line_;
                    cur_pos_ = 0;
                    line_buffer_using_ = false;
                    continue;
                }
                if (cur() == '\0') {
                    // 行尾 → [r eol=true]
                    tag_line_ = cur_line_;
                    dict_set(dic, "tagname", S("r"));
                    dict_set(dic, "eol", S("true"));
                    if (recording_macro_) recording_macro_str_ += "[r eol=true]";
                    ++cur_line_;
                    cur_pos_ = 0;
                    line_buffer_using_ = false;
                    if (!recording_macro_ && exclude_level_ == -1) return dic;
                    continue;
                }
            }

            char ldelim;
            if (!line_buffer_using_ && cur_pos_ == 0 && at(0) == '@') {
                ldelim = 0;  // 行命令模式
            } else {
                if (cur() != '[' || at(1) == '[') {
                    // 普通字符
                    char ch = cur();
                    size_t clen = 1;
                    tag_line_ = cur_line_;
                    if (ch == '\0') {
                        ++cur_line_;
                        cur_pos_ = 0;
                        line_buffer_using_ = false;
                        continue;
                    } else if (ch == '\t') {
                        ++cur_pos_;
                        continue;
                    } else if (ch != '\n') {
                        dict_set(dic, "tagname", S("ch"));
                        const std::string& s = current_line();
                        clen = utf8_char_len((unsigned char)ch);
                        if ((size_t)cur_pos_ + clen > s.size()) clen = s.size() - (size_t)cur_pos_;
                        std::string one = s.substr((size_t)cur_pos_, clen);
                        dict_set(dic, "text", S(one));
                        if (recording_macro_) {
                            if (ch == '[') recording_macro_str_ += "[[";
                            else recording_macro_str_ += one;
                        }
                    } else {
                        dict_set(dic, "tagname", S("r"));
                        if (recording_macro_) recording_macro_str_ += "[r]";
                    }
                    cur_pos_ += (int)clen;  // 按 UTF-8 字符长度前进（多字节字符不能只 +1）
                    if (ch == '[') ++cur_pos_;  // 转义的 [[
                    if (!recording_macro_ && exclude_level_ == -1) return dic;
                    continue;
                }
                ldelim = ']';
            }

            // ---- 标签 ----
            bool condition = true;
            tag_line_ = cur_line_;
            int tagstart = cur_pos_;
            ++cur_pos_;

            if (cur() == '\0') vm_.raise("KAG syntax error (tag)");
            while (is_ws(cur())) ++cur_pos_;
            if (cur() == '\0') vm_.raise("KAG syntax error (tag name)");
            int namestart = cur_pos_;
            while (cur() != '\0' && !is_ws(cur()) && cur() != ldelim) ++cur_pos_;
            if (cur_pos_ == namestart) vm_.raise("KAG syntax error (empty tag name)");
            std::string tagname = current_line().substr((size_t)namestart, (size_t)(cur_pos_ - namestart));
            to_lower(tagname);
            dict_set(dic, "tagname", S(tagname));

            int tagkind = TAG_OTHER;
            if (process_special_tags) tagkind = (int)special_kind(tagname);
            if (tagkind == TAG_MACRO) recording_macro_name_.clear();
            if (tagkind == TAG_PMACRO) {
                pending_param_macro_keys_.clear();
                pending_param_macro_vals_.clear();
                pending_param_macro_ = true;
            }
            int multiLine = cur_line_;
            bool next_iter = false;

            auto step_next = [&]() {
                if (multiLine > cur_line_) {
                    cur_line_ = multiLine + 1;
                    cur_pos_ = 0;
                    line_buffer_using_ = false;
                } else if (ldelim == 0) {
                    ++cur_line_;
                    cur_pos_ = 0;
                    line_buffer_using_ = false;
                } else {
                    ++cur_pos_;
                }
            };

            // 属性循环
            for (;;) {
                while (is_ws(cur())) ++cur_pos_;
                bool tag_end = (ldelim == 0) ? (cur() == '\0') : (cur() == ldelim);
                if (tag_end) {
                    bool ismacro = false;
                    std::string macrocontent;

                    if (condition && exclude_level_ == -1) {
                        if (tagkind == TAG_ENDMACRO) {
                            if (!recording_macro_) vm_.raise("KAG syntax error (endmacro)");
                            recording_macro_ = false;
                            recording_macro_str_ += "[macropop]";
                            dict_set(macros_, recording_macro_name_, S(recording_macro_str_));
                            if (debug_level >= 2 && log)
                                log("macro : " + recording_macro_name_ + " : " + recording_macro_str_);
                        }
                        if (recording_macro_) {
                            const std::string& s = current_line();
                            if (ldelim != 0) {
                                recording_macro_str_ += s.substr((size_t)tagstart, (size_t)(cur_pos_ - tagstart + 1));
                            } else if (cur_pos_ - tagstart >= 1) {
                                recording_macro_str_ += "[" + s.substr((size_t)tagstart + 1, (size_t)(cur_pos_ - tagstart - 1)) + "]";
                            }
                            step_next();
                            break;
                        }
                        Value mv = dict_get(macros_, tagname);
                        if (!mv.isVoid()) {
                            ismacro = true;
                            macrocontent = mv.asString();
                        }
                    }

                    if (tagkind == TAG_OTHER && !ismacro) {
                        step_next();
                        if (condition && exclude_level_ == -1) return dic;
                        break;
                    }

                    if (tagkind == TAG_IF || tagkind == TAG_IGNORE) {
                        ++if_level_;
                        if_level_executed_stack_.push_back(false);
                        exclude_level_stack_.push_back(exclude_level_);
                        if (exclude_level_ == -1) {
                            std::string exp = dict_get(dic, "exp").asString();
                            if (exp.empty()) vm_.raise("KAG syntax error (if exp)");
                            bool cond = eval_expr_str(exp).truthy();
                            if (tagkind == TAG_IGNORE) cond = !cond;
                            if (std::getenv("VG_TRACE_KAG"))
                                std::fprintf(stderr, "[kag] %s:%d if exp='%s' -> %d (level=%d exclude=%d)\n",
                                             storage_name_.c_str(), cur_line_ + 1, exp.c_str(), (int)cond, if_level_ + 1,
                                             exclude_level_);
                            if_level_executed_stack_.back() = cond;
                            if (!cond) exclude_level_ = if_level_;
                        }
                    }
                    if (tagkind == TAG_ELSIF) {
                        if (!if_level_executed_stack_.empty()) {
                            if (if_level_executed_stack_.back()) {
                                exclude_level_ = if_level_;
                            } else if (if_level_ == exclude_level_) {
                                std::string exp = dict_get(dic, "exp").asString();
                                if (exp.empty()) vm_.raise("KAG syntax error (elsif exp)");
                                if (eval_expr_str(exp).truthy()) {
                                    if_level_executed_stack_.back() = true;
                                    exclude_level_ = -1;
                                }
                            }
                        }
                    }
                    if (tagkind == TAG_ELSE) {
                        if (!if_level_executed_stack_.empty()) {
                            if (if_level_executed_stack_.back()) {
                                exclude_level_ = if_level_;
                            } else if (if_level_ == exclude_level_) {
                                if_level_executed_stack_.back() = true;
                                exclude_level_ = -1;
                            }
                        }
                    }
                    if (tagkind == TAG_ENDIF || tagkind == TAG_ENDIGNORE) {
                        if (!exclude_level_stack_.empty()) {
                            exclude_level_ = exclude_level_stack_.back();
                            exclude_level_stack_.pop_back();
                        }
                        if (!if_level_executed_stack_.empty()) if_level_executed_stack_.pop_back();
                        --if_level_;
                        if (if_level_ < 0) if_level_ = 0;
                        step_next();
                        break;
                    }

                    if (condition && exclude_level_ == -1) {
                        if (tagkind == TAG_EMB || (ismacro && tagkind == TAG_OTHER)) {
                            if (ldelim != 0) ++cur_pos_;
                            std::string s = current_line();
                            std::string newbuf = s.substr(0, (size_t)tagstartpos);
                            if (!ismacro) {
                                std::string exp = dict_get(dic, "exp").asString();
                                if (exp.empty()) vm_.raise("KAG syntax error (emb exp)");
                                std::string exps = eval_expr_str(exp).asString();
                                std::string escv = dict_get(dic, "escape").asString();
                                bool escape = escv != "false" && escv != "0";
                                for (char c : exps) {
                                    if (escape && c == '[') newbuf += "[[";
                                    else newbuf.push_back(c);
                                }
                            } else {
                                newbuf += macrocontent;
                            }
                            if ((size_t)cur_pos_ <= s.size()) newbuf += s.substr((size_t)cur_pos_);
                            if (ldelim == 0 && !ignore_cr) newbuf.push_back('\\');
                            line_buffer_ = newbuf;
                            cur_pos_ = tagstartpos;
                            line_buffer_using_ = true;
                            if (ismacro) push_macro_args(dic);
                            break;
                        } else if (tagkind == TAG_JUMP) {
                            std::string st = dict_get(dic, "storage").asString();
                            std::string tg = dict_get(dic, "target").asString();
                            bool process = fire_callback("onJump", {dic}, true);
                            if (process) {
                                go_to_storage_and_label(st, tg);
                                next_iter = true;
                                break;
                            }
                        } else if (tagkind == TAG_CALL) {
                            std::string st = dict_get(dic, "storage").asString();
                            std::string tg = dict_get(dic, "target").asString();
                            bool process = fire_callback("onCall", {dic}, true);
                            if (process) {
                                if (std::getenv("VG_TRACE_KAG"))
                                    std::fprintf(stderr, "[kag] call st='%s' tg='%s' from %s:%d depth=%zu\n", st.c_str(), tg.c_str(),
                                                 storage_name_.c_str(), cur_line_ + 1, call_stack_.size());
                                step_next();
                                push_call_stack();
                                go_to_storage_and_label(st, tg);
                                next_iter = true;
                                break;
                            }
                        } else if (tagkind == TAG_RETURN) {
                            std::string st = dict_get(dic, "storage").asString();
                            std::string tg = dict_get(dic, "target").asString();
                            bool process = fire_callback("onReturn", {dic}, true);
                            if (process) {
                                if (std::getenv("VG_TRACE_KAG"))
                                    std::fprintf(stderr, "[kag] return st='%s' tg='%s' from %s:%d depth=%zu\n", st.c_str(), tg.c_str(),
                                                 storage_name_.c_str(), cur_line_ + 1, call_stack_.size());
                                pop_call_stack(st, tg);
                                next_iter = true;
                                break;
                            }
                        } else {
                            if (tagkind == TAG_MACRO) {
                                std::string nm = dict_get(dic, "name").asString();
                                to_lower(nm);
                                if (nm.empty()) vm_.raise("KAG syntax error (macro name)");
                                recording_macro_name_ = nm;
                                recording_macro_ = true;
                                recording_macro_str_.clear();
                            } else if (tagkind == TAG_MACROPOP) {
                                pop_macro_args();
                            } else if (tagkind == TAG_ERASEMACRO) {
                                std::string nm = dict_get(dic, "name").asString();
                                if (!macros_.isObj() || macros_.o->dict.find(nm) == macros_.o->dict.end())
                                    vm_.raise("KAG unknown macro: " + nm);
                                macros_.o->dict.erase(nm);
                                macros_.o->dict_order.erase(
                                    std::remove(macros_.o->dict_order.begin(), macros_.o->dict_order.end(), nm),
                                    macros_.o->dict_order.end());
                            } else if (tagkind == TAG_PMACRO) {
                                std::string nm = dict_get(dic, "name").asString();
                                if (nm.empty() || !pending_param_macro_) vm_.raise("KAG syntax error (pmacro)");
                                auto arr = vm_.make_array();
                                for (size_t i = 0; i < pending_param_macro_keys_.size(); ++i) {
                                    arr->arr.push_back(S(pending_param_macro_keys_[i]));
                                    arr->arr.push_back(pending_param_macro_vals_[i]);
                                }
                                dict_set(param_macros_, nm, Value::object(arr));
                                pending_param_macro_ = false;
                            } else if (tagkind == TAG_ERASEPMACRO) {
                                std::string nm = dict_get(dic, "name").asString();
                                if (!param_macros_.isObj() || param_macros_.o->dict.find(nm) == param_macros_.o->dict.end())
                                    vm_.raise("KAG unknown pmacro: " + nm);
                                param_macros_.o->dict.erase(nm);
                                param_macros_.o->dict_order.erase(
                                    std::remove(param_macros_.o->dict_order.begin(), param_macros_.o->dict_order.end(), nm),
                                    param_macros_.o->dict_order.end());
                            }
                        }
                    }
                    if (next_iter) break;
                    step_next();
                    break;
                }

                // 多行标签（KAGParserEx 扩展）：行尾 '\' 且下一行以 ';' 开头
                if (multiline_tag_enabled && cur() == '\\' && at(1) == '\0') {
                    ++multiLine;
                    if (multiLine >= (int)lines_.size()) vm_.raise("KAG syntax error (multiline tag)");
                    std::string curline = current_line();
                    const std::string& next = lines_[multiLine];
                    if (next.empty() || next[0] != ';') vm_.raise("KAG syntax error (multiline tag)");
                    line_buffer_ = curline.substr(0, curline.size() - 1) + next.substr(1);
                    line_buffer_using_ = true;
                }

                if (cur() == '\0') vm_.raise("KAG syntax error (attr)");

                if (cur() == '*') {
                    // 宏参数全部导入
                    if (!recording_macro_) {
                        Value top = macro_top();
                        if (top.isObj()) {
                            for (const auto& k : top.o->dict_order) {
                                auto it = top.o->dict.find(k);
                                if (it != top.o->dict.end()) dict_set(dic, k, it->second);
                            }
                        }
                        dict_set(dic, "tagname", S(tagname));
                    }
                    ++cur_pos_;
                    while (is_ws(cur())) ++cur_pos_;
                    continue;
                }

                // 属性名
                int anstart = cur_pos_;
                while (cur() != '\0' && !is_ws(cur()) && cur() != '=' && cur() != ldelim) ++cur_pos_;
                std::string attribname = current_line().substr((size_t)anstart, (size_t)(cur_pos_ - anstart));
                to_lower(attribname);
                while (is_ws(cur())) ++cur_pos_;

                bool entity = false, macroarg = false;
                std::string value;
                if (cur() != '=') {
                    value = "true";
                } else {
                    if (cur() == '\0') vm_.raise("KAG syntax error (attr =)");
                    ++cur_pos_;
                    if (cur() == '\0') vm_.raise("KAG syntax error (attr =)");
                    while (is_ws(cur())) ++cur_pos_;
                    if (cur() == '\0') vm_.raise("KAG syntax error (attr value)");
                    char vdelim = 0;
                    if (cur() == '&') {
                        entity = true;
                        ++cur_pos_;
                    } else if (cur() == '%') {
                        macroarg = true;
                        ++cur_pos_;
                    }
                    if (cur() == '"' || cur() == '\'') {
                        vdelim = cur();
                        ++cur_pos_;
                    }
                    int vstart = cur_pos_;
                    for (;;) {
                        char c = cur();
                        if (c == '\0') break;
                        if (vdelim) {
                            if (c == vdelim) break;
                        } else {
                            if (c == ldelim || is_ws(c)) break;
                        }
                        if (c == '`') {
                            ++cur_pos_;
                            if (cur() == '\0') vm_.raise("KAG syntax error (escape)");
                        }
                        ++cur_pos_;
                    }
                    if (ldelim != 0 && cur() == '\0') vm_.raise("KAG syntax error (attr end)");
                    int vend = cur_pos_;
                    if (vdelim) ++cur_pos_;
                    // 反转义 `，并处理值首字符的 & / %（krkr2 同样逻辑）
                    {
                        const std::string& s = current_line();
                        std::string raw = s.substr((size_t)vstart, (size_t)(vend - vstart));
                        size_t i = 0;
                        if (!raw.empty()) {
                            if (!entity && raw[i] == '&') {
                                entity = true;
                                ++i;
                            }
                            if (!macroarg && i < raw.size() && raw[i] == '%') {
                                macroarg = true;
                                ++i;
                            }
                        }
                        value.clear();
                        for (; i < raw.size(); ++i) {
                            if (raw[i] == '`') {
                                ++i;
                                if (i >= raw.size()) break;
                            }
                            value.push_back(raw[i]);
                        }
                    }
                }

                // 特殊属性处理
                bool store = true;
                if ((!recording_macro_ && exclude_level_ == -1) || tagkind == TAG_ELSIF) {
                    if (entity) {
                        Value r = eval_expr_str(value);
                        value = r.isVoid() ? std::string() : r.asString();
                    } else if (macroarg) {
                        Value args = macro_top();
                        if (args.isObj()) {
                            size_t bar = value.find('|');
                            if (bar != std::string::npos) {
                                std::string nm = value.substr(0, bar);
                                Value r = dict_get(args, nm);
                                if (r.isVoid()) r = S(value.substr(bar + 1));
                                value = r.asString();
                            } else {
                                Value r = dict_get(args, value);
                                value = r.asString();
                            }
                        }
                    }
                    if (attribname == "cond") {
                        condition = eval_expr_str(value).truthy();
                        store = false;
                    }
                }
                if (store) {
                    Value pm = dict_get(param_macros_, attribname);
                    if (pm.isObj() && pm.o->type_tag == "Array") {
                        for (size_t i = 0; i + 1 < pm.o->arr.size(); i += 2) {
                            set_member(pm.o->arr[i].asString(), pm.o->arr[i + 1]);
                        }
                    } else {
                        set_member(attribname, S(value));
                    }
                }
            }  // 属性循环

            if (next_iter) break;  // goto parse_start（跳出内层 while，外层 for 重新创建 dic）
            // 否则继续内层 while(true) 取下一个标签
        }
    }
}

// ============================================================ store / restore

Value KagParser::store() {
    Value dic = Value::object(vm_.make_dict());
    auto S = [](const std::string& s) { return Value::str(s); };
    auto I = [](int64_t v) { return Value::integer(v); };

    // macros 副本
    {
        auto md = vm_.make_dict();
        if (macros_.isObj()) {
            md->dict = macros_.o->dict;
            md->dict_order = macros_.o->dict_order;
        }
        dict_set(dic, "macros", Value::object(md));
    }
    // macroArgs
    {
        auto arr = vm_.make_array();
        for (uint32_t i = 0; i < macro_arg_stack_depth_ && i < macro_args_.size(); ++i) {
            auto md = vm_.make_dict();
            if (macro_args_[i].isObj()) {
                md->dict = macro_args_[i].o->dict;
                md->dict_order = macro_args_[i].o->dict_order;
            }
            arr->arr.push_back(Value::object(md));
        }
        dict_set(dic, "macroArgs", Value::object(arr));
    }
    // callStack
    {
        auto arr = vm_.make_array();
        for (const auto& c : call_stack_) {
            Value d = Value::object(vm_.make_dict());
            dict_set(d, "storage", S(c.storage));
            dict_set(d, "label", S(c.label));
            dict_set(d, "offset", I(c.offset));
            dict_set(d, "orgLineStr", S(c.org_line_str));
            dict_set(d, "lineBuffer", S(c.line_buffer));
            dict_set(d, "pos", I(c.pos));
            dict_set(d, "lineBufferUsing", I(c.line_buffer_using ? 1 : 0));
            dict_set(d, "macroArgStackBase", I(c.macro_arg_stack_base));
            dict_set(d, "macroArgStackDepth", I(c.macro_arg_stack_depth));
            dict_set(d, "ExcludeLevel", I(c.exclude_level));
            dict_set(d, "IfLevel", I(c.if_level));
            dict_set(d, "ExcludeLevelStack", S(int_stack_to_hex(c.exclude_level_stack)));
            dict_set(d, "IfLevelExecutedStack", S(bool_stack_to_str(c.if_level_executed_stack)));
            arr->arr.push_back(d);
        }
        dict_set(dic, "callStack", Value::object(arr));
    }
    dict_set(dic, "storageName", S(storage_name_));
    dict_set(dic, "storageShortName", S(storage_short_name_));
    dict_set(dic, "curLine", I(cur_line_));
    dict_set(dic, "curPos", I(cur_pos_));
    dict_set(dic, "lineBuffer", S(line_buffer_));
    dict_set(dic, "lineBufferUsing", I(line_buffer_using_ ? 1 : 0));
    dict_set(dic, "curLabel", S(cur_label_));
    dict_set(dic, "ExcludeLevel", I(exclude_level_));
    dict_set(dic, "IfLevel", I(if_level_));
    dict_set(dic, "ExcludeLevelStack", S(int_stack_to_hex(exclude_level_stack_)));
    dict_set(dic, "IfLevelExecutedStack", S(bool_stack_to_str(if_level_executed_stack_)));
    dict_set(dic, "macroArgStackBase", I((int64_t)macro_arg_stack_base_));
    dict_set(dic, "macroArgStackDepth", I((int64_t)macro_arg_stack_depth_));
    return dic;
}

void KagParser::restore(const Value& dic) {
    if (!dic.isObj()) return;
    // macros
    {
        Value mv = dict_get(dic, "macros");
        if (mv.isObj() && macros_.isObj()) {
            macros_.o->dict = mv.o->dict;
            macros_.o->dict_order = mv.o->dict_order;
        }
    }
    // macroArgs
    {
        macro_arg_stack_depth_ = 0;
        Value av = dict_get(dic, "macroArgs");
        if (av.isObj() && av.o->type_tag == "Array") {
            Value dv = dict_get(dic, "macroArgStackDepth");
            if (!dv.isVoid()) macro_arg_stack_depth_ = (uint32_t)dv.asInt();
            clear_macro_args();
            for (const auto& e : av.o->arr) {
                auto md = vm_.make_dict();
                if (e.isObj() && e.o->type_tag == "Dictionary") {
                    md->dict = e.o->dict;
                    md->dict_order = e.o->dict_order;
                }
                macro_args_.push_back(Value::object(md));
            }
            macro_arg_stack_depth_ = (uint32_t)dv.asInt();
        }
        macro_arg_stack_base_ = (uint32_t)macro_args_.size();
    }
    // callStack
    {
        Value cv = dict_get(dic, "callStack");
        if (cv.isObj() && cv.o->type_tag == "Array") {
            call_stack_.clear();
            for (const auto& e : cv.o->arr) {
                if (!e.isObj()) continue;
                KagCallStackData c;
                c.storage = dict_get(e, "storage").asString();
                c.label = dict_get(e, "label").asString();
                c.offset = (int)dict_get(e, "offset").asInt();
                c.org_line_str = dict_get(e, "orgLineStr").asString();
                c.line_buffer = dict_get(e, "lineBuffer").asString();
                c.pos = (int)dict_get(e, "pos").asInt();
                c.line_buffer_using = dict_get(e, "lineBufferUsing").asInt() != 0;
                c.macro_arg_stack_base = (uint32_t)dict_get(e, "macroArgStackBase").asInt();
                c.macro_arg_stack_depth = (uint32_t)dict_get(e, "macroArgStackDepth").asInt();
                c.exclude_level = (int)dict_get(e, "ExcludeLevel").asInt();
                c.if_level = (int)dict_get(e, "IfLevel").asInt();
                c.exclude_level_stack = hex_to_int_stack(dict_get(e, "ExcludeLevelStack").asString());
                c.if_level_executed_stack = str_to_bool_stack(dict_get(e, "IfLevelExecutedStack").asString());
                call_stack_.push_back(std::move(c));
            }
        }
    }
    // storage / label
    Value sv = dict_get(dic, "storageName");
    if (!sv.isVoid()) storage_name_ = sv.asString();
    Value snv = dict_get(dic, "storageShortName");
    if (!snv.isVoid()) storage_short_name_ = snv.asString();
    Value lv = dict_get(dic, "curLabel");
    if (!lv.isVoid()) cur_label_ = lv.asString();

    std::string storage = storage_name_, label = cur_label_;
    // 清空已加载的场景但保留 storage_name_ 之外的状态，确保 load_scenario 真正重新读取
    storage_name_.clear();
    storage_short_name_.clear();
    lines_.clear();
    label_aliases_.clear();
    label_lines_.clear();
    labels_cached_ = false;
    cur_line_ = 0;
    cur_pos_ = 0;
    line_buffer_.clear();
    line_buffer_using_ = false;
    break_condition_and_macro();
    load_scenario(storage);
    go_to_label(label);

    Value ev = dict_get(dic, "ExcludeLevel");
    if (!ev.isVoid()) exclude_level_ = (int)ev.asInt();
    Value iv = dict_get(dic, "IfLevel");
    if (!iv.isVoid()) if_level_ = (int)iv.asInt();
    Value esv = dict_get(dic, "ExcludeLevelStack");
    if (!esv.isVoid()) exclude_level_stack_ = hex_to_int_stack(esv.asString());
    Value isv = dict_get(dic, "IfLevelExecutedStack");
    if (!isv.isVoid()) if_level_executed_stack_ = str_to_bool_stack(isv.asString());
    Value mab = dict_get(dic, "macroArgStackBase");
    if (!mab.isVoid()) macro_arg_stack_base_ = (uint32_t)mab.asInt();
    Value cl = dict_get(dic, "curLine");
    Value cp = dict_get(dic, "curPos");
    Value lb = dict_get(dic, "lineBuffer");
    Value lbu = dict_get(dic, "lineBufferUsing");
    if (!cl.isVoid()) cur_line_ = (int)cl.asInt();
    if (!cp.isVoid()) cur_pos_ = (int)cp.asInt();
    if (!lb.isVoid()) line_buffer_ = lb.asString();
    if (!lbu.isVoid()) line_buffer_using_ = lbu.truthy();
}

void KagParser::assign_from(const KagParser& ref) {
    macros_.o->dict = ref.macros_.o->dict;
    macros_.o->dict_order = ref.macros_.o->dict_order;
    clear_macro_args();
    for (uint32_t i = 0; i < ref.macro_arg_stack_depth_ && i < ref.macro_args_.size(); ++i) {
        auto md = vm_.make_dict();
        if (ref.macro_args_[i].isObj()) {
            md->dict = ref.macro_args_[i].o->dict;
            md->dict_order = ref.macro_args_[i].o->dict_order;
        }
        macro_args_.push_back(Value::object(md));
    }
    macro_arg_stack_depth_ = ref.macro_arg_stack_depth_;
    macro_arg_stack_base_ = ref.macro_arg_stack_base_;
    call_stack_ = ref.call_stack_;
    storage_name_ = ref.storage_name_;
    storage_short_name_ = ref.storage_short_name_;
    lines_ = ref.lines_;
    label_aliases_ = ref.label_aliases_;
    label_lines_ = ref.label_lines_;
    labels_cached_ = ref.labels_cached_;
    cur_line_ = ref.cur_line_;
    cur_pos_ = ref.cur_pos_;
    line_buffer_ = ref.line_buffer_;
    line_buffer_using_ = ref.line_buffer_using_;
    cur_label_ = ref.cur_label_;
    cur_page_ = ref.cur_page_;
    tag_line_ = ref.tag_line_;
    ignore_cr = ref.ignore_cr;
    debug_level = ref.debug_level;
    process_special_tags = ref.process_special_tags;
    multiline_tag_enabled = ref.multiline_tag_enabled;
    recording_macro_ = ref.recording_macro_;
    recording_macro_str_ = ref.recording_macro_str_;
    recording_macro_name_ = ref.recording_macro_name_;
    exclude_level_ = ref.exclude_level_;
    if_level_ = ref.if_level_;
    exclude_level_stack_ = ref.exclude_level_stack_;
    if_level_executed_stack_ = ref.if_level_executed_stack_;
}

}  // namespace vgemu
