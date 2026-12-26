// VGEmu core — 每游戏补丁清单解析与查询（R11-19，详见 include/vgemu/patch_plan.h）
// 只读一个由 App 写入的小 JSON 文件；不联网、不写文件、不执行任何脚本。无第三方依赖（自写严格 JSON 子集解析）。
#include "vgemu/patch_plan.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace vgemu {
namespace {

constexpr size_t kMaxPlanBytes = 512 * 1024;
constexpr size_t kMaxEntries = 1024;
constexpr size_t kMaxPathLen = 1024;
constexpr int kMaxJsonDepth = 32;

void append_utf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back((char)cp);
    } else if (cp <= 0x7FF) {
        out.push_back((char)(0xC0 | (cp >> 6)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back((char)(0xE0 | (cp >> 12)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else {
        out.push_back((char)(0xF0 | (cp >> 18)));
        out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    }
}

// ---------- 极简严格 JSON（RFC 8259 子集；含 \uXXXX 代理对；深度 ≤ 32）----------
struct JVal {
    enum Kind { Null, Bool, Num, Str, Arr, Obj };
    Kind kind = Null;
    bool b = false;
    double num = 0.0;
    std::string str;
    std::vector<JVal> arr;
    std::vector<std::pair<std::string, JVal>> obj;

    const JVal* get(const char* key) const {
        if (kind != Obj) return nullptr;
        for (const auto& kv : obj)
            if (kv.first == key) return &kv.second;
        return nullptr;
    }
};

class JP {
public:
    explicit JP(const std::string& s) : s_(s) {}

    bool parse(JVal& out, std::string& err) {
        skip_ws();
        if (!value(out, 0, err)) return false;
        skip_ws();
        if (pos_ != s_.size()) {
            err = "unexpected trailing content at byte " + std::to_string(pos_);
            return false;
        }
        return true;
    }

private:
    const std::string& s_;
    size_t pos_ = 0;

    void skip_ws() {
        while (pos_ < s_.size()) {
            char c = s_[pos_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') ++pos_;
            else break;
        }
    }

    bool fail(std::string& err, const char* msg) {
        err = std::string(msg) + " at byte " + std::to_string(pos_);
        return false;
    }

    bool value(JVal& out, int depth, std::string& err) {
        if (depth > kMaxJsonDepth) return fail(err, "JSON nesting too deep");
        if (pos_ >= s_.size()) return fail(err, "unexpected end of JSON");
        char c = s_[pos_];
        if (c == '{') return object(out, depth, err);
        if (c == '[') return array(out, depth, err);
        if (c == '"') {
            out.kind = JVal::Str;
            return string(out.str, err);
        }
        if (c == 't') return literal("true", out, JVal::Bool, true, err);
        if (c == 'f') return literal("false", out, JVal::Bool, false, err);
        if (c == 'n') return literal("null", out, JVal::Null, false, err);
        if (c == '-' || (c >= '0' && c <= '9')) return number(out, err);
        return fail(err, "unexpected character in JSON value");
    }

    bool literal(const char* lit, JVal& out, JVal::Kind kind, bool b, std::string& err) {
        size_t n = std::strlen(lit);
        if (s_.compare(pos_, n, lit) != 0) return fail(err, "invalid JSON literal");
        pos_ += n;
        out.kind = kind;
        out.b = b;
        return true;
    }

    bool number(JVal& out, std::string& err) {
        size_t start = pos_;
        if (pos_ < s_.size() && s_[pos_] == '-') ++pos_;
        size_t digits = 0;
        while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') {
            ++pos_;
            ++digits;
        }
        if (digits == 0) return fail(err, "invalid JSON number");
        if (pos_ < s_.size() && s_[pos_] == '.') {
            ++pos_;
            size_t frac = 0;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') {
                ++pos_;
                ++frac;
            }
            if (frac == 0) return fail(err, "invalid JSON number fraction");
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            size_t exp = 0;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') {
                ++pos_;
                ++exp;
            }
            if (exp == 0) return fail(err, "invalid JSON number exponent");
        }
        std::string tok = s_.substr(start, pos_ - start);
        out.kind = JVal::Num;
        out.num = std::strtod(tok.c_str(), nullptr);
        return true;
    }

    bool hex4(uint32_t& out) {
        if (pos_ + 4 > s_.size()) return false;
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = s_[pos_ + (size_t)i];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= (uint32_t)(c - '0');
            else if (c >= 'a' && c <= 'f') v |= (uint32_t)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= (uint32_t)(c - 'A' + 10);
            else return false;
        }
        pos_ += 4;
        out = v;
        return true;
    }

    bool string(std::string& out, std::string& err) {
        out.clear();
        if (pos_ >= s_.size() || s_[pos_] != '"') return fail(err, "expected string");
        ++pos_;
        while (pos_ < s_.size()) {
            unsigned char c = (unsigned char)s_[pos_];
            if (c == '"') {
                ++pos_;
                return true;
            }
            if (c == '\\') {
                ++pos_;
                if (pos_ >= s_.size()) return fail(err, "unterminated string escape");
                char e = s_[pos_++];
                switch (e) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        uint32_t hi = 0;
                        if (!hex4(hi)) return fail(err, "invalid \\u escape");
                        uint32_t cp = hi;
                        if (hi >= 0xD800 && hi <= 0xDBFF) {
                            if (pos_ + 2 > s_.size() || s_[pos_] != '\\' || s_[pos_ + 1] != 'u') return fail(err, "unpaired UTF-16 high surrogate");
                            pos_ += 2;
                            uint32_t lo = 0;
                            if (!hex4(lo)) return fail(err, "invalid \\u escape");
                            if (lo < 0xDC00 || lo > 0xDFFF) return fail(err, "invalid UTF-16 low surrogate");
                            cp = 0x10000 + ((hi - 0xD800) << 10) + (lo - 0xDC00);
                        } else if (hi >= 0xDC00 && hi <= 0xDFFF) {
                            return fail(err, "unpaired UTF-16 low surrogate");
                        }
                        if (cp == 0) return fail(err, "NUL escape in string");
                        append_utf8(out, cp);
                        break;
                    }
                    default: return fail(err, "invalid string escape");
                }
                continue;
            }
            if (c < 0x20) return fail(err, "control character in string");
            out.push_back((char)c);
            ++pos_;
        }
        return fail(err, "unterminated string");
    }

    bool object(JVal& out, int depth, std::string& err) {
        out.kind = JVal::Obj;
        out.obj.clear();
        ++pos_;
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == '}') {
            ++pos_;
            return true;
        }
        while (true) {
            skip_ws();
            std::string key;
            if (!string(key, err)) return false;
            skip_ws();
            if (pos_ >= s_.size() || s_[pos_] != ':') return fail(err, "expected ':' in object");
            ++pos_;
            skip_ws();
            JVal v;
            if (!value(v, depth + 1, err)) return false;
            out.obj.emplace_back(std::move(key), std::move(v));
            skip_ws();
            if (pos_ >= s_.size()) return fail(err, "unterminated object");
            if (s_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (s_[pos_] == '}') {
                ++pos_;
                return true;
            }
            return fail(err, "expected ',' or '}' in object");
        }
    }

    bool array(JVal& out, int depth, std::string& err) {
        out.kind = JVal::Arr;
        out.arr.clear();
        ++pos_;
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == ']') {
            ++pos_;
            return true;
        }
        while (true) {
            skip_ws();
            JVal v;
            if (!value(v, depth + 1, err)) return false;
            out.arr.push_back(std::move(v));
            if (out.arr.size() > 65536) return fail(err, "JSON array too large");
            skip_ws();
            if (pos_ >= s_.size()) return fail(err, "unterminated array");
            if (s_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (s_[pos_] == ']') {
                ++pos_;
                return true;
            }
            return fail(err, "expected ',' or ']' in array");
        }
    }
};

const PatchPlanEntry* find_entry(const PatchPlan& plan, const std::string& norm) {
    for (const auto& e : plan.entries)
        if (e.path == norm) return &e;
    return nullptr;
}

std::mutex g_mu;
bool g_has_cache = false;
std::string g_env_cache;
PatchPlan g_plan;

}  // namespace

std::string patch_plan_normalize_path(const std::string& raw) {
    std::string out;
    const size_t n = raw.size();
    size_t i = 0;
    while (i <= n) {
        size_t j = i;
        while (j < n && raw[j] != '/' && raw[j] != '\\') ++j;
        std::string seg = raw.substr(i, j - i);
        if (!seg.empty() && seg != ".") {
            if (seg == "..") return std::string();
            if (seg.size() > kMaxPathLen) return std::string();
            if (!out.empty()) out.push_back('/');
            out += seg;
        }
        if (j >= n) break;
        i = j + 1;
    }
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    }
    if (out.size() > kMaxPathLen) return std::string();
    return out;
}

bool parse_patch_plan_json(const std::string& json, PatchPlan& out) {
    out = PatchPlan{};
    if (json.size() > kMaxPlanBytes) {
        out.error = "plan file too large";
        return false;
    }
    JVal root;
    std::string err;
    JP parser(json);
    if (!parser.parse(root, err)) {
        out.error = "invalid JSON: " + err;
        return false;
    }
    if (root.kind != JVal::Obj) {
        out.error = "top-level JSON value must be an object";
        return false;
    }
    if (const JVal* v = root.get("version")) {
        if (v->kind != JVal::Num || v->num != 1.0) {
            out.error = "unsupported plan version";
            return false;
        }
    }
    if (const JVal* r = root.get("root")) {
        if (r->kind == JVal::Str) out.root = r->str;
    }
    if (const JVal* re = root.get("reorder")) {
        if (re->kind == JVal::Bool) out.reorder = re->b;
    }
    const JVal* entries = root.get("entries");
    if (!entries || entries->kind != JVal::Arr) {
        out.error = "missing entries array";
        return false;
    }
    for (const JVal& e : entries->arr) {
        if (out.entries.size() >= kMaxEntries) {
            out.ignored++;
            continue;
        }
        if (e.kind != JVal::Obj) {
            out.ignored++;
            continue;
        }
        const JVal* pv = e.get("path");
        if (!pv || pv->kind != JVal::Str) {
            out.ignored++;
            continue;
        }
        std::string norm = patch_plan_normalize_path(pv->str);
        if (norm.empty()) {
            out.ignored++;
            continue;
        }
        if (find_entry(out, norm) != nullptr) {
            out.ignored++;  // 重复路径：以第一次出现为准
            continue;
        }
        PatchPlanEntry pe;
        pe.path = norm;
        if (const JVal* en = e.get("enabled")) {
            if (en->kind == JVal::Bool) pe.enabled = en->b;
        }
        if (const JVal* ov = e.get("order")) {
            if (ov->kind == JVal::Num && ov->num >= 0.0 && ov->num < 1000000.0) pe.order = (int)ov->num;
        }
        out.entries.push_back(std::move(pe));
    }
    out.active = true;
    out.error.clear();
    return true;
}

PatchPlan load_patch_plan_file(const std::string& path) {
    PatchPlan plan;
    plan.source = path;
    if (path.empty()) return plan;
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) {
        plan.error = "cannot open plan file";
        return plan;
    }
    std::string data;
    char buf[8192];
    size_t got = 0;
    bool too_big = false;
    while ((got = std::fread(buf, 1, sizeof buf, fp)) > 0) {
        data.append(buf, got);
        if (data.size() > kMaxPlanBytes) {
            too_big = true;
            break;
        }
    }
    std::fclose(fp);
    if (too_big) {
        plan.error = "plan file too large";
        return plan;
    }
    if (!parse_patch_plan_json(data, plan)) {
        if (plan.error.empty()) plan.error = "invalid patch plan";
        plan.active = false;
        return plan;
    }
    plan.source = path;
    return plan;
}

PatchPlan load_patch_plan_from_env() {
    const char* p = std::getenv("VGEMU_PATCH_PLAN");
    if (!p || !*p) return PatchPlan{};
    return load_patch_plan_file(std::string(p));
}

const PatchPlan& active_patch_plan() {
    const char* p = std::getenv("VGEMU_PATCH_PLAN");
    std::string env = p ? std::string(p) : std::string();
    std::lock_guard<std::mutex> lock(g_mu);
    if (!g_has_cache || env != g_env_cache) {
        g_env_cache = env;
        g_has_cache = true;
        g_plan = env.empty() ? PatchPlan{} : load_patch_plan_file(env);
    }
    return g_plan;
}

void reset_patch_plan_cache() {
    std::lock_guard<std::mutex> lock(g_mu);
    g_has_cache = false;
    g_env_cache.clear();
    g_plan = PatchPlan{};
}

bool patch_plan_allows(const std::string& relative_path) {
    const PatchPlan& plan = active_patch_plan();
    if (!plan.active) return true;
    std::string norm = patch_plan_normalize_path(relative_path);
    if (norm.empty()) return true;
    const PatchPlanEntry* e = find_entry(plan, norm);
    return e ? e->enabled : true;
}

int patch_plan_order(const std::string& relative_path) {
    const PatchPlan& plan = active_patch_plan();
    if (!plan.active) return -1;
    std::string norm = patch_plan_normalize_path(relative_path);
    if (norm.empty()) return -1;
    const PatchPlanEntry* e = find_entry(plan, norm);
    return e ? e->order : -1;
}

bool patch_plan_reorder_enabled() {
    const PatchPlan& plan = active_patch_plan();
    return plan.active && plan.reorder;
}

std::string patch_plan_status_line() {
    const PatchPlan& plan = active_patch_plan();
    int disabled = 0;
    for (const auto& e : plan.entries)
        if (!e.enabled) ++disabled;
    std::string line = "active=" + std::to_string(plan.active ? 1 : 0) +
                       " entries=" + std::to_string(plan.entries.size()) +
                       " disabled=" + std::to_string(disabled) +
                       " reorder=" + std::to_string(plan.reorder ? 1 : 0) +
                       " ignored=" + std::to_string(plan.ignored);
    if (!plan.error.empty()) line += " error=" + plan.error;
    return line;
}

}  // namespace vgemu
