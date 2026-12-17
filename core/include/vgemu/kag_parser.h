// VGEmu core — KAG3 场景解析器（KAGParser 原生类的核心逻辑）
// 参照 krkr2 cpp/core/kag/KAGParserEx.cpp 移植：按行切分场景、逐字符/逐标签返回、
// 处理 if/ignore/elsif/else/endif、emb、macro/pmacro、jump/call/return、iscript 块等控制标签。
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "vgemu/tjs2_vm.h"

namespace vgemu {

struct KagCallStackData {
    std::string storage;
    std::string label;
    int offset = 0;
    std::string org_line_str;
    std::string line_buffer;
    int pos = 0;
    bool line_buffer_using = false;
    uint32_t macro_arg_stack_base = 0;
    uint32_t macro_arg_stack_depth = 0;
    std::vector<int> exclude_level_stack;
    int exclude_level = -1;
    std::vector<bool> if_level_executed_stack;
    int if_level = 0;
};

class KagParser {
public:
    KagParser(tjs2::Vm& vm, tjs2::Value owner);
    ~KagParser();

    // 宿主注入：读取存储（xp3/松散文件）与日志
    std::function<bool(const std::string&, std::vector<uint8_t>&)> read_storage;
    std::function<void(const std::string&)> log;

    // KAGParser 方法
    void load_scenario(const std::string& name);
    void go_to_label(const std::string& name);
    void go_to_storage_and_label(const std::string& storage, const std::string& label);
    void call_label(const std::string& name);
    void clear();
    void clear_call_stack();
    void pop_macro_args();
    void interrupt() { interrupted_ = true; }
    void reset_interrupt() { interrupted_ = false; }
    tjs2::Value get_next_tag();
    tjs2::Value store();
    void restore(const tjs2::Value& dic);
    void assign_from(const KagParser& ref);

    // 属性
    const std::string& storage_name() const { return storage_name_; }
    const std::string& cur_label() const { return cur_label_; }
    int cur_line() const { return cur_line_; }
    int cur_pos() const { return cur_pos_; }
    std::string cur_line_str() const { return current_line(); }
    tjs2::Value macros() const { return macros_; }
    tjs2::Value macro_params() const;
    int call_stack_depth() const { return (int)call_stack_.size(); }

    // 可写属性（KAG3 脚本会直接赋值）
    bool process_special_tags = true;
    bool multiline_tag_enabled = false;
    bool ignore_cr = false;
    int debug_level = 1;

private:
    const std::string& current_line() const;
    bool skip_comment_or_label();
    void ensure_label_cache();
    void rewind();
    void break_condition_and_macro();
    void clear_buffer();
    void clear_macro_args();
    void pop_macro_args_to(uint32_t base);
    void push_macro_args(const tjs2::Value& args);
    void find_nearest_label(int start, int& labelline, std::string& labelname);
    void push_call_stack();
    void pop_call_stack(const std::string& storage, const std::string& label);
    tjs2::Value eval_expr_str(const std::string& code);
    bool fire_callback(const char* name, std::vector<tjs2::Value> args, bool default_result);
    tjs2::Value dict_get(const tjs2::Value& dic, const std::string& key) const;
    void dict_set(const tjs2::Value& dic, const std::string& key, const tjs2::Value& v) const;
    tjs2::Value macro_top() const;

    tjs2::Vm& vm_;
    tjs2::Value owner_;
    std::string storage_name_, storage_short_name_;
    std::vector<std::string> lines_;
    std::vector<std::string> label_aliases_;
    std::map<std::string, int> label_lines_;
    bool labels_cached_ = false;

    int cur_line_ = 0;
    int cur_pos_ = 0;
    std::string line_buffer_;
    bool line_buffer_using_ = false;
    std::string cur_label_, cur_page_;
    int tag_line_ = 0;

    bool recording_macro_ = false;
    std::string recording_macro_str_, recording_macro_name_;

    int exclude_level_ = -1;
    int if_level_ = 0;
    std::vector<int> exclude_level_stack_;
    std::vector<bool> if_level_executed_stack_;
    bool interrupted_ = false;

    tjs2::Value macros_;       // Dictionary
    tjs2::Value param_macros_; // Dictionary
    std::vector<tjs2::Value> macro_args_;  // 每层一个 Dictionary
    uint32_t macro_arg_stack_depth_ = 0;
    uint32_t macro_arg_stack_base_ = 0;

    std::vector<std::string> pending_param_macro_keys_;
    std::vector<tjs2::Value> pending_param_macro_vals_;
    bool pending_param_macro_ = false;

    std::vector<KagCallStackData> call_stack_;
};

}  // namespace vgemu
