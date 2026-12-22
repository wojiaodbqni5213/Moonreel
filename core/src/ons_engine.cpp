// VGEmu core — ONS（ONScripter / NScripter）引擎骨架实现
// 语义参考 ogap ee/onscripter（SarReader.cpp / NsaReader.cpp / DirectReader.cpp / ScriptHandler.cpp）
// 只实现可跑通模板/最小脚本的指令子集；未实现命令记录到 log_ 与 stats_.unsupported。
#include "vgemu/ons_engine.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "vgemu/audio.h"
#include "vgemu/fsutil.h"
#include "vgemu/image_io.h"
#include "vgemu/zip.h"

namespace vgemu {
namespace {

// 行内注释剥离：NScripter 里 ';' 之后是注释（如 `lsp 101,"...",160,400;NEW`），
// 但图片前缀 `:c;` / `:a/1,0,3;` 里也有 ';'，且可能没加引号。
// 规则：引号内的 ';' 一律保留；引号外，只有当前 token 不以 ':' 开头时才当作注释截断。
std::string strip_inline_comment(const std::string& s) {
    bool in_dq = false, in_sq = false;
    bool tok_colon = false;  // 当前 token 是否以 ':' 开头（图片前缀）
    bool tok_start = true;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c == '"' && !in_sq) { in_dq = !in_dq; tok_start = false; continue; }
        if (c == '\'' && !in_dq) { in_sq = !in_sq; tok_start = false; continue; }
        if (in_dq || in_sq) continue;
        if (c == ',' || c == ' ' || c == '\t') { tok_start = true; tok_colon = false; continue; }
        if (c == ';') {
            if (!tok_colon) return s.substr(0, i);
            continue;  // 图片前缀里的 ';'，保留
        }
        if (tok_start) { tok_colon = (c == ':'); tok_start = false; }
    }
    return s;
}

// 会改变画面的命令：print 之前若有过这些命令，就应让出一帧把画面刷出来
bool is_visual_command(const std::string& cmd) {
    static const char* kVisual[] = {"bg", "ld", "ldl", "ldh", "cl", "lsp", "lsph", "lsp2", "amsp2", "csp", "csp2",
                                    "vsp", "msp", "amsp", "allsphide", "allspresume", "exbtn_d", "exbtn",
                                    "btndef", "btn", "texton", "textoff", "setwindow"};
    for (const char* v : kVisual)
        if (cmd == v) return true;
    return false;
}

// 说话人名行判定（汉化移植版把名字单独输出一行，后面跟 br + 对话）：
// 短（<=6 码点）且不含标点/空格/引号。
bool is_speaker_line(const std::string& s) {
    auto cps = utf8_codepoints(s);
    if (cps.empty() || cps.size() > 6) return false;
    for (uint32_t c : cps) {
        if (c == ' ' || c == 0x3000) return false;
        if ((c >= 0x3001 && c <= 0x303F) || (c >= 0xFF00 && c <= 0xFFEF) || (c >= 0x2010 && c <= 0x2027))
            return false;
        if (c == '!' || c == '?' || c == '.' || c == ',' || c == '"' || c == '\'' || c == '-' || c == '~')
            return false;
    }
    return true;
}

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

std::string rtrim(const std::string& s) {
    size_t b = s.size();
    while (b > 0 && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) --b;
    return s.substr(0, b);
}

std::string lower(std::string s) {
    for (auto& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

std::string strip_quotes(const std::string& s) {
    std::string t = trim(s);
    if (t.size() >= 2) {
        char a = t.front(), b = t.back();
        if ((a == '"' && b == '"') || (a == '\'' && b == '\'') || (a == '`' && b == '`')) return t.substr(1, t.size() - 2);
    }
    return t;
}

std::vector<std::string> split_csv(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    bool in_q = false;
    char q = 0;
    for (char c : s) {
        if (in_q) {
            cur.push_back(c);
            if (c == q) in_q = false;
            continue;
        }
        if (c == '"' || c == '\'' || c == '`') {
            in_q = true;
            q = c;
            cur.push_back(c);
        } else if (c == ',') {
            out.push_back(trim(cur));
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    out.push_back(trim(cur));
    return out;
}

// 按单字符 sep 切分（不处理引号；用于 [1|name|voice] 文本标签）
std::vector<std::string> split_char(const std::string& s, char sep) {
    std::vector<std::string> out;
    size_t start = 0;
    for (;;) {
        size_t p = s.find(sep, start);
        if (p == std::string::npos) {
            out.push_back(s.substr(start));
            break;
        }
        out.push_back(s.substr(start, p - start));
        start = p + 1;
    }
    return out;
}

// token 是否像数值表达式（数字、负号、%变量、括号/运算符、数字别名）。用于 lsp 省略精灵编号的判定
bool ons_looks_numeric(const std::string& tok_in) {
    std::string t = trim(tok_in);
    if (t.size() >= 2 && (t.front() == '"' || t.front() == '`') ) return false;
    if (!t.empty() && t[0] == ':') return false;  // 图片前缀 :c;... / :s/...
    if (t.find('.') != std::string::npos && t.find_first_not_of("0123456789.-+ %()*/") != std::string::npos) return false;
    if (t.empty()) return false;
    for (char c : t) {
        if (std::isdigit((unsigned char)c) || c == '%' || c == '-' || c == '+' || c == '*' || c == '/' ||
            c == '(' || c == ')' || c == ' ' || c == '$')
            continue;
        return false;
    }
    return true;
}

// 最近邻缩放 Image（lsp2 / amsp2 的 scale_x, scale_y 百分比，100 = 原尺寸）
Image ons_scale_image(const Image& src, int sx, int sy) {
    if (src.width <= 0 || src.height <= 0) return Image{};
    int w = std::max(1, (int)((int64_t)src.width * sx / 100));
    int h = std::max(1, (int)((int64_t)src.height * sy / 100));
    if (w == src.width && h == src.height) return src;
    Image out;
    out.width = w;
    out.height = h;
    out.has_alpha = src.has_alpha;
    out.bgra.resize((size_t)w * (size_t)h * 4);
    for (int y = 0; y < h; ++y) {
        int syy = (int)((int64_t)y * src.height / h);
        if (syy >= src.height) syy = src.height - 1;
        const uint8_t* row = src.bgra.data() + (size_t)syy * (size_t)src.width * 4;
        uint8_t* drow = out.bgra.data() + (size_t)y * (size_t)w * 4;
        for (int x = 0; x < w; ++x) {
            int sxx = (int)((int64_t)x * src.width / w);
            if (sxx >= src.width) sxx = src.width - 1;
            const uint8_t* s = row + (size_t)sxx * 4;
            uint8_t* d = drow + (size_t)x * 4;
            d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = s[3];
        }
    }
    return out;
}

std::vector<std::string> split_ws(const std::string& s) {
    std::vector<std::string> out;
    size_t i = 0, n = s.size();
    while (i < n) {
        while (i < n && std::isspace((unsigned char)s[i])) ++i;
        if (i >= n) break;
        size_t start = i;
        bool in_q = false;
        char q = 0;
        while (i < n) {
            char c = s[i];
            if (in_q) {
                if (c == q) in_q = false;
                ++i;
            } else if (c == '"' || c == '\'' || c == '`') {
                in_q = true;
                q = c;
                ++i;
            } else if (std::isspace((unsigned char)c)) {
                break;
            } else {
                ++i;
            }
        }
        out.push_back(s.substr(start, i - start));
    }
    return out;
}

bool parse_hex_color(const std::string& tok, uint8_t rgb[3]) {
    std::string t = trim(tok);
    if (t.empty() || t[0] != '#') return false;
    std::string h = t.substr(1);
    if (h.size() == 3) h = std::string(1, h[0]) + h[0] + h[1] + h[1] + h[2] + h[2];
    if (h.size() < 6) return false;
    unsigned v = 0;
    for (int i = 0; i < 6; ++i) {
        char c = (char)std::tolower((unsigned char)h[i]);
        int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : -1;
        if (d < 0) return false;
        v = (v << 4) | (unsigned)d;
    }
    rgb[0] = (uint8_t)((v >> 16) & 0xff);
    rgb[1] = (uint8_t)((v >> 8) & 0xff);
    rgb[2] = (uint8_t)(v & 0xff);
    return true;
}

// 把参数串里未加引号的 `%x==1` 这类 token 拆成 `%x` `==` `1`
void split_operator_tokens(std::vector<std::string>& toks) {
    std::vector<std::string> out;
    for (const auto& t : toks) {
        if (t.find('"') != std::string::npos || t.find('\'') != std::string::npos || t.find('`') != std::string::npos) {
            out.push_back(t);
            continue;
        }
        size_t op_pos = std::string::npos, op_len = 0;
        for (size_t i = 0; i < t.size(); ++i) {
            if (i + 1 < t.size() && (t.compare(i, 2, "==") == 0 || t.compare(i, 2, "!=") == 0 ||
                                     t.compare(i, 2, ">=") == 0 || t.compare(i, 2, "<=") == 0)) {
                op_pos = i;
                op_len = 2;
                break;
            }
            if (t[i] == '=' || t[i] == '<' || t[i] == '>') {
                op_pos = i;
                op_len = 1;
                break;
            }
        }
        if (op_pos == std::string::npos || op_pos == 0) {
            out.push_back(t);
            continue;
        }
        if (op_pos > 0) out.push_back(t.substr(0, op_pos));
        out.push_back(t.substr(op_pos, op_len));
        if (op_pos + op_len < t.size()) out.push_back(t.substr(op_pos + op_len));
    }
    toks.swap(out);
}

bool is_cmp_op(const std::string& t) {
    return t == "==" || t == "=" || t == "!=" || t == ">=" || t == "<=" || t == ">" || t == "<";
}

bool valid_num_token(const std::string& t) {
    if (t.empty()) return false;
    size_t i = 0;
    if (t[0] == '-' || t[0] == '+') i = 1;
    if (i >= t.size()) return false;
    for (; i < t.size(); ++i)
        if (!std::isdigit((unsigned char)t[i])) return false;
    return true;
}

// ===== ONS 文本窗按词预折行 + 标点避头尾 =====
// 宽度模型与 soft_draw_text 完全一致：ASCII 码点宽 max(1,size/2)，非 ASCII 宽 size；
// 每个码点推进 (宽 + spacing)；字符能放进当前行当且仅当 cur_w + 宽 <= max_width。
// 预折行后的视觉行再用 max_width=0 绘制，不会二次折行；纯 CJK 的折行点也与原逐字模型一致。
struct OnsWrapUnit {
    std::string bytes;
    int kind = 0;  // 0 = 单个非 ASCII 码点（CJK/全角标点），1 = ASCII 连续非空白词，2 = 空白
    int adv = 0;   // 推进宽度（含 spacing）
    uint32_t first_cp = 0, last_cp = 0;
};

std::string ons_encode_utf8(uint32_t cp) {
    std::string s;
    if (cp < 0x80) {
        s.push_back((char)cp);
    } else if (cp < 0x800) {
        s.push_back((char)(0xC0 | (cp >> 6)));
        s.push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        s.push_back((char)(0xE0 | (cp >> 12)));
        s.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        s.push_back((char)(0x80 | (cp & 0x3F)));
    } else {
        s.push_back((char)(0xF0 | (cp >> 18)));
        s.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
        s.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        s.push_back((char)(0x80 | (cp & 0x3F)));
    }
    return s;
}

// 行首禁则（不能出现在行首）：句读/闭括号/省略号/长音符/小假名等。
bool ons_no_line_start(uint32_t c) {
    switch (c) {
        case 0x3001: case 0x3002: case 0xFF0C: case 0xFF0E: case 0xFF01: case 0xFF1F:
        case 0xFF1A: case 0xFF1B: case 0xFF09: case 0xFF3D: case 0xFF5D: case 0x300D:
        case 0x300F: case 0x300B: case 0x3009: case 0x3011: case 0x3015: case 0x3017:
        case 0x2025: case 0x2026: case 0x30FC: case 0x30FB: case 0xFF64: case 0xFF61:
        case ',': case '.': case '!': case '?': case ':': case ';': case ')': case ']': case '}':
            return true;
        default: break;
    }
    // 小假名 ぁぃぅぇぉっゃゅょゎ ァィゥェォッャュョヮ
    switch (c) {
        case 0x3041: case 0x3043: case 0x3045: case 0x3047: case 0x3049:
        case 0x3063: case 0x3083: case 0x3085: case 0x3087: case 0x308E:
        case 0x30A1: case 0x30A3: case 0x30A5: case 0x30A7: case 0x30A9:
        case 0x30C3: case 0x30E3: case 0x30E5: case 0x30E7: case 0x30EE:
            return true;
        default: return false;
    }
}

// 行尾禁则（不能出现在行尾）：开括号/开引号。
bool ons_no_line_end(uint32_t c) {
    switch (c) {
        case 0xFF3B: case 0xFF5B: case 0x300C: case 0x300E: case 0x300A: case 0x3008:
        case 0xFF08: case 0x3010: case 0x3014: case 0x201C: case 0x2018:
        case '[': case '{': case '(':
            return true;
        default: return false;
    }
}

std::vector<std::string> ons_wrap_lines(const std::string& line, int size, int spacing, int max_width) {
    std::vector<std::string> out;
    if (max_width <= 0) max_width = 1;
    if (size <= 0) size = 1;
    if (spacing < 0) spacing = 0;
    const auto cps = utf8_codepoints(line);
    auto char_w = [&](uint32_t cp) { return (cp < 0x80) ? std::max(1, size / 2) : size; };

    // 1) 切成单元：ASCII 连续可打印非空白 → 不可拆单词（字母/数字/撇号/连字符等整体保持）；
    //    空白 → Space；其余（CJK、全角标点、带音调拉丁字母等非 ASCII）逐码点可折行。
    std::vector<OnsWrapUnit> units;
    for (size_t i = 0; i < cps.size();) {
        uint32_t cp = cps[i];
        if (cp == '\r') { ++i; continue; }
        OnsWrapUnit u;
        if (cp == ' ' || cp == '\t') {
            u.kind = 2;
            u.first_cp = ' ';
            while (i < cps.size() && (cps[i] == ' ' || cps[i] == '\t')) {
                u.bytes += ons_encode_utf8(cps[i]);
                u.adv += char_w(cps[i]) + spacing;
                u.last_cp = cps[i];
                ++i;
            }
            units.push_back(std::move(u));
        } else if (cp >= 0x21 && cp <= 0x7E) {
            u.kind = 1;
            bool first = true;
            while (i < cps.size() && cps[i] >= 0x21 && cps[i] <= 0x7E) {
                if (first) { u.first_cp = cps[i]; first = false; }
                u.last_cp = cps[i];
                u.bytes += ons_encode_utf8(cps[i]);
                u.adv += char_w(cps[i]) + spacing;
                ++i;
            }
            units.push_back(std::move(u));
        } else {
            u.kind = 0;
            u.first_cp = u.last_cp = cp;
            u.bytes = ons_encode_utf8(cp);
            u.adv = char_w(cp) + spacing;
            ++i;
            units.push_back(std::move(u));
        }
    }

    std::vector<OnsWrapUnit> cur;
    int cur_w = 0;
    bool first_visual = true;
    auto commit_line = [&]() {
        // 换行处行尾空白不保留（避免把空格推到行尾影响对齐）
        size_t end = cur.size();
        while (end > 0 && cur[end - 1].kind == 2) --end;
        std::string s;
        for (size_t k = 0; k < end; ++k) s += cur[k].bytes;
        out.push_back(std::move(s));
        cur.clear();
        cur_w = 0;
    };
    // 单元末字符放得下：cur_w + (adv - spacing) <= max_width（adv 含每个字的 spacing）
    auto fits = [&](const OnsWrapUnit& u) { return cur_w + u.adv - spacing <= max_width; };
    auto append = [&](const OnsWrapUnit& u) {
        cur.push_back(u);
        cur_w += u.adv;
    };
    auto single_unit = [&](uint32_t cp) {
        OnsWrapUnit u;
        u.kind = (cp >= 0x21 && cp <= 0x7E) ? 1 : 0;
        u.first_cp = u.last_cp = cp;
        u.bytes = ons_encode_utf8(cp);
        u.adv = char_w(cp) + spacing;
        return u;
    };

    for (size_t ui = 0; ui < units.size(); ++ui) {
        const OnsWrapUnit& u = units[ui];
        if (u.kind == 2) {  // 空白
            if (cur.empty()) {
                if (first_visual) append(u);  // 逻辑行本身的首行前导空白保留（与原绘制一致）
                continue;                      // 折行后的行首空格丢弃
            }
            if (fits(u)) { append(u); continue; }
            commit_line();  // 空白放不下：结束当前行，后续空白在行首被丢弃
            first_visual = false;
            continue;
        }
        if (fits(u)) { append(u); continue; }
        if (!cur.empty()) {
            // 换行处先去掉行尾空白
            while (!cur.empty() && cur.back().kind == 2) {
                cur_w -= cur.back().adv;
                cur.pop_back();
            }
        }
        if (cur.empty()) {
            if (fits(u)) { append(u); continue; }
            // 单元本身宽于整行：逐码点硬拆（只有超长单词/单字超过行宽才会走到这里）
            const auto ucps = utf8_codepoints(u.bytes);
            for (uint32_t cp : ucps) {
                OnsWrapUnit one = single_unit(cp);
                if (!cur.empty() && cur_w + one.adv - spacing > max_width) {
                    commit_line();
                    first_visual = false;
                }
                append(one);
            }
            continue;
        }
        const bool need_pull = ons_no_line_start(u.first_cp) || ons_no_line_end(cur.back().last_cp);
        if (need_pull) {
            // 避头尾：把当前行尾字符（若是连续禁则标点则连同前面的标点一起）回拉到下一行，与 u 同排。
            // 例：「文字。」放不下 → 下一行放「字。」；「……？！」放不下 → 连同前一个字一起下移。
            std::vector<OnsWrapUnit> pulled;
            while (!cur.empty()) {
                pulled.insert(pulled.begin(), cur.back());
                cur_w -= cur.back().adv;
                cur.pop_back();
                if (!ons_no_line_start(pulled.front().first_cp)) break;
            }
            int total = u.adv - spacing;
            for (const auto& p : pulled) total += p.adv;
            if (total <= max_width || cur.empty()) {
                if (!cur.empty()) {
                    commit_line();
                    first_visual = false;
                }
                for (const auto& p : pulled) append(p);
                append(u);
                continue;
            }
            // 回拉后仍放不下（行宽极小等极端情况）：把标点/开括号留在本行（悬挂），不破坏避头尾。
            for (const auto& p : pulled) append(p);
            append(u);
            continue;
        }
        commit_line();
        first_visual = false;
        append(u);
    }
    if (!cur.empty() || out.empty()) commit_line();
    return out;
}

}  // namespace

OnsEngine::OnsEngine() = default;
OnsEngine::~OnsEngine() = default;

int OnsEngine::probe(const GameSource& src) const {
    if (!src.file_size) return 0;
    auto has = [&](const char* n) {
        uint64_t sz = 0;
        return src.file_size(n, sz) && sz > 0;
    };
    auto has_any = [&](std::initializer_list<const char*> names) {
        for (const char* n : names)
            if (has(n)) return true;
        return false;
    };
    bool script_plain = has_any({"0.txt", "00.txt", "0.utf", "00.utf", "0.u", "00.u"});
    bool script_dat = has_any({"nscript.dat", "nscr_sec.dat", "pscript.dat", "nscript.___"});
    bool has_script = script_plain || script_dat;
    bool has_nsa = has_any({"arc.nsa", "arc.___", "arc.sar", "arc1.nsa", "arc2.nsa", "00.ns2", "01.ns2", "00.ns3", "01.ns3"});
    bool has_font = has_any({"default.ttf", "default.ttc", "default.otf", "default.otc"});
    bool has_exe = has_any({"onscripter.exe", "onscripter-en.exe", "onscripter-jh.exe", "onscripter_ru.exe"});
    bool has_cfg = has_any({"ons.cfg", "ons_args", "game.id"});
    if (!has_script && !has_nsa) return 0;
    int score = 0;
    if (script_dat) score += 50;
    else if (script_plain) score += 38;
    if (has_nsa) score += 30;
    if (has_font) score += 10;
    if (has_exe) score += 10;
    if (has_cfg) score += 5;
    if (!has_script) score = std::min(score, 55);  // 只有归档+字体没有脚本：可疑，下调
    return std::min(score, 100);
}

int OnsEngine::archive_count() const {
    int n = 0;
    for (const auto& a : archives_) n += (int)a->entries().size();
    return n;
}

bool OnsEngine::archive_read(const std::string& name, std::vector<uint8_t>& out, std::string* err) const {
    return read_archive(name, out) ? true : (err ? (*err = "not found: " + name, false) : false);
}

bool OnsEngine::read_loose(const std::string& rel, std::vector<uint8_t>& out) const {
    if (!src_.read_file) return false;
    return src_.read_file(rel, out);
}

bool OnsEngine::read_archive(const std::string& rel, std::vector<uint8_t>& out) const {
    for (const auto& a : archives_) {
        int idx = a->find(rel);
        if (idx >= 0 && a->read((size_t)idx, out, nullptr)) return true;
    }
    return false;
}

bool OnsEngine::read_asset(const std::string& rel, std::vector<uint8_t>& out) const {
    if (read_loose(rel, out)) return true;
    return read_archive(rel, out);
}

bool OnsEngine::load_script(std::string* err) {
    auto rd = [&](const std::string& rel, std::vector<uint8_t>& out) { return read_loose(rel, out); };
    std::vector<std::vector<uint8_t>> parts;
    std::string script_name, encoding;
    int encrypt_mode = 0;
    bool force_utf8 = false;
    bool found = false;

    auto collect_plain = [&](const char* ext) -> bool {
        // 0..99：先试 %d.<ext> 再试 %02d.<ext>（与 ONScripter 一致）
        std::vector<std::vector<uint8_t>> got;
        std::vector<std::string> names;
        for (int i = 0; i < 100; ++i) {
            char a[32], b[32];
            std::snprintf(a, sizeof(a), "%d.%s", i, ext);
            std::snprintf(b, sizeof(b), "%02d.%s", i, ext);
            std::vector<uint8_t> buf;
            if (rd(a, buf)) {
                got.push_back(std::move(buf));
                names.push_back(a);
            } else if (rd(b, buf)) {
                got.push_back(std::move(buf));
                names.push_back(b);
            }
        }
        if (got.empty()) return false;
        parts = std::move(got);
        script_name = names.front();
        if (names.size() > 1) script_name += "+" + std::to_string(names.size() - 1);
        return true;
    };

    if (collect_plain("txt")) {
        found = true;
        encrypt_mode = 0;
    } else if (collect_plain("utf")) {
        found = true;
        encrypt_mode = 0;
        force_utf8 = true;
    } else {
        std::vector<uint8_t> raw;
        if (rd("nscr_sec.dat", raw)) {
            found = true;
            encrypt_mode = 2;
            script_name = "nscr_sec.dat";
        } else if (rd("nscript.___", raw)) {
            if (err) *err = "nscript.___ 需要 --key-exe 的 key table（骨架暂不支持 key table 解密）";
            return false;
        } else if (rd("nscript.dat", raw)) {
            found = true;
            encrypt_mode = 1;
            script_name = "nscript.dat";
        } else if (rd("pscript.dat", raw)) {
            found = true;
            encrypt_mode = 1;
            force_utf8 = true;
            script_name = "pscript.dat";
        }
        if (found) parts.push_back(std::move(raw));
    }
    if (!found) {
        if (err) *err = "未找到 NScripter 脚本（0.txt / 0.utf / nscript.dat / nscr_sec.dat / pscript.dat）";
        return false;
    }

    // 解密 + 逐文件编码检测并拼接为 UTF-8
    // （补丁版 ONS 常混用 GBK 与 UTF-8/带 BOM 的脚本，不能把整个脚本包按单一编码解码）
    std::string decoded;
    std::string enc_seen;
    auto add_enc = [&](const char* e) {
        if (enc_seen.find(e) == std::string::npos) {
            if (!enc_seen.empty()) enc_seen += "+";
            enc_seen += e;
        }
    };
    for (auto& p : parts) {
        if (encrypt_mode == 1) {
            for (auto& c : p) c ^= 0x84;
        } else if (encrypt_mode == 2) {
            static const uint8_t magic[5] = {0x79, 0x57, 0x0d, 0x80, 0x04};
            for (size_t i = 0; i < p.size(); ++i) p[i] ^= magic[i % 5];
        }
        bool part_bom = p.size() >= 3 && p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF;
        if (part_bom) p.erase(p.begin(), p.begin() + 3);
        bool ascii = true;
        for (uint8_t c : p)
            if (c >= 0x80) {
                ascii = false;
                break;
            }
        if (ascii) {
            decoded.append((const char*)p.data(), p.size());
            decoded.push_back('\n');
            continue;
        }
        std::string raw((const char*)p.data(), p.size());
        if (game_cfg_.text.has_encoding) {
            std::string u, derr; TextEncoding used = TextEncoding::Unknown;
            if (game_config_decode_text(game_cfg_, p.data(), p.size(), u, &used, &derr)) {
                log_ += std::string("[vgemu_config] script part decoded as ") + text_encoding_name(used) + "\n";
                add_enc(text_encoding_name(used));
                decoded += u;
                decoded.push_back('\n');
                continue;
            }
            // 显式编码严格失败：不回退到 UTF-8/GBK/CP932 自动启发，直接报错失败。
            log_ += "[vgemu_config] script decode failed (" + derr + "); strict, no fallback\n";
            if (err) *err = "vgemu_config: script decode failed (" + derr + ")";
            return false;
        }
        if (force_utf8 || part_bom || is_valid_utf8(raw)) {
            add_enc("utf-8");
            decoded += raw;
        } else {
            // 粗略区分 GBK / CP932：GBK 汉字两字节的尾字节常落在 0xA1..0xFE，
            // 按 CP932 规则会被当成半角片假名单字节（0xA1..0xDF）→ 半角字节非常多即判 GBK
            size_t hw = 0, db = 0;
            for (size_t i = 0; i < raw.size();) {
                uint8_t c = (uint8_t)raw[i];
                if (c < 0x80) {
                    ++i;
                } else if (c >= 0xA1 && c <= 0xDF) {
                    ++hw;
                    ++i;
                } else if ((c >= 0x81 && c <= 0x9F) || (c >= 0xE0 && c <= 0xFC)) {
                    ++db;
                    i += 2;
                } else {
                    ++i;
                }
            }
            bool prefer_gbk = hw > 16 && hw > db * 2;
            bool ok = false;
            std::string u;
            if (!prefer_gbk) {
                u = cp932_to_utf8(raw, &ok);
                if (ok) add_enc("cp932");
            }
            if (!ok) {
                std::string g = gbk_to_utf8(raw, &ok);
                if (ok) {
                    u = g;
                    add_enc("gbk");
                } else {
                    u = cp932_to_utf8(raw, nullptr);
                    if (u.empty()) u = raw;
                    add_enc("cp932");
                }
            }
            decoded += u;
        }
        decoded.push_back('\n');
    }
    encoding = enc_seen.empty() ? "ascii" : enc_seen;
    // 统一换行
    std::string norm;
    norm.reserve(decoded.size());
    for (size_t i = 0; i < decoded.size(); ++i) {
        char c = decoded[i];
        if (c == '\r') {
            if (i + 1 < decoded.size() && decoded[i + 1] == '\n') continue;
            norm.push_back('\n');
        } else {
            norm.push_back(c);
        }
    }
    stats_.script_name = script_name;
    stats_.encoding = encoding;

    // 画面尺寸：;$V-1G200S800,600L10000 或 ;mode800
    size_t limit = std::min<size_t>(norm.size(), 2048);
    int cfg_w = 0, cfg_h = 0;
    for (size_t i = 0; i + 3 < limit; ++i) {
        if (norm[i] == 'S' && std::isdigit((unsigned char)norm[i + 1])) {
            size_t j = i + 1;
            int w = 0, h = 0;
            while (j < limit && std::isdigit((unsigned char)norm[j])) w = w * 10 + (norm[j++] - '0');
            if (j < limit && norm[j] == ',') {
                ++j;
                while (j < limit && std::isdigit((unsigned char)norm[j])) h = h * 10 + (norm[j++] - '0');
                if (w >= 200 && w <= 4096 && h >= 150 && h <= 4096) {
                    cfg_w = w;
                    cfg_h = h;
                    break;
                }
            }
        }
    }
    size_t mp = norm.find("mode");
    while (mp != std::string::npos && mp < limit) {
        size_t j = mp + 4;
        int mode = 0;
        while (j < norm.size() && std::isdigit((unsigned char)norm[j])) mode = mode * 10 + (norm[j++] - '0');
        if (mode == 400) { cfg_w = 400; cfg_h = 300; break; }
        if (mode == 640) { cfg_w = 640; cfg_h = 480; break; }
        if (mode == 800) { cfg_w = 800; cfg_h = 600; break; }
        if (mode == 1024) { cfg_w = 1024; cfg_h = 768; break; }
        if (mode == 1280) { cfg_w = 1280; cfg_h = 960; break; }
        mp = norm.find("mode", mp + 1);
    }
    if (cfg_w > 0) {
        width_ = cfg_w;
        height_ = cfg_h;
    } else {
        width_ = 640;
        height_ = 480;
    }
    stats_.width = width_;
    stats_.height = height_;

    parse_script(norm);
    if (stats_.lines == 0) {
        if (err) *err = "脚本为空或无法解析: " + script_name;
        return false;
    }
    return true;
}

void OnsEngine::parse_script(const std::string& text) {
    lines_.clear();
    labels_exact_.clear();
    labels_lower_.clear();
    // 文本行：按 @ / \ 分段输出，行尾 ` 表示结束（普通过），无标记默认按 @ 等待点击
    auto emit_text_line = [this](std::string body, int line_no) {
        bool ended_tick = false;
        if (!body.empty() && body.back() == '`' && body.size() >= 2) {
            body.pop_back();
            ended_tick = true;
        }
        if (body.size() == 1 && body[0] == '`') {
            body.clear();
            ended_tick = true;
        }
        auto emit_text = [&](const std::string& seg_text, char mode) {
            Line ln;
            ln.kind = Line::Text;
            ln.text_mode = mode;
            ln.text = seg_text;
            ln.line_no = line_no;
            lines_.push_back(std::move(ln));
        };
        std::string cur;
        bool any_seg = false;
        for (char c : body) {
            if (c == '@' || c == '\\') {
                emit_text(cur, c);
                cur.clear();
                any_seg = true;
                continue;
            }
            cur.push_back(c);
        }
        if (!cur.empty() || ended_tick || !any_seg)
            emit_text(cur, ended_tick ? '`' : '@');
    };
    size_t pos = 0;
    int line_no = 0;
    while (pos <= text.size()) {
        size_t nl = text.find('\n', pos);
        std::string raw = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = (nl == std::string::npos) ? text.size() + 1 : nl + 1;
        ++line_no;
        // 去行首空白（全角空格也当作空白跳过）
        size_t a = 0;
        while (a < raw.size() && (raw[a] == ' ' || raw[a] == '\t')) ++a;
        std::string s = rtrim(raw.substr(a));
        if (s.empty()) continue;
        if (s[0] == '*') {
            std::string name = trim(s.substr(1));
            if (name.empty()) continue;
            Line ln;
            ln.kind = Line::Label;
            ln.text = name;
            ln.line_no = line_no;
            labels_exact_[name] = lines_.size();
            labels_lower_[lower(name)] = lines_.size();
            lines_.push_back(std::move(ln));
            continue;
        }
        if (s[0] == '`' || s[0] == '@' || s[0] == '\\') {
            // 文本行：` 开头，行内/行尾的 ` @ \ 为点击等待/换页标记（@ 与 \ 可出现在行中）
            emit_text_line((s[0] == '`') ? s.substr(1) : s, line_no);
            continue;
        }
        // 命令行：去掉不在引号里的 ; 注释
        std::string code;
        bool in_q = false;
        char q = 0;
        for (char c : s) {
            if (in_q) {
                code.push_back(c);
                if (c == q) in_q = false;
                continue;
            }
            if (c == '"' || c == '`' || c == '\'') {
                in_q = true;
                q = c;
                code.push_back(c);
            } else if (c == ';') {
                break;
            } else {
                code.push_back(c);
            }
        }
        code = trim(code);
        if (code.empty()) continue;
        // 一行可含多个以 ':' 分隔的命令（引号内的 ':' 属于参数，例如 ":a/1,0,3;file"）
        size_t seg_start = 0;
        for (;;) {
            size_t j = seg_start;
            char q = 0;
            while (j < code.size()) {
                char c = code[j];
                if (q) {
                    if (c == q) q = 0;
                } else if (c == '"' || c == '\'' || c == '`') {
                    q = c;
                } else if (c == ':') {
                    break;
                }
                ++j;
            }
            std::string seg = trim(code.substr(seg_start, j - seg_start));
            if (!seg.empty()) {
                size_t sp = 0;
                while (sp < seg.size() && !std::isspace((unsigned char)seg[sp]) && seg[sp] != '"') ++sp;
                // ONScripter 汉化移植版常省略 ` 前缀：命令名必为纯 ASCII，
                // 故首 token 含非 ASCII 字节（中文/日文）或行尾带 \ / @ 换页标记时，按文本行处理。
                bool head_nonascii = false;
                for (size_t k = 0; k < sp; ++k)
                    if ((unsigned char)seg[k] >= 0x80) { head_nonascii = true; break; }
                char tail = seg.back();
                bool tail_mark = (tail == '\\' || tail == '@' || tail == '`');
                if (head_nonascii || tail_mark) {
                    emit_text_line(seg, line_no);
                    if (j >= code.size()) break;
                    seg_start = j + 1;
                    continue;
                }
                Line ln;
                ln.kind = Line::Cmd;
                ln.cmd = lower(seg.substr(0, sp));
                ln.args = trim(seg.substr(sp));
                ln.line_no = line_no;
                lines_.push_back(std::move(ln));
            }
            if (j >= code.size()) break;
            seg_start = j + 1;
        }
    }
    stats_.lines = (int)lines_.size();
    stats_.labels = (int)labels_exact_.size();
    stats_.commands = 0;
    for (const auto& l : lines_)
        if (l.kind == Line::Cmd) ++stats_.commands;
    scan_aliases();
}

void OnsEngine::scan_aliases() {
    stralias_.clear();
    numalias_.clear();
    defsubs_.clear();
    stats_.title.clear();
    for (const auto& l : lines_) {
        if (l.kind != Line::Cmd) continue;
        if (l.cmd == "stralias") {
            auto parts = split_csv(l.args);
            if (parts.size() >= 2) stralias_[lower(trim(parts[0]))] = strip_quotes(parts[1]);
        } else if (l.cmd == "numalias") {
            auto parts = split_csv(l.args);
            if (parts.size() >= 2) numalias_[lower(trim(parts[0]))] = std::atoi(parts[1].c_str());
        } else if (l.cmd == "defsub") {
            std::string name = lower(trim(l.args));
            if (!name.empty()) defsubs_.push_back(name);
        } else if (l.cmd == "caption") {
            stats_.title = strip_quotes(l.args);
        }
    }
}

bool OnsEngine::start(const GameSource& src, std::string* err) {
    running_ = false;
    finished_ = false;
    err_.clear();
    log_.clear();
    status_.clear();
    stats_ = OnsStats{};
    archives_.clear();
    archive_names_.clear();
    labels_exact_.clear();
    labels_lower_.clear();
    lines_.clear();
    vars_.clear();
    call_stack_.clear();
    pc_ = 0;
    src_ = src;
    // R7-09: per-game 外置配置（json > env > auto）。
    if (!load_vgemu_config(src.root, game_cfg_)) { err_ = "vgemu_config: " + game_cfg_.error; if (err) *err = err_; return false; }
    for (const auto& n : game_cfg_.notes) log_ += "[vgemu_config] " + n + "\n";
    if (game_cfg_.text.has_font_file) {
        std::string fp, fe;
        if (game_config_resolve_font(game_cfg_, src.root, fp, &fe)) log_ += "[vgemu_config] font_file=" + fp + " (字体族覆盖由平台字形光栅/宿主消费；游戏自带 default.ttf 仍优先)\n";
        else log_ += "[vgemu_config] font ignored: " + fe + "\n";
    }
    store_.set_dir(save_dir_);
    ui_mode_ = 0;
    ui_msg_.clear();
    ui_reload_settings();
    if (src.root.empty()) {
        err_ = "empty game root";
        if (err) *err = err_;
        return false;
    }
    // 打开 NSA 归档（顺序：patch/arc.nsa → arc.nsa → arc1..9 → patch/arc1..9）
    auto try_archive = [&](const std::string& rel) {
        uint64_t sz = 0;
        if (!src.file_size || !src.file_size(rel, sz) || sz < 6) return;
        auto a = std::make_unique<NsaArchive>();
        std::string e;
        if (a->open(src.root + "/" + rel, &e)) {
            stats_.archive_files += (int)a->entries().size();
            archives_.push_back(std::move(a));
            archive_names_.push_back(rel);
            log_ += "[nsa] " + rel + " entries=" + std::to_string(archives_.back()->entries().size()) + "\n";
        } else {
            log_ += "[nsa] " + rel + " open failed: " + e + "\n";
        }
    };
    try_archive("patch/arc.nsa");
    try_archive("arc.nsa");
    for (int i = 1; i <= 9; ++i) try_archive("arc" + std::to_string(i) + ".nsa");
    for (int i = 1; i <= 9; ++i) try_archive("patch/arc" + std::to_string(i) + ".nsa");
    uint64_t dummy = 0;
    bool has_enc_archive = src.file_size && src.file_size("arc.___", dummy);
    if (has_enc_archive) {
        log_ += "[nsa] arc.___ 为加密归档，需要 exe 里的 key table；骨架暂不支持（按散文件继续）\n";
        stats_.unsupported++;
    }

    std::string e;
    if (!load_script(&e)) {
        err_ = e;
        if (err) *err = err_;
        status_ = "ONS: " + e;
        return false;
    }
    reset_state();

    // 起始位置：NScripter 的 game 指令结束定义区并跳到 *start 标签（中间通常是子程序区，
    // 例如 Rewrite 移植版：game 之后是 20000+ 行 defsub 子程序，*start 在文件更后面）；
    // 没有 *start 时退回 game 的下一行，没有 game 时从 0 开始
    size_t start_pc = 0;
    bool found_game = false;
    for (size_t i = 0; i < lines_.size(); ++i) {
        if (lines_[i].kind == Line::Cmd && lines_[i].cmd == "game") {
            start_pc = i + 1;
            found_game = true;
            break;
        }
    }
    {
        int st = find_label("start");
        if (st >= 0) start_pc = (size_t)st;
        else if (!found_game) start_pc = 0;
    }
    pc_ = std::min(start_pc, lines_.size());
    running_ = true;

    status_ = "ONS: script=" + stats_.script_name + " enc=" + stats_.encoding + " " + std::to_string(width_) + "x" +
              std::to_string(height_) + " lines=" + std::to_string(stats_.lines) + " labels=" + std::to_string(stats_.labels) +
              " archives=" + std::to_string(archives_.size()) + " files=" + std::to_string(stats_.archive_files);
    return true;
}

void OnsEngine::reset_state() {
    vars_.clear();
    named_vars_.clear();
    str_vars_.clear();
    for_stack_.clear();
    param_stack_.clear();
    exbtns_.clear();
    timer_start_ms_ = 0;
    call_stack_.clear();
    bg_ = Image{};
    bg_valid_ = false;
    for (auto& t : standing_) t = Texture{};
    sprites_.clear();
    btndef_img_ = Image{};
    btndef_valid_ = false;
    buttons_.clear();
    choices_.clear();
    select_active_ = false;
    win_ = Window{};
    page_text_.clear();
    text_mode_ = false;
    wait_ = Wait::None;
    wait_var_ = kNoWaitVar;
    clock_ms_ = 0;
    wait_until_ms_ = 0;
    pointer_x_ = pointer_y_ = 0;
    click_left_ = click_right_ = false;
    auto_click_timer_ = 0;
    auto_click_phase_ = 0;
    bgm_ = Bgm{};
    clear_on_next_text_ = false;
    stats_.images_loaded = stats_.images_failed = stats_.unsupported = 0;
    unsupported_seen_.clear();
    video_seen_.clear();
    video_dec_.reset();
    video_img_ = Image{};
    video_playing_ = false;
    video_cancel_ = true;
    video_ms_ = 0;
    video_frame_ms_ = 33;
    music_played_.clear();
    visual_dirty_ = false;
    yield_frame_ = false;
    sprite_order_ = 0;
    textgosub_label_ = -1;
    textgosub_pending_ = false;
    textbtn_wait_ = false;
    surface_.reset(width_, height_);
}

int OnsEngine::find_label(const std::string& name) const {
    std::string n = trim(name);
    while (!n.empty() && n[0] == '*') n.erase(n.begin());
    auto it = labels_exact_.find(n);
    if (it != labels_exact_.end()) return (int)it->second;
    auto it2 = labels_lower_.find(lower(n));
    if (it2 != labels_lower_.end()) return (int)it2->second;
    return -1;
}

bool OnsEngine::has_label(const std::string& name) const { return find_label(name) >= 0; }

std::string OnsEngine::resolve_str(const std::string& tok) {
    std::string t = trim(tok);
    if (t.empty()) return t;
    // 引号字面量 / 字符串变量 / 拼接表达式都走表达式求值
    if (t[0] == '"' || t[0] == '\'' || t[0] == '`' || t[0] == '$' || t.find('+') != std::string::npos)
        return eval_str_expr(t);
    std::string s = strip_quotes(t);
    auto it = stralias_.find(lower(s));
    if (it != stralias_.end()) return it->second;
    return s;
}

int OnsEngine::var_index(const std::string& name, bool create) {
    if (valid_num_token(name)) return std::atoi(name.c_str());
    std::string ln = lower(name);
    auto it = numalias_.find(ln);
    if (it != numalias_.end()) return it->second;
    auto nt = named_vars_.find(ln);
    if (nt != named_vars_.end()) return nt->second;
    if (!create) return 0;  // 未定义的命名变量读取为 0
    int idx = -(int)named_vars_.size() - 1;  // 负数索引：与数字编号变量区分
    named_vars_[ln] = idx;
    return idx;
}

int64_t OnsEngine::get_num_var(const std::string& name) {
    auto it = vars_.find(var_index(name, false));
    return it == vars_.end() ? 0 : it->second;
}

std::string OnsEngine::get_str_var(const std::string& name, bool create) {
    auto it = str_vars_.find(var_index(name, create));
    return it == str_vars_.end() ? std::string() : it->second;
}

void OnsEngine::set_str_var(const std::string& name, const std::string& v) {
    str_vars_[var_index(name, true)] = v;
}

// NScripter 数值表达式：%变量 / $变量(转数字) / numalias / 十进制数字 / + - * / % / 一元 - / 括号
int64_t OnsEngine::eval_num_expr(const std::string& s) {
    size_t p = 0, n = s.size();
    auto skip_ws = [&]() {
        while (p < n && std::isspace((unsigned char)s[p])) ++p;
    };
    std::function<int64_t()> parse_expr, parse_term, parse_unary, parse_primary;
    parse_primary = [&]() -> int64_t {
        skip_ws();
        if (p >= n) return 0;
        char c = s[p];
        if (c == '(') {
            ++p;
            int64_t v = parse_expr();
            skip_ws();
            if (p < n && s[p] == ')') ++p;
            return v;
        }
        if (c == '%') {
            ++p;
            size_t st = p;
            while (p < n && (std::isalnum((unsigned char)s[p]) || s[p] == '_')) ++p;
            return get_num_var(s.substr(st, p - st));
        }
        if (c == '$') {
            ++p;
            size_t st = p;
            while (p < n && (std::isalnum((unsigned char)s[p]) || s[p] == '_')) ++p;
            std::string sv = get_str_var(s.substr(st, p - st), false);
            return sv.empty() ? 0 : std::atoll(sv.c_str());
        }
        if (std::isdigit((unsigned char)c)) {
            size_t st = p;
            while (p < n && std::isdigit((unsigned char)s[p])) ++p;
            return std::atoll(s.substr(st, p - st).c_str());
        }
        if (std::isalpha((unsigned char)c) || c == '_') {
            size_t st = p;
            while (p < n && (std::isalnum((unsigned char)s[p]) || s[p] == '_' || s[p] == '.')) ++p;
            std::string nm = lower(s.substr(st, p - st));
            auto it = numalias_.find(nm);
            if (it != numalias_.end()) {
                auto v = vars_.find(it->second);
                return v == vars_.end() ? 0 : v->second;
            }
            return 0;
        }
        ++p;  // 跳过未知字符，避免死循环
        return 0;
    };
    parse_unary = [&]() -> int64_t {
        skip_ws();
        if (p < n && s[p] == '-') {
            ++p;
            return -parse_unary();
        }
        if (p < n && s[p] == '+') {
            ++p;
            return parse_unary();
        }
        return parse_primary();
    };
    parse_term = [&]() -> int64_t {
        int64_t v = parse_unary();
        for (;;) {
            skip_ws();
            if (p >= n) break;
            char c = s[p];
            if (c != '*' && c != '/' && c != '%') break;
            if (c == '%') {
                // 区分取模与下一个 %变量：% 后面（可隔空白）紧跟名字字符视为不是取模
                size_t q = p + 1;
                while (q < n && std::isspace((unsigned char)s[q])) ++q;
                if (q < n && (std::isalpha((unsigned char)s[q]) || s[q] == '_')) break;
            }
            ++p;
            int64_t r = parse_unary();
            if (c == '*') v *= r;
            else if (c == '/') v = r ? v / r : 0;
            else v = r ? v % r : 0;
        }
        return v;
    };
    parse_expr = [&]() -> int64_t {
        int64_t v = parse_term();
        for (;;) {
            skip_ws();
            if (p >= n) break;
            char c = s[p];
            if (c != '+' && c != '-') break;
            ++p;
            int64_t r = parse_term();
            v = (c == '+') ? v + r : v - r;
        }
        return v;
    };
    return parse_expr();
}

// NScripter 字符串表达式：顶层 '+' 连接各操作数；操作数 = 引号字面量 / $变量 / stralias / 裸文本
std::string OnsEngine::eval_str_expr(const std::string& s) {
    std::string out;
    size_t i = 0, n = s.size();
    auto skip_ws = [&]() {
        while (i < n && std::isspace((unsigned char)s[i])) ++i;
    };
    auto is_op_plus = [&]() {
        skip_ws();
        return i < n && s[i] == '+';
    };
    skip_ws();
    while (i < n) {
        skip_ws();
        if (i >= n) break;
        char c = s[i];
        if (c == '"' || c == '\'' || c == '`') {
            char q = c;
            ++i;
            while (i < n && s[i] != q) out.push_back(s[i++]);
            if (i < n) ++i;
        } else if (c == '$') {
            ++i;
            size_t st = i;
            while (i < n && (std::isalnum((unsigned char)s[i]) || s[i] == '_')) ++i;
            out += get_str_var(s.substr(st, i - st), false);
        } else {
            // 裸文本：读到顶层 '+' 之前（去尾空白）
            size_t st = i;
            char q = 0;
            while (i < n) {
                char cc = s[i];
                if (q) {
                    if (cc == q) q = 0;
                    ++i;
                } else if (cc == '"' || cc == '\'' || cc == '`') {
                    q = cc;
                    ++i;
                } else if (cc == '+') {
                    break;
                } else {
                    ++i;
                }
            }
            std::string lit = s.substr(st, i - st);
            size_t b = lit.size();
            while (b > 0 && std::isspace((unsigned char)lit[b - 1])) --b;
            // 裸单词做 stralias 解析
            std::string trimmed = lit.substr(0, b);
            auto it = stralias_.find(lower(trimmed));
            out += (it != stralias_.end()) ? it->second : trimmed;
        }
        if (is_op_plus()) {
            ++i;
            continue;
        }
        break;
    }
    return out;
}

int64_t OnsEngine::resolve_num(const std::string& tok) {
    std::string t = trim(tok);
    if (t.empty()) return 0;
    return eval_num_expr(t);
}

void OnsEngine::set_var(const std::string& tok, int64_t value) {
    std::string t = trim(tok);
    if (t.empty() || t[0] != '%') return;
    std::string name = t.substr(1);
    vars_[var_index(name, true)] = value;
}

void OnsEngine::parse_window(const std::string& args) {
    auto parts = split_csv(args);
    auto num = [&](size_t i, int def) -> int {
        if (i >= parts.size()) return def;
        return std::atoi(parts[i].c_str());
    };
    if (parts.size() >= 6) {
        win_.x = num(0, win_.x);
        win_.y = num(1, win_.y);
        int cols = num(2, 0);  // NScripter setwindow 第 3 个参数是"每行字符数"，不是像素宽
        win_.lines = std::max(1, num(3, win_.lines));
        win_.font_x = std::max(8, num(4, win_.font_x));
        win_.font_y = std::max(8, num(5, win_.font_y));
        if (cols > 0) win_.width = std::max(8, cols * std::max(win_.font_x, win_.font_y));
    }
    if (parts.size() >= 8) {
        win_.spacing_x = num(6, 0);
        win_.spacing_y = num(7, 4);
    }
    for (size_t i = 0; i < parts.size(); ++i) {
        uint8_t rgb[3];
        if (parse_hex_color(parts[i], rgb)) {
            // setwindow 的 #RRGGBB 是文字颜色；后面 4 个数是窗口矩形
            std::memcpy(win_.color, rgb, 3);
            if (i + 4 < parts.size()) {
                win_.has_box = true;
                win_.box_x = num(i + 1, 0);
                win_.box_y = num(i + 2, 0);
                win_.box_w = num(i + 3, 0);
                win_.box_h = num(i + 4, 0);
            }
        }
    }
    if (parts.size() >= 12 && win_.has_box == false) win_.shadow = num(10, 1) != 0;
    if (win_.has_box) {
        // 骨架用深色半透明窗口底衬托文字（原版窗口底图未实现）
        win_.box[0] = win_.box[1] = win_.box[2] = 0;
        win_.shadow = true;
    }
}

bool OnsEngine::load_image(const std::string& raw_name, Image& out, bool is_bg) {
    std::string name = resolve_str(raw_name);
    // NScripter 图片前缀：":c;"、":a/1,0,3;"、":l;"、":r;"（对齐/alpha 混合/动画格）等，取 ';' 之后为文件名
    if (!name.empty() && name[0] == ':') {
        size_t semi = name.find(';');
        if (semi != std::string::npos) name = name.substr(semi + 1);
    }
    std::string n = name;
    for (auto& c : n)
        if (c == '\\') c = '/';
    std::vector<std::string> cands;
    auto add = [&](const std::string& c) {
        if (!c.empty() && std::find(cands.begin(), cands.end(), c) == cands.end()) cands.push_back(c);
    };
    auto has_ext = [](const std::string& s) {
        size_t sl = s.find_last_of('/');
        size_t dot = s.find_last_of('.');
        return dot != std::string::npos && (sl == std::string::npos || dot > sl);
    };
    if (has_ext(n)) {
        add(n);
        add((is_bg ? "bgimage/" : "fgimage/") + n);
        add("image/" + n);
    } else {
        static const char* exts[] = {".jpg", ".png", ".bmp", ".webp", ".JPG", ".PNG"};
        add(n);
        for (const char* e : exts) add(n + e);
        for (const char* pre : {is_bg ? "bgimage/" : "fgimage/", "image/", ""}) {
            add(std::string(pre) + n);
            for (const char* e : exts) add(std::string(pre) + n + e);
        }
    }
    for (const auto& c : cands) {
        std::vector<uint8_t> bytes;
        if (!read_asset(c, bytes)) continue;
        std::string e;
        Image img;
        if (decode_image_auto(bytes.data(), bytes.size(), img, &e) && img.width > 0) {
            out = std::move(img);
            ++stats_.images_loaded;
            log_ += "[img] " + raw_name + " -> " + c + " " + std::to_string(out.width) + "x" + std::to_string(out.height) + "\n";
            return true;
        }
        log_ += "[img] decode fail " + c + ": " + e + "\n";
    }
    ++stats_.images_failed;
    log_ += "[img] miss " + raw_name + "\n";
    return false;
}

bool OnsEngine::load_bgm(const std::string& raw_name) {
    std::string name = resolve_str(raw_name);
    std::string n = name;
    for (auto& c : n)
        if (c == '\\') c = '/';
    auto has_ext = [](const std::string& s) {
        size_t sl = s.find_last_of('/');
        size_t dot = s.find_last_of('.');
        return dot != std::string::npos && (sl == std::string::npos || dot > sl);
    };
    std::vector<std::string> cands;
    auto add = [&](const std::string& c) {
        if (std::find(cands.begin(), cands.end(), c) == cands.end()) cands.push_back(c);
    };
    if (has_ext(n)) {
        add(n);
        add("bgm/" + n);
    } else {
        add(n + ".ogg");
        add("bgm/" + n + ".ogg");
        add(n);
        add("bgm/" + n);
    }
    for (const auto& c : cands) {
        std::vector<uint8_t> bytes;
        if (!read_asset(c, bytes)) continue;
        OggPcm pcm;
        if (decode_ogg(bytes.data(), bytes.size(), pcm) && pcm.frames() > 0) {
            bgm_.pcm = std::move(pcm);
            bgm_.pos = 0;
            bgm_.playing = true;
            log_ += "[bgm] " + c + " rate=" + std::to_string(bgm_.pcm.sample_rate) + " ch=" + std::to_string(bgm_.pcm.channels) + "\n";
            return true;
        }
        log_ += "[bgm] decode fail " + c + "（骨架只支持 OGG）\n";
    }
    log_ += "[bgm] miss " + raw_name + "\n";
    return false;
}

void OnsEngine::set_pointer(int x, int y) {
    pointer_x_ = std::clamp(x, 0, std::max(0, width_ - 1));
    pointer_y_ = std::clamp(y, 0, std::max(0, height_ - 1));
}

void OnsEngine::input(int action, bool down) {
    if (!running_) return;
    if (down && action == 1) {  // ESC/右键：系统菜单开关（UI 打开时不传给游戏）
        if (ui_mode_ == 0) {
            ui_open(1);
        } else if (ui_mode_ == 1) {
            ui_close();
        } else {
            ui_open(1);
        }
        click_right_ = false;
        return;
    }
    if (down && action == 0 && ui_mode_ != 0) {  // UI 打开时左键=点菜单
        ui_click(pointer_x_, pointer_y_);
        click_left_ = false;
        return;
    }
    if (down && action == 0) click_left_ = true;
    if (down && action == 1) click_right_ = true;
}

void OnsEngine::do_click(int action) {
    if (wait_ == Wait::Select) {
        click_left_ = click_right_ = false;
        if (action != 0) return;  // 右键忽略
        for (const auto& c : choices_) {
            if (pointer_x_ >= c.x && pointer_x_ < c.x + c.w && pointer_y_ >= c.y && pointer_y_ < c.y + c.h) {
                select_active_ = false;
                wait_ = Wait::None;
                if (c.target >= 0) pc_ = (size_t)c.target;
                return;
            }
        }
        return;  // 点在空白处继续等待
    }
    if (wait_ == Wait::Button) {
        int result = (action == 1) ? -1 : -2;
        if (action == 0) {
            bool hit = false;
            for (auto it = buttons_.rbegin(); it != buttons_.rend(); ++it) {
                if (pointer_x_ >= it->x && pointer_x_ < it->x + it->w && pointer_y_ >= it->y && pointer_y_ < it->y + it->h) {
                    result = it->id;
                    hit = true;
                    break;
                }
            }
            if (!hit && textbtn_wait_) result = 0;  // textbtnwait：点文本区/空白 = 0（继续显示文本）
            if (!hit) {
                // exbtn：把精灵的矩形区域当作图片按钮（ONScripter 常用做法）。
                // 精灵本身可能被 exbtn_d 的默认态隐藏（只作区域/悬停图），命中不看 visible。
                for (const auto& e : exbtns_) {
                    auto sit = sprites_.find(e.sprite);
                    if (sit == sprites_.end() || !sit->second.valid) continue;
                    const Texture& t = sit->second;
                    if (pointer_x_ >= t.x && pointer_x_ < t.x + (int)t.img.width &&
                        pointer_y_ >= t.y && pointer_y_ < t.y + (int)t.img.height) {
                        result = e.button;
                        hit = true;
                        if (!e.expr.empty()) apply_exbtn_expr(e.expr);
                        break;
                    }
                }
            }
        }
        if (wait_var_ != kNoWaitVar) vars_[wait_var_] = result;
        textbtn_wait_ = false;
        wait_ = Wait::None;
        click_left_ = click_right_ = false;
        return;
    }
    if (wait_ == Wait::Click) {
        wait_ = Wait::None;
        clear_on_next_text_ = true;
        click_left_ = click_right_ = false;
    }
}

void OnsEngine::tick_wait() {
    if (ui_mode_ != 0) {  // 系统菜单/存档/设置打开期间暂停游戏推进
        return;
    }
    if (wait_ == Wait::Video) {
        if (video_playing_ && video_dec_) {
            video_ms_ += 16;
            while (video_ms_ >= video_frame_ms_) {
                video_ms_ -= video_frame_ms_;
                if (!video_dec_->decode_next()) {
                    video_playing_ = false;
                    wait_ = Wait::None;
                    log_ += "[vm] mpegplay end\n";
                    break;
                }
                grab_video_frame();
            }
        } else {
            wait_ = Wait::None;
        }
        if (wait_ == Wait::Video && (click_left_ || click_right_)) {
            if (video_cancel_) {
                video_playing_ = false;
                wait_ = Wait::None;
                log_ += "[vm] mpegplay skipped by input\n";
            }
            click_left_ = click_right_ = false;
        }
        return;
    }
    if (wait_ == Wait::Time) {
        if (clock_ms_ >= wait_until_ms_) wait_ = Wait::None;
        return;
    }
    if (wait_ == Wait::Click) {
        if (click_left_ || click_right_) {
            do_click(click_left_ ? 0 : 1);
        } else if (auto_click_) {
            if (++auto_click_timer_ >= auto_delay_frames_) {
                auto_click_timer_ = 0;
                do_click(0);
            }
        }
    } else if (wait_ == Wait::Button) {
        if (click_left_ || click_right_) {
            do_click(click_left_ ? 0 : 1);
        } else if (auto_click_ && (!buttons_.empty() || !exbtns_.empty())) {
            if (++auto_click_timer_ >= 12) {
                auto_click_timer_ = 0;
                bool picked = false;
                // 优先 exbtn 精灵按钮：选 button id 最小的可见精灵（通常是"开始游戏"）
                int best_id = 0x7fffffff, best_spr = -1;
                for (const auto& e : exbtns_)
                    if (e.button < best_id) { best_id = e.button; best_spr = e.sprite; }
                if (best_spr >= 0) {
                    auto sit = sprites_.find(best_spr);
                    // exbtn 精灵可能被 exbtn_d 隐藏（仅保留按钮区域），自动点击时仍按其矩形中心命中
                    if (sit != sprites_.end() && sit->second.valid) {
                        pointer_x_ = sit->second.x + (int)sit->second.img.width / 2;
                        pointer_y_ = sit->second.y + (int)sit->second.img.height / 2;
                        picked = true;
                    }
                }
                if (!picked) {
                    const Button* pick = nullptr;
                    for (const auto& b : buttons_)
                        if (!pick || b.id < pick->id) pick = &b;
                    if (pick) {
                        pointer_x_ = pick->x + pick->w / 2;
                        pointer_y_ = pick->y + pick->h / 2;
                    }
                }
                do_click(0);
            }
        }
    } else if (wait_ == Wait::Select) {
        if (click_left_ || click_right_) {
            do_click(click_left_ ? 0 : 1);
        } else if (auto_click_ && !choices_.empty()) {
            if (++auto_click_timer_ >= 12) {
                auto_click_timer_ = 0;
                pointer_x_ = choices_.front().x + choices_.front().w / 2;
                pointer_y_ = choices_.front().y + choices_.front().h / 2;
                do_click(0);
            }
        }
    }
}

void OnsEngine::advance_clock_ms(int ms) { clock_ms_ += (uint64_t)std::max(0, ms); }

void OnsEngine::run_frame_until_block(int budget) {
    while (running_ && !finished_ && wait_ == Wait::None && budget-- > 0) {
        if (pc_ >= lines_.size()) {
            finished_ = true;
            log_ += "[vm] script end\n";
            break;
        }
        size_t i = pc_;
        pc_ = i + 1;
        exec_line(i);
        if (yield_frame_) {  // print 画面刷新点：本帧到此为止，先渲染再继续
            yield_frame_ = false;
            break;
        }
    }
    if (budget <= 0 && wait_ == Wait::None && !finished_) {
        log_ += "[vm] statement budget exhausted at pc=" + std::to_string(pc_) + " (可能的死循环)\n";
        wait_ = Wait::Click;  // 防止卡死整个循环
    }
}

void OnsEngine::exec_line(size_t idx) {
    const Line& l = lines_[idx];
    if (l.kind == Line::Label) return;
    if (l.kind == Line::Text) {
        // textgosub：显示这条文本前先跳到钩子子程序（如 *system_window_1：重画窗口按钮 + textbtnwait），
        // return 后回到本行重新执行（pending 已清）再真正输出文本。
        if (textgosub_pending_ && textgosub_label_ >= 0) {
            textgosub_pending_ = false;
            call_stack_.push_back((int)idx);
            pc_ = (size_t)textgosub_label_;
            return;
        }
        // 汉化/ONScripter 移植版常在 textoff 之后直接输出文本（不显式 texton）：
        // 文本行隐式恢复文字窗口，否则中文对话不会显示。
        if (!text_mode_) {
            text_mode_ = true;
            win_.visible = true;
        }
        if (clear_on_next_text_) {
            page_text_.clear();
            clear_on_next_text_ = false;
        }
        // ONScripter 文本标签：[<type>|<speaker>|<voice>]正文（gettag/pretextgosub 机制，Ikikoi 汉化版等使用）。
        // 我们的骨架不执行 pretextgosub：在此直接剥掉标签，把说话人名作为首行输出（紫色）。
        std::string body = l.text;
        std::string speaker;
        if (!body.empty() && body[0] == '[') {
            size_t rb = body.find(']');
            if (rb != std::string::npos && rb > 1) {
                std::string tag = body.substr(1, rb - 1);
                if (tag.find('|') != std::string::npos && tag.find('[') == std::string::npos) {
                    auto fields = split_char(tag, '|');
                    if (fields.size() >= 2) speaker = trim(fields[1]);
                    body = body.substr(rb + 1);
                }
            }
        }
        if (!page_text_.empty()) page_text_.push_back('\n');
        if (!speaker.empty()) {
            page_text_ += speaker;
            page_text_.push_back('\n');
        }
        page_text_ += body;
        stats_.texts++;
        if (std::getenv("VG_ONS_TEXTLOG"))
            log_ += "[text] " + (speaker.empty() ? std::string() : "[" + speaker + "] ") + body + "\n";
        if (l.text_mode == '@' || l.text_mode == '\\' || l.text_mode == '`') {
            wait_ = Wait::Click;
            auto_click_timer_ = 0;
        }
        if (l.text_mode == '\\') clear_on_next_text_ = true;
        return;
    }
    exec_command(l.cmd, l.args, idx);
}

bool OnsEngine::eval_condition(const std::string& args, size_t& pos, bool& value) {
    // 词法：保留每个 token 在原始串中的偏移，条件求值后剩余子串（args[tok.start..]）即 if 后要执行的命令
    struct Tok {
        std::string s;
        size_t start = 0, end = 0;
    };
    std::vector<Tok> toks;
    {
        size_t i = 0, n = args.size();
        while (i < n) {
            while (i < n && std::isspace((unsigned char)args[i])) ++i;
            if (i >= n) break;
            size_t st = i;
            if (args[i] == '"' || args[i] == '\'' || args[i] == '`') {
                char q = args[i++];
                while (i < n && args[i] != q) ++i;
                if (i < n) ++i;
                toks.push_back({args.substr(st, i - st), st, i});
                continue;
            }
            while (i < n && !std::isspace((unsigned char)args[i])) ++i;
            std::string raw = args.substr(st, i - st);
            bool has_q = raw.find('"') != std::string::npos || raw.find('\'') != std::string::npos ||
                         raw.find('`') != std::string::npos;
            if (!has_q) {
                // 未加空格的比较：%x==1 / %a>=10 / %b!=0 拆成三段（记录偏移）
                size_t op = std::string::npos, oplen = 0;
                for (size_t k = 0; k < raw.size(); ++k) {
                    char c = raw[k];
                    if (c == '=' || c == '>' || c == '<' || c == '!') {
                        if (k == 0 && c == '!') {
                            if (raw.size() > 1 && raw[1] == '=') {
                                op = 0;
                                oplen = 2;
                            }
                            break;  // 单独的 ! 留作逻辑非 token
                        }
                        op = k;
                        oplen = 1;
                        if (k + 1 < raw.size() &&
                            (raw[k + 1] == '=' || (c == '<' && raw[k + 1] == '>')))
                            oplen = 2;
                        break;
                    }
                }
                if (op != std::string::npos) {
                    if (op > 0) toks.push_back({raw.substr(0, op), st, st + op});
                    toks.push_back({raw.substr(op, oplen), st + op, st + op + oplen});
                    if (op + oplen < raw.size())
                        toks.push_back({raw.substr(op + oplen), st + op + oplen, st + raw.size()});
                    continue;
                }
            }
            toks.push_back({raw, st, i});
        }
    }

    size_t i = 0;
    std::function<bool(bool&)> parse_or, parse_and, parse_atom;
    parse_atom = [&](bool& out) -> bool {
        if (i >= toks.size()) return false;
        std::string t = toks[i].s;
        if (t == "lchk" || t == "fchk") {
            ++i;
            if (i >= toks.size()) return false;
            out = (t == "lchk") ? has_label(toks[i].s) : false;
            ++i;
            return true;
        }
        if (t == "!") {
            ++i;
            bool v = false;
            if (!parse_atom(v)) return false;
            out = !v;
            return true;
        }
        std::string left = toks[i++].s;
        if (i < toks.size() && is_cmp_op(toks[i].s)) {
            std::string op = toks[i++].s;
            if (i >= toks.size()) return false;
            std::string right = toks[i++].s;
            bool left_str = !left.empty() && (left[0] == '"' || left[0] == '\'' || left[0] == '`' || left[0] == '$');
            bool right_str = !right.empty() && (right[0] == '"' || right[0] == '\'' || right[0] == '`' || right[0] == '$');
            if (left_str || right_str) {
                std::string a = eval_str_expr(left), b = eval_str_expr(right);
                bool r = false;
                if (op == "==" || op == "=") r = (a == b);
                else if (op == "!=" || op == "<>") r = (a != b);
                else if (op == ">=") r = (a >= b);
                else if (op == "<=") r = (a <= b);
                else if (op == ">") r = (a > b);
                else r = (a < b);
                out = r;
            } else {
                int64_t a = eval_num_expr(left), b = eval_num_expr(right);
                bool r = false;
                if (op == "==" || op == "=") r = (a == b);
                else if (op == "!=" || op == "<>") r = (a != b);
                else if (op == ">=") r = (a >= b);
                else if (op == "<=") r = (a <= b);
                else if (op == ">") r = (a > b);
                else r = (a < b);
                out = r;
            }
            return true;
        }
        out = eval_num_expr(left) != 0;
        return true;
    };
    parse_and = [&](bool& out) -> bool {
        bool a = false;
        if (!parse_atom(a)) return false;
        while (i < toks.size() && toks[i].s == "&&") {
            ++i;
            bool b = false;
            if (!parse_atom(b)) return false;
            a = a && b;
        }
        out = a;
        return true;
    };
    parse_or = [&](bool& out) -> bool {
        bool a = false;
        if (!parse_and(a)) return false;
        while (i < toks.size() && toks[i].s == "||") {
            ++i;
            bool b = false;
            if (!parse_and(b)) return false;
            a = a || b;
        }
        out = a;
        return true;
    };
    bool v = false;
    if (!parse_or(v)) return false;
    value = v;
    pos = i;
    last_if_rest_ = (i < toks.size()) ? trim(args.substr(toks[i].start)) : std::string();
    return true;
}

bool OnsEngine::exec_if(const std::string& args, size_t idx) {
    size_t pos = 0;
    bool v = false;
    last_if_rest_.clear();
    if (!eval_condition(args, pos, v)) return false;
    if (!v) return true;
    std::string rest = trim(last_if_rest_);
    if (rest.empty()) return true;
    // if 条件后可以跟以 ':' 分隔的多条命令（引号内 ':' 不拆）
    size_t seg_start = 0;
    while (seg_start <= rest.size()) {
        size_t j = seg_start;
        char q = 0;
        while (j < rest.size()) {
            char c = rest[j];
            if (q) {
                if (c == q) q = 0;
            } else if (c == '"' || c == '\'' || c == '`') {
                q = c;
            } else if (c == ':') {
                break;
            }
            ++j;
        }
        std::string one = trim(rest.substr(seg_start, j - seg_start));
        if (!one.empty()) {
            size_t sp = 0;
            while (sp < one.size() && !std::isspace((unsigned char)one[sp]) && one[sp] != '"') ++sp;
            std::string cmd = lower(one.substr(0, sp));
            std::string cargs = trim(one.substr(sp));
            size_t pc_before = pc_;
            exec_command(cmd, cargs, idx);
            // 等待/跳转/结束时，后续命令不再执行
            if (wait_ != Wait::None || pc_ != pc_before || finished_) break;
        }
        if (j >= rest.size()) break;
        seg_start = j + 1;
    }
    return true;
}

void OnsEngine::apply_exbtn_expr(const std::string& expr) {
    // exbtn 命令串：C<no> = 隐藏（clear）精灵 no；P<no> = 显示（put）精灵 no
    size_t i = 0;
    while (i < expr.size()) {
        char c = (char)std::toupper((unsigned char)expr[i]);
        size_t j = i + 1;
        while (j < expr.size() && std::isdigit((unsigned char)expr[j])) ++j;
        if (j > i + 1 && (c == 'C' || c == 'P')) {
            int n = std::atoi(expr.substr(i + 1, j - i - 1).c_str());
            auto it = sprites_.find(n);
            if (it != sprites_.end()) {
                bool vis = (c == 'P');
                if (it->second.visible != vis) {
                    it->second.visible = vis;
                    visual_dirty_ = true;
                }
            }
        }
        if (j == i) ++j;
        i = j;
    }
}

bool OnsEngine::exec_command(const std::string& cmd, const std::string& args_in, size_t idx) {
    auto noop = [&]() { return true; };
    const std::string args = strip_inline_comment(args_in);
    if (is_visual_command(cmd)) visual_dirty_ = true;
    // ---- define / 配置类 ----
    if (cmd == "stralias" || cmd == "numalias" || cmd == "defsub" || cmd == "caption" || cmd == "savedir" ||
        cmd == "savenumber" || cmd == "globalon" || cmd == "filelog" || cmd == "labellog" || cmd == "rmenu" ||
        cmd == "rmode" || cmd == "nsa" || cmd == "defaultspeed" || cmd == "effect" ||
        cmd == "erasetextwindow" || cmd == "saveoff" || cmd == "saveon" || cmd == "dwave" || cmd == "dwavestop" ||
        cmd == "dwaveplay" || cmd == "bgmstop_se" || cmd == "bgmstop" || cmd == "waittimer" ||
        cmd == "savename" || cmd == "midi" || cmd == "cdd" || cmd == "textspeeddefault" || cmd == "englishmode" ||
        cmd == "rubyon" || cmd == "rubyoff" || cmd == "italic" || cmd == "date" || cmd == "lookbackon" ||
        cmd == "lookbackoff" || cmd == "usewheel" || cmd == "windowchip" || cmd == "clickvoice" || cmd == "shake" ||
        cmd == "!sd")  // !sd：ONScripter 系统保留命令（存档数据区标记），无视觉/流程影响
        return noop();

    // ---- 文本窗口 ----
    if (cmd == "texton") {
        text_mode_ = true;
        win_.visible = true;
        return true;
    }
    if (cmd == "textoff") {
        text_mode_ = false;
        win_.visible = false;
        page_text_.clear();
        return true;
    }
    if (cmd == "setwindow" || cmd == "setwindow2" || cmd == "setwindow3" || cmd == "setwindow4") {
        parse_window(args);
        return true;
    }
    if (cmd == "textcolor") {
        uint8_t rgb[3];
        if (parse_hex_color(trim(args), rgb)) std::memcpy(win_.color, rgb, 3);
        return true;
    }
    if (cmd == "print") {
        // print <mode>[,<ms>]：刷新画面；第二参数/毫秒数 >0 时等待。
        // NScripter 里 print 是画面刷新点：若此前有视觉变更（bg/lsp/ld/csp/...），
        // 必须让出一帧把新画面渲染出来，否则 logo 动画、菜单按钮等会在同一帧内被压掉而"不显示"。
        if (visual_dirty_) {
            visual_dirty_ = false;
            yield_frame_ = true;
        }
        auto parts = split_csv(args);
        if (parts.size() >= 2) {
            int64_t t = eval_num_expr(parts[1]);
            if (t > 0) {
                wait_until_ms_ = clock_ms_ + (uint64_t)t;
                wait_ = Wait::Time;
            }
        }
        return true;
    }
    if (cmd == "delay") {
        int64_t t = eval_num_expr(args);
        if (t > 0) {
            wait_until_ms_ = clock_ms_ + (uint64_t)t;
            wait_ = Wait::Time;
        }
        return true;
    }
    if (cmd == "resettimer") {
        timer_start_ms_ = clock_ms_;
        return true;
    }
    if (cmd == "gettimer") {
        auto parts = split_csv(args);
        if (!parts.empty()) set_var(trim(parts[0]), (int64_t)(clock_ms_ - timer_start_ms_));
        return true;
    }
    if (cmd == "repaint" || cmd == "autoclick" || cmd == "cursor" ||
        cmd == "ll" || cmd == "linepage" || cmd == "clickstr" || cmd == "selectcolor" || cmd == "shadedistance")
        return noop();
    if (cmd == "br") {
        page_text_.push_back('\n');
        return true;
    }
    if (cmd == "textclear") {
        page_text_.clear();
        return true;
    }
    if (cmd == "click" || cmd == "lrclick" || cmd == "wait" || cmd == "waitclick") {
        if (cmd == "wait") {
            int ms = (int)eval_num_expr(args);
            wait_until_ms_ = clock_ms_ + (uint64_t)std::max(0, ms);
            wait_ = Wait::Time;
        } else {
            wait_ = Wait::Click;
            auto_click_timer_ = 0;
        }
        return true;
    }
    // ---- 流程控制 ----
    if (cmd == "goto" || cmd == "jump") {
        int t = find_label(args);
        if (t >= 0) pc_ = (size_t)t;
        else log_ += "[vm] goto 未知标签: " + args + "\n";
        return true;
    }
    if (cmd == "gosub") {
        // gosub *label[, arg1, arg2...]：逗号后为子程序参数（getparam 依次取）
        std::string call = args;
        std::vector<std::string> call_args;
        size_t comma = call.find(',');
        if (comma != std::string::npos) {
            call_args = split_csv(call.substr(comma + 1));
            call = trim(call.substr(0, comma));
        }
        int t = find_label(call);
        if (t >= 0) {
            call_stack_.push_back(idx + 1);
            param_stack_.push_back(ParamFrame{std::move(call_args), 0});
            pc_ = (size_t)t;
        } else {
            log_ += "[vm] gosub 未知标签: " + args + "\n";
        }
        return true;
    }
    if (cmd == "return") {
        if (!call_stack_.empty()) {
            pc_ = call_stack_.back();
            call_stack_.pop_back();
            if (!param_stack_.empty()) param_stack_.pop_back();
        } else {
            finished_ = true;
            log_ += "[vm] return with empty stack → end\n";
        }
        return true;
    }
    if (cmd == "getparam") {
        // getparam $str|%num[, ...]：从当前 defsub/gosub 调用参数依次取值
        auto parts = split_csv(args);
        ParamFrame* pf = param_stack_.empty() ? nullptr : &param_stack_.back();
        for (const auto& dst : parts) {
            std::string d = trim(dst);
            std::string val;
            if (pf && pf->pos < pf->args.size()) val = pf->args[pf->pos++];
            if (!d.empty() && d[0] == '$') {
                set_str_var(d.substr(1), strip_quotes(val));
            } else if (!d.empty() && (d[0] == '%' || isdigit((unsigned char)d[0]))) {
                set_var(d, eval_num_expr(val));
            }
        }
        return true;
    }
    if (cmd == "skip") {
        int n = std::atoi(args.c_str());
        int64_t np = (int64_t)idx + 1 + n;
        if (np < 0) np = 0;
        if ((size_t)np > lines_.size()) np = (int64_t)lines_.size();
        pc_ = (size_t)np;
        return true;
    }
    if (cmd == "game") {
        // NScripter：game 结束定义区并跳转到 *start（运行时再次遇到也同语义）
        int t = find_label("start");
        if (t >= 0) pc_ = (size_t)t;
        return true;
    }
    if (cmd == "end") {
        finished_ = true;
        return true;
    }
    if (cmd == "reset") {
        reset_state();
        int t = find_label("start");
        if (t >= 0) pc_ = (size_t)t;
        return true;
    }
    if (cmd == "if") return exec_if(args, idx);
    // ---- 变量 ----
    if (cmd == "mov" || cmd == "add" || cmd == "sub" || cmd == "mul" || cmd == "div" || cmd == "mod") {
        auto parts = split_csv(args);
        if (parts.size() >= 2) {
            std::string tgt = trim(parts[0]);
            if (!tgt.empty() && tgt[0] == '$') {
                std::string name = tgt.substr(1);
                std::string rhs = eval_str_expr(parts[1]);
                if (cmd == "add") rhs = get_str_var(name, false) + rhs;
                set_str_var(name, rhs);
            } else {
                int64_t cur = resolve_num(tgt);
                int64_t v = eval_num_expr(parts[1]);
                if (cmd == "mov") cur = v;
                else if (cmd == "add") cur += v;
                else if (cmd == "sub") cur -= v;
                else if (cmd == "mul") cur *= v;
                else if (cmd == "div") cur = v ? cur / v : 0;
                else if (cmd == "mod") cur = v ? cur % v : 0;
                set_var(tgt, cur);
            }
        }
        return true;
    }
    if (cmd == "inc" || cmd == "dec") {
        int64_t cur = resolve_num(args) + (cmd == "inc" ? 1 : -1);
        set_var(args, cur);
        return true;
    }
    if (cmd == "itoa" || cmd == "tostr") {
        // itoa $str,%num[,width]：整数转字符串（width>0 时补零）
        auto parts = split_csv(args);
        if (parts.size() >= 2) {
            std::string tgt = trim(parts[0]);
            int64_t v = eval_num_expr(parts[1]);
            int width = parts.size() >= 3 ? (int)eval_num_expr(parts[2]) : 0;
            char buf[64];
            if (width > 0 && width < 32)
                std::snprintf(buf, sizeof(buf), "%0*lld", width, (long long)v);
            else
                std::snprintf(buf, sizeof(buf), "%lld", (long long)v);
            if (!tgt.empty() && tgt[0] == '$') set_str_var(tgt.substr(1), buf);
        }
        return true;
    }
    if (cmd == "atoi") {
        // atoi %num,$str[,base]
        auto parts = split_csv(args);
        if (parts.size() >= 2) {
            std::string sv = eval_str_expr(parts[1]);
            int base = parts.size() >= 3 ? (int)eval_num_expr(parts[2]) : 10;
            set_var(trim(parts[0]), (int64_t)std::strtoll(sv.c_str(), nullptr, base ? base : 10));
        }
        return true;
    }
    if (cmd == "for") {
        // for %var = A to B
        size_t eq = args.find('=');
        if (eq != std::string::npos) {
            std::string name = trim(args.substr(0, eq));
            std::string rest2 = args.substr(eq + 1);
            std::string lr = lower(rest2);
            size_t to = lr.find(" to ");
            if (to != std::string::npos && !name.empty() && name[0] == '%') {
                int64_t a = eval_num_expr(rest2.substr(0, to));
                int64_t b = eval_num_expr(rest2.substr(to + 4));
                set_var(name, a);
                for_stack_.push_back(ForFrame{var_index(name.substr(1), true), b, pc_});
            }
        }
        return true;
    }
    if (cmd == "next") {
        if (!for_stack_.empty()) {
            ForFrame& f = for_stack_.back();
            auto it = vars_.find(f.var);
            int64_t cur = (it == vars_.end() ? 0 : it->second) + 1;
            if (cur <= f.end) {
                vars_[f.var] = cur;
                pc_ = f.body_pc;
            } else {
                for_stack_.pop_back();
            }
        }
        return true;
    }
    if (cmd == "break") {
        // 跳出最内层 for：扫描到配对的 next 之后
        if (!for_stack_.empty()) {
            int depth = 0;
            size_t j = pc_;
            while (j < lines_.size()) {
                if (lines_[j].kind == Line::Cmd) {
                    if (lines_[j].cmd == "for") ++depth;
                    else if (lines_[j].cmd == "next") {
                        if (depth == 0) {
                            ++j;
                            break;
                        }
                        --depth;
                    }
                }
                ++j;
            }
            for_stack_.pop_back();
            pc_ = std::min(j, lines_.size());
        }
        return true;
    }
    if (cmd == "rnd" || cmd == "rand") return noop();
    // ---- 画面 ----
    if (cmd == "bg") {
        auto parts = split_csv(args);
        std::string name = parts.empty() ? std::string() : resolve_str(parts[0]);
        std::string lname = lower(name);
        buttons_.clear();
        btndef_valid_ = false;
        if (lname == "black") {
            bg_ = Image{};
            bg_valid_ = false;
            bg_name_ = "black";
            return true;
        }
        if (lname == "white" || lname == "red" || lname == "blue" || lname == "green") {
            bg_ = Image{};
            bg_.width = width_;
            bg_.height = height_;
            bg_.has_alpha = false;
            bg_.bgra.assign((size_t)width_ * (size_t)height_ * 4, 0);
            uint8_t r = 0, g = 0, b = 0;
            if (lname == "white") r = g = b = 255;
            else if (lname == "red") r = 255;
            else if (lname == "blue") b = 255;
            else if (lname == "green") g = 255;
            for (size_t i = 0; i + 3 < bg_.bgra.size(); i += 4) {
                bg_.bgra[i] = b;
                bg_.bgra[i + 1] = g;
                bg_.bgra[i + 2] = r;
                bg_.bgra[i + 3] = 255;
            }
            bg_valid_ = true;
            bg_name_ = lname;
            return true;
        }
        if (name.size() >= 7 && name[0] == '#') {
            // bg #RRGGBB：纯色背景（NScripter/ONScripter 支持；汉化脚本常用 bg #000000）
            unsigned int r = 0, g = 0, b = 0;
            if (std::sscanf(name.c_str() + 1, "%2x%2x%2x", &r, &g, &b) == 3) {
                bg_ = Image{};
                bg_.width = width_;
                bg_.height = height_;
                bg_.has_alpha = false;
                bg_.bgra.assign((size_t)width_ * (size_t)height_ * 4, 0);
                for (size_t i = 0; i + 3 < bg_.bgra.size(); i += 4) {
                    bg_.bgra[i] = (uint8_t)b;
                    bg_.bgra[i + 1] = (uint8_t)g;
                    bg_.bgra[i + 2] = (uint8_t)r;
                    bg_.bgra[i + 3] = 255;
                }
                bg_valid_ = true;
                bg_name_ = name;
                return true;
            }
        }
        Image img;
        if (load_image(name, img, true)) {
            bg_ = std::move(img);
            bg_valid_ = true;
            bg_name_ = name;
        }
        return true;
    }
    if (cmd == "ld" || cmd == "ldl" || cmd == "ldh") {
        auto parts = split_csv(args);
        if (parts.size() >= 2) {
            int c = std::atoi(parts[0].c_str());
            if (c >= 0 && c < 3) {
                Image img;
                if (load_image(parts[1], img, false)) {
                    standing_[c].img = std::move(img);
                    standing_[c].valid = true;
                    standing_[c].x = 0;
                    standing_[c].y = 0;
                    standing_[c].visible = (cmd != "ldh");
                }
            }
        }
        return true;
    }
    if (cmd == "cl") {
        for (auto& t : standing_) t = Texture{};
        return true;
    }
    if (cmd == "lsp" || cmd == "lsph") {
        auto parts = split_csv(args);
        // ONScripter 移植版允许省略精灵编号：lsp ":c;image/xxx.png",x,y（3 参数且首 token 不是数值表达式）
        if (parts.size() == 3 && !ons_looks_numeric(parts[0])) {
            parts.insert(parts.begin(), std::to_string(auto_sprite_id_--));
        }
        if (parts.size() >= 2) {
            int no = (int)eval_num_expr(parts[0]);
            Image img;
            if (load_image(parts[1], img, false)) {
                Texture t;
                t.img = std::move(img);
                t.valid = true;
                t.x = parts.size() >= 3 ? (int)eval_num_expr(parts[2]) : 0;
                t.y = parts.size() >= 4 ? (int)eval_num_expr(parts[3]) : 0;
                t.visible = (cmd == "lsp");
                if (parts.size() >= 5) {
                    int a = (int)eval_num_expr(parts[4]);
                    if (a >= 0 && a <= 255) t.alpha = (uint8_t)a;
                }
                auto old = sprites_.find(no);
                t.order = (old != sprites_.end() && old->second.order > 0) ? old->second.order : ++sprite_order_;
                log_ += "[spr] " + std::to_string(no) + " " + parts[1] + " @" + std::to_string(t.x) + "," +
                        std::to_string(t.y) + " " + std::to_string(t.img.width) + "x" +
                        std::to_string(t.img.height) + (t.visible ? " vis" : " hid") + " order=" +
                        std::to_string(t.order) + "\n";
                sprites_[no] = std::move(t);
            }
        }
        return true;
    }
    if (cmd == "lsp2") {
        // lsp2 <no>,<file>,<center x>,<center y>,<scale x>,<scale y>,<mode>[,<alpha>]
        // 以 (center x, center y) 为图片中心，按 scale 百分比缩放（ONScripter 移植版常用：背景/立绘/表情）
        auto parts = split_csv(args);
        if (parts.size() >= 6) {
            int no = (int)eval_num_expr(parts[0]);
            int cx = (int)eval_num_expr(parts[2]);
            int cy = (int)eval_num_expr(parts[3]);
            int sx = (int)eval_num_expr(parts[4]);
            int sy = (int)eval_num_expr(parts[5]);
            int alpha = parts.size() >= 8 ? (int)eval_num_expr(parts[7]) : 255;
            if (sx <= 0) sx = 100;
            if (sy <= 0) sy = 100;
            Image img;
            if (load_image(parts[1], img, false)) {
                img = ons_scale_image(img, sx, sy);
                Texture t;
                t.img = std::move(img);
                t.valid = true;
                t.x = cx - t.img.width / 2;
                t.y = cy - t.img.height / 2;
                t.visible = true;
                t.alpha = (uint8_t)std::clamp(alpha, 0, 255);
                t.scale_x = sx;
                t.scale_y = sy;
                auto old = sprites_.find(no);
                t.order = (old != sprites_.end() && old->second.order > 0) ? old->second.order : ++sprite_order_;
                log_ += "[spr2] " + std::to_string(no) + " " + parts[1] + " center=" + std::to_string(cx) + "," +
                        std::to_string(cy) + " @" + std::to_string(t.x) + "," + std::to_string(t.y) + " " +
                        std::to_string(t.img.width) + "x" + std::to_string(t.img.height) + " scale=" +
                        std::to_string(sx) + "x" + std::to_string(sy) + " alpha=" + std::to_string((int)t.alpha) +
                        " vis order=" + std::to_string(t.order) + "\n";
                sprites_[no] = std::move(t);
            }
        }
        return true;
    }
    if (cmd == "amsp2") {
        // amsp2 <no>,<center x>,<center y>,<scale x>,<scale y>,<mode>[,<alpha>]：与 lsp2 同参数，但修改已有精灵
        auto parts = split_csv(args);
        if (parts.size() >= 3) {
            int no = (int)eval_num_expr(parts[0]);
            auto it = sprites_.find(no);
            if (it != sprites_.end() && it->second.valid) {
                Texture& t = it->second;
                if (parts.size() >= 5) {
                    int sx = (int)eval_num_expr(parts[3]);
                    int sy = (int)eval_num_expr(parts[4]);
                    if (sx > 0 && sy > 0 && (sx != t.scale_x || sy != t.scale_y)) {
                        int old_sx = t.scale_x > 0 ? t.scale_x : 100;
                        int old_sy = t.scale_y > 0 ? t.scale_y : 100;
                        t.img = ons_scale_image(t.img, std::max(1, sx * 100 / old_sx), std::max(1, sy * 100 / old_sy));
                        t.scale_x = sx;
                        t.scale_y = sy;
                    }
                }
                int cx = (int)eval_num_expr(parts[1]);
                int cy = (int)eval_num_expr(parts[2]);
                t.x = cx - t.img.width / 2;
                t.y = cy - t.img.height / 2;
                if (parts.size() >= 7) {
                    int a = (int)eval_num_expr(parts[6]);
                    if (a >= 0 && a <= 255) t.alpha = (uint8_t)a;
                }
            }
        }
        return true;
    }
    if (cmd == "getspsize") {
        // getspsize <sprite no>,<%w>,<%h>：取精灵（含 lsph 隐藏加载的）图片尺寸
        auto parts = split_csv(args);
        if (parts.size() >= 3) {
            int no = (int)eval_num_expr(parts[0]);
            int w = 0, h = 0;
            auto it = sprites_.find(no);
            if (it != sprites_.end() && it->second.valid) {
                w = it->second.img.width;
                h = it->second.img.height;
            }
            set_var(parts[1], w);
            set_var(parts[2], h);
        }
        return true;
    }
    if (cmd == "csp" || cmd == "csp2") {
        int no = (int)eval_num_expr(args);
        if (std::getenv("VG_ONS_DBG_CSP"))
            log_ += "[csp] " + std::to_string(no) + " sprites_before=" + std::to_string(sprites_.size()) + "\n";
        if (no < 0) sprites_.clear();
        else sprites_.erase(no);
        return true;
    }
    if (cmd == "vsp") {
        auto parts = split_csv(args);
        if (parts.size() >= 1) {
            int no = (int)eval_num_expr(parts[0]);
            auto it = sprites_.find(no);
            if (it != sprites_.end()) it->second.visible = (parts.size() < 2 || eval_num_expr(parts[1]) != 0);
        }
        return true;
    }
    if (cmd == "msp" || cmd == "amsp") {
        auto parts = split_csv(args);
        if (parts.size() >= 3) {
            auto it = sprites_.find(std::atoi(parts[0].c_str()));
            if (it != sprites_.end()) {
                if (cmd == "msp") {
                    it->second.x += std::atoi(parts[1].c_str());
                    it->second.y += std::atoi(parts[2].c_str());
                } else {
                    it->second.x = std::atoi(parts[1].c_str());
                    it->second.y = std::atoi(parts[2].c_str());
                }
                int dbg_id = std::atoi(parts[0].c_str());
                if (dbg_msp_log_ < 400 && (dbg_id == 102 || dbg_id == 109 || dbg_id == 117 || dbg_id == 118 ||
                                          dbg_id == 140)) {  // 临时调试：正文窗口精灵
                    ++dbg_msp_log_;
                    log_ += "[msp] " + cmd + " " + parts[0] + " -> " + std::to_string(it->second.x) + "," +
                            std::to_string(it->second.y) + "\n";
                }
            }
        }
        return true;
    }
    if (cmd == "allsphide" || cmd == "allspresume") {
        for (auto& kv : sprites_) kv.second.visible = (cmd == "allspresume");
        return true;
    }
    if (cmd == "tal") {
        // 立绘透明度（骨架暂不实现透明度混合，只记录为未实现一次）
        if (!unsupported_seen_.count(cmd)) {
            unsupported_seen_[cmd] = 1;
            stats_.unsupported++;
            log_ += "[vm] 未实现命令: " + cmd + "\n";
        }
        return true;
    }
    // ---- 图片按钮 ----
    if (cmd == "select") {
        // select `text1`,*label1,`text2`,*label2 ...：在窗口内显示选项，点击后跳到对应标签
        auto parts = split_csv(args);
        choices_.clear();
        for (size_t i = 0; i + 1 < parts.size(); i += 2) {
            Choice c;
            c.text = strip_quotes(trim(parts[i]));
            std::string lab = trim(parts[i + 1]);
            int t = find_label(lab);
            if (t < 0) {
                log_ += "[vm] select 未知标签: " + lab + "\n";
                continue;
            }
            c.target = t;
            choices_.push_back(std::move(c));
        }
        if (choices_.empty()) return true;
        layout_choices();
        select_active_ = true;
        page_text_.clear();
        click_left_ = click_right_ = false;
        wait_ = Wait::Select;
        auto_click_timer_ = 0;
        return true;
    }
    if (cmd == "btndef") {
        buttons_.clear();
        exbtns_.clear();
        std::string name = resolve_str(args);
        if (name.empty() || lower(name) == "clear") {
            // btndef clear：清除按钮定义（ONScripter 特殊关键字，不是图片）
            btndef_valid_ = false;
            return true;
        }
        Image img;
        if (load_image(name, img, false)) {
            btndef_img_ = std::move(img);
            btndef_valid_ = true;
        } else {
            btndef_valid_ = false;
        }
        return true;
    }
    if (cmd == "btn") {
        auto parts = split_csv(args);
        if (parts.size() >= 7) {
            Button b;
            b.id = (int)eval_num_expr(parts[0]);
            b.x = (int)eval_num_expr(parts[1]);
            b.y = (int)eval_num_expr(parts[2]);
            b.w = (int)eval_num_expr(parts[3]);
            b.h = (int)eval_num_expr(parts[4]);
            b.sx = (int)eval_num_expr(parts[5]);
            b.sy = (int)eval_num_expr(parts[6]);
            buttons_.push_back(b);
        }
        return true;
    }
    if (cmd == "exbtn") {
        // exbtn <sprite>, <button id>, "<扩展命令串>"：精灵区域作为图片按钮
        // 命令串由 C<no>（隐藏精灵）/ P<no>（显示精灵）组成，按下/悬停时切换按钮图片
        auto parts = split_csv(args);
        if (parts.size() >= 2) {
            int spr = (int)eval_num_expr(parts[0]);
            int bid = (int)eval_num_expr(parts[1]);
            std::string expr = parts.size() >= 3 ? strip_quotes(trim(parts[2])) : std::string();
            bool found = false;
            for (auto& e : exbtns_)
                if (e.sprite == spr) {
                    e.button = bid;
                    e.expr = expr;
                    found = true;
                }
            if (!found) exbtns_.push_back(ExBtn{spr, bid, expr});
        }
        return true;
    }
    if (cmd == "exbtn_d") {
        // exbtn_d "<命令串>"：按钮默认态（隐藏/显示一组按钮精灵）。ONScripter 移植版在 btnwait 前调用
        apply_exbtn_expr(strip_quotes(trim(args)));
        return true;
    }
    if (cmd == "textgosub") {
        int t = find_label(trim(args));
        if (t >= 0) {
            textgosub_label_ = t;
            textgosub_pending_ = true;
        } else {
            log_ += "[vm] textgosub 未知标签: " + trim(args) + "\n";
        }
        return true;
    }
    if (cmd == "spbtn") {
        // spbtn <sprite>,<button id>：精灵矩形作为按钮（与 exbtn 同机制）
        auto parts = split_csv(args);
        if (parts.size() >= 2) {
            int spr = (int)eval_num_expr(parts[0]);
            int bid = (int)eval_num_expr(parts[1]);
            bool found = false;
            for (auto& e : exbtns_)
                if (e.sprite == spr) {
                    e.button = bid;
                    found = true;
                }
            if (!found) exbtns_.push_back(ExBtn{spr, bid, std::string()});
        }
        return true;
    }
    if (cmd == "textbtnwait") {
        // textbtnwait <%var>：等待窗口按钮点击；点文本区/空白返回 0（脚本据此继续显示文本）
        std::string v = trim(args);
        wait_var_ = kNoWaitVar;
        if (!v.empty() && v[0] == '%') wait_var_ = var_index(v.substr(1), true);
        textbtn_wait_ = true;
        if (auto_click_) {  // 自动模式：视为点了文本区，不阻塞
            if (wait_var_ != kNoWaitVar) vars_[wait_var_] = 0;
            textbtn_wait_ = false;
            return true;
        }
        wait_ = Wait::Button;
        auto_click_timer_ = 0;
        return true;
    }
    if (cmd == "texec") return noop();
    if (cmd == "btnwait" || cmd == "btnwait2") {
        std::string v = trim(args);
        size_t comma = v.find(',');
        if (comma != std::string::npos) v = trim(v.substr(0, comma));
        wait_var_ = kNoWaitVar;
        if (!v.empty() && v[0] == '%') wait_var_ = var_index(v.substr(1), true);
        wait_ = Wait::Button;
        auto_click_timer_ = 0;
        return true;
    }
    // ---- 音频 ----
    if (cmd == "bgm" || cmd == "bgmfade" || cmd == "mp3") {
        if (cmd == "mp3") {
            if (!unsupported_seen_.count(cmd)) {
                unsupported_seen_[cmd] = 1;
                stats_.unsupported++;
                log_ += "[vm] 未实现命令: mp3（骨架只支持 OGG）\n";
            }
            return true;
        }
        auto parts = split_csv(args);
        if (!parts.empty()) load_bgm(parts[0]);
        return true;
    }
    if (cmd == "stop") {
        bgm_.playing = false;
        return true;
    }
    if (cmd == "se" || cmd == "play" || cmd == "mp3loop" || cmd == "bgmstop" || cmd == "waittimer") return noop();
    // ---- 视频 / 音乐播放记录 ----
    if (cmd == "mpegplay") {
        // mpegplay "mov/xxx.mp4"[,click_flag]：ONScripter 用 SMPEG 播放 MPEG/MP4。
        // 这里用内置 MP4/H.264 解码器（edge264）真实播放：播放期间阻塞脚本推进，点击可跳过。
        auto parts = split_csv(args);
        if (!parts.empty()) {
            std::string name = strip_quotes(trim(parts[0]));
            std::replace(name.begin(), name.end(), '\\', '/');
            bool cancel = parts.size() < 2 || std::atoi(strip_quotes(trim(parts[1])).c_str()) != 0;
            std::vector<uint8_t> raw;
            bool found = read_asset(name, raw);
            ++stats_.videos;
            video_dec_.reset();
            video_img_ = Image{};
            video_playing_ = false;
            bool started = false;
            if (found) {
                std::unique_ptr<Mp4VideoFile> dec(new Mp4VideoFile());
                std::string verr;
                if (dec->open(raw, &verr) && dec->decode_next()) {
                    video_dec_ = std::move(dec);
                    double fps = video_dec_->fps();
                    video_frame_ms_ = std::max(1, (int)(1000.0 / (fps > 1.0 ? fps : 30.0) + 0.5));
                    video_ms_ = 0;
                    video_cancel_ = cancel;
                    grab_video_frame();
                    started = true;
                    if (video_seen_.insert(name).second)
                        log_ += "[vm] mpegplay " + name + " (MP4/H.264 " +
                                std::to_string(video_dec_->width()) + "x" +
                                std::to_string(video_dec_->height()) + " @" +
                                std::to_string((int)(fps + 0.5)) + "fps, " +
                                std::to_string(video_dec_->sample_count()) + " samples)\n";
                } else if (video_seen_.insert(name).second) {
                    log_ += "[vm] mpegplay " + name + " (decode failed: " + verr + ", skipped)\n";
                }
            } else if (video_seen_.insert(name).second) {
                log_ += "[vm] mpegplay " + name + " (resource missing, skipped)\n";
            }
            if (started) {
                if (auto_click_) {
                    log_ += "[vm] mpegplay auto-skipped\n";
                } else {
                    video_playing_ = true;
                    wait_ = Wait::Video;
                }
            }
        }
        return true;
    }
    if (cmd == "musicplayed") {
        // musicplayed <n>：记录该编号 BGM 已播放过（音乐鉴赏/回想用），骨架只登记
        int n = std::atoi(trim(args).c_str());
        if (music_played_.insert(n).second) ++stats_.musics_played;
        return true;
    }

    // ---- defsub 子程序 ----
    if (std::find(defsubs_.begin(), defsubs_.end(), cmd) != defsubs_.end()) {
        int t = find_label(cmd);
        if (t >= 0) {
            call_stack_.push_back(idx + 1);
            param_stack_.push_back(ParamFrame{split_csv(args), 0});
            pc_ = (size_t)t;
        }
        return true;
    }

    // ---- 未实现命令（去重计数） ----
    if (!unsupported_seen_.count(cmd)) {
        unsupported_seen_[cmd] = 1;
        stats_.unsupported++;
        log_ += "[vm] 未实现命令: " + cmd + " (line " + std::to_string(lines_[idx].line_no) + ")\n";
    }
    return true;
}

void OnsEngine::layout_choices() {
    // select 选项：在窗口矩形（或全屏）内垂直居中排列
    int bx = 0, by = 0, bw = width_, bh = height_;
    if (win_.has_box && win_.box_w > 0 && win_.box_h > 0) {
        bx = win_.box_x;
        by = win_.box_y;
        bw = win_.box_w;
        bh = win_.box_h;
    }
    int font = std::max(12, win_.font_y);
    int line_h = font + std::max(10, std::max(win_.spacing_y, 8));
    int n = (int)choices_.size();
    int start_y = by + std::max(8, (bh - n * line_h) / 2);
    int text_w = 0;
    for (const auto& c : choices_) text_w = std::max(text_w, soft_text_width(c.text, font));
    int box_w = std::min(std::max(80, bw - 32), text_w + 96);
    int x0 = bx + (bw - box_w) / 2;
    for (int i = 0; i < n; ++i) {
        Choice& c = choices_[(size_t)i];
        c.x = x0;
        c.y = start_y + i * line_h;
        c.w = std::max(40, box_w);
        c.h = line_h;
    }
}

void OnsEngine::grab_video_frame() {
    if (!video_dec_) return;
    const uint8_t* b = video_dec_->frame_bgra();
    int w = video_dec_->width(), h = video_dec_->height();
    if (!b || w <= 0 || h <= 0) return;
    video_img_.width = w;
    video_img_.height = h;
    video_img_.has_alpha = false;
    video_img_.bgra.assign(b, b + (size_t)w * (size_t)h * 4);
}

void OnsEngine::render(Frame& frame) {
    if (surface_.width != width_ || surface_.height != height_) surface_.reset(width_, height_);
    surface_.clear(0, 0, 0, 255);
    if (video_playing_ && video_img_.width > 0 && video_img_.height > 0 &&
        video_img_.bgra.size() >= (size_t)video_img_.width * video_img_.height * 4) {
        surface_.blit_bgra_scaled(video_img_, 0, 0, width_, height_);
        surface_.to_frame(frame);
        return;
    }
    if (bg_valid_) surface_.blit_bgra(bg_, 0, 0);
    for (const auto& t : standing_) {
        if (t.valid && t.visible) surface_.blit_bgra(t.img, t.x, t.y);
    }
    // 精灵按加载顺序绘制（后 lsp 的在上层）。按编号绘制会让先加载的大背景（如 lsp 130）
    // 盖住后加载的菜单按钮（lsp 101..104）——这正是标题菜单按钮"不显示"的原因。
    {
        std::vector<const Texture*> ordered;
        ordered.reserve(sprites_.size());
        for (const auto& kv : sprites_) ordered.push_back(&kv.second);
        std::stable_sort(ordered.begin(), ordered.end(),
                         [](const Texture* a, const Texture* b) { return a->order < b->order; });
        for (const Texture* t : ordered)
            if (t->valid && t->visible) surface_.blit_bgra(t->img, t->x, t->y, t->alpha);
    }
    // 图片按钮（btndef + btn 裁剪贴到按钮位置）
    if (btndef_valid_ && !buttons_.empty()) {
        for (const auto& b : buttons_) surface_.blit_bgra_rect(btndef_img_, b.sx, b.sy, b.w, b.h, b.x, b.y);
    }
    // 文本框背景：汉化移植版用精灵画窗口底图（如 image/window/win1.png），
    // 真实 UI 没有深色矩形窗框，这里不再自绘（避免与真实 UI 不符）。
    // 文本：逐行绘制 + 深色描边；第一行若是"说话人名"（短、无标点）用紫色。
    if (text_mode_ && !page_text_.empty() && glyph_) {
        std::vector<std::string> lines;
        size_t pos = 0;
        while (pos <= page_text_.size()) {
            size_t nl = page_text_.find('\n', pos);
            lines.push_back(page_text_.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
        int maxw = std::max(8, win_.width);
        int y = win_.y;
        for (size_t i = 0; i < lines.size(); ++i) {
            const std::string& line = lines[i];
            if (line.empty()) { y += win_.font_y + (win_.spacing_y > 0 ? win_.spacing_y : 2); continue; }
            SoftTextStyle st;
            st.size = win_.font_y;
            st.r = win_.color[0];
            st.g = win_.color[1];
            st.b = win_.color[2];
            st.a = 255;
            st.spacing = win_.spacing_x;
            st.line_height = win_.font_y + (win_.spacing_y > 0 ? win_.spacing_y : 2);
            st.shadow = win_.shadow;
            if (i == 0 && is_speaker_line(line)) {  // 说话人名：紫色
                st.r = 0x9B; st.g = 0x7B; st.b = 0xFF;
            }
            SoftTextStyle os = st;  // 描边
            os.r = os.g = os.b = 20;
            os.shadow = false;
            // 按词预折行（ASCII 单词整体换行、CJK 逐字可折、标点避头尾）；
            // 视觉行以 max_width=0 绘制，soft_draw_text 不再二次折行。行高沿用 st.line_height。
            std::vector<std::string> vis = ons_wrap_lines(line, win_.font_y, win_.spacing_x, maxw);
            for (const std::string& vline : vis) {
                if (!vline.empty()) {
                    for (int oy = -2; oy <= 2; ++oy)
                        for (int ox = -2; ox <= 2; ++ox)
                            if (ox || oy) soft_draw_text(surface_, glyph_, vline, win_.x + ox, y + oy, 0, os, 1);
                    soft_draw_text(surface_, glyph_, vline, win_.x, y, 0, st, 1);
                }
                y += st.line_height;
            }
        }
    }
    {  // 临时调试：窗口按钮精灵状态
        static int dbg_r = 0;
        if (dbg_r < 6) {
            auto it = sprites_.find(102);
            auto it2 = sprites_.find(117);
            if (it2 != sprites_.end()) {  // 只在正文窗口阶段（117 存在）记录
                ++dbg_r;
                auto dump = [&](int id, const std::map<int, Texture>::iterator& i) {
                    log_ += " id" + std::to_string(id);
                    if (i == sprites_.end()) { log_ += "=none"; return; }
                    log_ += "=" + std::to_string(i->second.x) + "," + std::to_string(i->second.y) +
                            " vis=" + std::to_string((int)i->second.visible) + " valid=" +
                            std::to_string((int)i->second.valid) + " img=" +
                            std::to_string(i->second.img.width) + "x" + std::to_string(i->second.img.height) +
                            " bgra=" + std::to_string(i->second.img.bgra.size());
                };
                log_ += "[render-spr] sprites=" + std::to_string(sprites_.size());
                dump(102, it);
                dump(117, it2);
                log_ += "\n";
            }
        }
    }
    // select 选项
    if (select_active_ && !choices_.empty() && glyph_) {
        int font = std::max(12, win_.font_y);
        int x0 = choices_.front().x, y0 = choices_.front().y;
        int bw = choices_.front().w;
        int bh = choices_.back().y + choices_.back().h - y0;
        surface_.fill_rect(x0, y0, bw, bh, 0, 0, 0, 160);
        SoftTextStyle st;
        st.size = font;
        st.r = 255;
        st.g = 255;
        st.b = 255;
        st.a = 255;
        st.line_height = font + 4;
        st.shadow = true;
        for (const auto& c : choices_) {
            int tw = soft_text_width(c.text, font);
            int tx = c.x + std::max(0, (c.w - tw) / 2);
            int ty = c.y + (c.h - font) / 2;
            soft_draw_text(surface_, glyph_, c.text, tx, ty, c.w, st, 1);
        }
    }
    if (ui_mode_ != 0) render_ui();
    surface_.to_frame(frame);
}

void OnsEngine::set_save_dir(const std::string& dir) {
    save_dir_ = dir;
    store_.set_dir(dir);
}

void OnsEngine::ui_open(int mode) {
    ui_mode_ = mode;
    log_ += "[ui] open mode=" + std::to_string(mode) + "\n";
}

void OnsEngine::ui_close() {
    ui_mode_ = 0;
    log_ += "[ui] close\n";
}

void OnsEngine::ui_persist() {
    if (save_dir_.empty()) return;
    std::string err;
    if (!store_.settings_save("ons", settings_, &err)) log_ += "[ui] settings save failed: " + err + "\n";
}

void OnsEngine::ui_reload_settings() {
    settings_.clear();
    store_.settings_load("ons", settings_);
    auto it = settings_.find("auto_delay");
    int ad = it != settings_.end() ? std::atoi(it->second.c_str()) : 12;
    auto_delay_frames_ = std::clamp(ad, 4, 60);
    auto iv = settings_.find("bgm_volume");
    int vol = iv != settings_.end() ? std::atoi(iv->second.c_str()) : 100;
    bgm_gain_ = (float)std::clamp(vol, 0, 100) / 100.0f;
}

void OnsEngine::set_setting(const std::string& k, const std::string& v) {
    settings_[k] = v;
    ui_persist();
    ui_reload_settings();
}

void OnsEngine::ui_cycle(const std::string& key) {
    if (key == "auto_delay") {
        int next = auto_delay_frames_ >= 30 ? 6 : (auto_delay_frames_ >= 20 ? 30 : (auto_delay_frames_ >= 12 ? 20 : 12));
        settings_["auto_delay"] = std::to_string(next);
    } else if (key == "bgm_volume") {
        int cur = (int)(bgm_gain_ * 100.0f + 0.5f);
        int next = cur > 80 ? 40 : (cur > 55 ? 100 : (cur > 20 ? 80 : 55));
        settings_["bgm_volume"] = std::to_string(next);
    }
    ui_persist();
    ui_reload_settings();
    log_ += "[ui] setting " + key + " -> " + settings_[key] + "\n";
}

std::string OnsEngine::serialize_state() const {
    std::string o;
    auto u32 = [&](uint32_t v) { o.append((const char*)&v, 4); };
    auto u64 = [&](uint64_t v) { o.append((const char*)&v, 8); };
    auto i64 = [&](int64_t v) { o.append((const char*)&v, 8); };
    auto str = [&](const std::string& x) { u32((uint32_t)x.size()); o.append(x); };
    o += "ONS9";
    u64((uint64_t)pc_);
    u32((uint32_t)wait_);
    str(page_text_);
    u32(clear_on_next_text_ ? 1u : 0u);
    i64(wait_var_);
    u32(auto_click_ ? 1u : 0u);
    str(bg_name_);
    u32((uint32_t)call_stack_.size());
    for (size_t v : call_stack_) u64((uint64_t)v);
    u32((uint32_t)vars_.size());
    for (const auto& kv : vars_) { u32((uint32_t)(int32_t)kv.first); i64(kv.second); }
    u32((uint32_t)str_vars_.size());
    for (const auto& kv : str_vars_) { u32((uint32_t)(int32_t)kv.first); str(kv.second); }
    u32((uint32_t)for_stack_.size());
    for (const auto& f : for_stack_) { u32((uint32_t)(int32_t)f.var); i64(f.end); u64((uint64_t)f.body_pc); }
    return o;
}

bool OnsEngine::restore_state(const std::string& blob, std::string* err) {
    size_t pos = 0;
    auto need = [&](size_t n) { if (pos + n > blob.size()) { if (err) *err = "state truncated"; return false; } return true; };
    auto u32r = [&](uint32_t& v) { if (!need(4)) return false; std::memcpy(&v, blob.data() + pos, 4); pos += 4; return true; };
    auto u64r = [&](uint64_t& v) { if (!need(8)) return false; std::memcpy(&v, blob.data() + pos, 8); pos += 8; return true; };
    auto i64r = [&](int64_t& v) { if (!need(8)) return false; std::memcpy(&v, blob.data() + pos, 8); pos += 8; return true; };
    auto strr = [&](std::string& x) -> bool { uint32_t n; if (!u32r(n) || n > 16u * 1024 * 1024 || !need(n)) return false; x.assign(blob.data() + pos, n); pos += n; return true; };
    if (blob.size() < 4 || blob.compare(0, 4, "ONS9") != 0) { if (err) *err = "bad state magic"; return false; }
    pos = 4;
    uint64_t pc = 0; uint32_t w = 0;
    if (!u64r(pc) || !u32r(w)) return false;
    std::string pt, bn;
    if (!strr(pt)) return false;
    uint32_t clr = 0; if (!u32r(clr)) return false;
    int64_t wv = 0; if (!i64r(wv)) return false;
    uint32_t ac = 0; if (!u32r(ac)) return false;
    if (!strr(bn)) return false;
    uint32_t ncs = 0; if (!u32r(ncs) || ncs > 100000) return false;
    std::vector<size_t> cs(ncs);
    for (uint32_t i = 0; i < ncs; ++i) { uint64_t v; if (!u64r(v)) return false; cs[i] = (size_t)v; }
    uint32_t nv = 0; if (!u32r(nv) || nv > 200000) return false;
    std::unordered_map<int, int64_t> vars;
    for (uint32_t i = 0; i < nv; ++i) { uint32_t k; int64_t v; if (!u32r(k) || !i64r(v)) return false; vars[(int)(int32_t)k] = v; }
    uint32_t ns = 0; if (!u32r(ns) || ns > 200000) return false;
    std::unordered_map<int, std::string> sv;
    for (uint32_t i = 0; i < ns; ++i) { uint32_t k; std::string v; if (!u32r(k) || !strr(v)) return false; sv[(int)(int32_t)k] = v; }
    uint32_t nf = 0; if (!u32r(nf) || nf > 10000) return false;
    std::vector<ForFrame> fs(nf);
    for (uint32_t i = 0; i < nf; ++i) { uint32_t v; int64_t e; uint64_t b; if (!u32r(v) || !i64r(e) || !u64r(b)) return false; fs[i].var = (int)(int32_t)v; fs[i].end = e; fs[i].body_pc = (size_t)b; }
    // commit
    pc_ = pc < lines_.size() ? (size_t)pc : pc_;
    wait_ = (w <= (uint32_t)Wait::Video) ? (Wait)w : Wait::Click;
    page_text_ = pt;
    clear_on_next_text_ = clr != 0;
    wait_var_ = wv;
    auto_click_ = ac != 0;
    call_stack_ = std::move(cs);
    vars_ = std::move(vars);
    str_vars_ = std::move(sv);
    for_stack_ = std::move(fs);
    param_stack_.clear();
    select_active_ = false;
    choices_.clear();
    click_left_ = click_right_ = false;
    auto_click_timer_ = 0;
    // 恢复背景
    std::string ln = lower(bn);
    if (bn.empty() || ln == "black") {
        bg_ = Image{}; bg_valid_ = false; bg_name_ = bn;
    } else if (ln == "white" || ln == "red" || ln == "blue" || ln == "green") {
        bg_ = Image{}; bg_.width = width_; bg_.height = height_; bg_.has_alpha = false;
        bg_.bgra.assign((size_t)width_ * (size_t)height_ * 4, 0);
        uint8_t r = 0, g = 0, b = 0;
        if (ln == "white") r = g = b = 255; else if (ln == "red") r = 255; else if (ln == "blue") b = 255; else if (ln == "green") g = 255;
        for (size_t i = 0; i + 3 < bg_.bgra.size(); i += 4) { bg_.bgra[i] = b; bg_.bgra[i + 1] = g; bg_.bgra[i + 2] = r; bg_.bgra[i + 3] = 255; }
        bg_valid_ = true; bg_name_ = bn;
    } else if (bn.size() >= 7 && bn[0] == '#') {
        unsigned int r = 0, g = 0, b = 0;
        if (std::sscanf(bn.c_str() + 1, "%2x%2x%2x", &r, &g, &b) == 3) {
            bg_ = Image{}; bg_.width = width_; bg_.height = height_; bg_.has_alpha = false;
            bg_.bgra.assign((size_t)width_ * (size_t)height_ * 4, 0);
            for (size_t i = 0; i + 3 < bg_.bgra.size(); i += 4) { bg_.bgra[i] = (uint8_t)b; bg_.bgra[i + 1] = (uint8_t)g; bg_.bgra[i + 2] = (uint8_t)r; bg_.bgra[i + 3] = 255; }
            bg_valid_ = true; bg_name_ = bn;
        }
    } else {
        Image img;
        if (load_image(bn, img, true)) { bg_ = std::move(img); bg_valid_ = true; bg_name_ = bn; }
    }
    return true;
}

bool OnsEngine::save_slot(int slot) {
    if (slot < 0 || slot >= 3) return false;
    std::string meta = "pc=" + std::to_string(pc_) + " ";
    std::string first;
    for (char ch : page_text_) {
        if (ch == '\n' || ch == '\r') { if (!first.empty()) break; continue; }
        first.push_back(ch);
        if (first.size() >= 36) break;
    }
    meta += first;
    std::string err;
    bool ok = store_.save_slot("ons", slot, meta, serialize_state(), &err);
    ui_msg_ = ok ? ("已保存到存档 " + std::to_string(slot + 1)) : ("保存失败: " + err);
    ui_msg_until_ms_ = clock_ms_ + 2500;
    log_ += "[save] slot " + std::to_string(slot) + (ok ? " ok" : " FAIL: " + err) + "\n";
    return ok;
}

bool OnsEngine::load_slot(int slot) {
    if (slot < 0 || slot >= 3) return false;
    std::string meta, blob, err;
    if (!store_.load_slot("ons", slot, meta, blob, &err)) {
        ui_msg_ = "读取存档 " + std::to_string(slot + 1) + " 失败: " + err;
        ui_msg_until_ms_ = clock_ms_ + 2500;
        log_ += "[load] slot " + std::to_string(slot) + " FAIL: " + err + "\n";
        return false;
    }
    if (!restore_state(blob, &err)) {
        ui_msg_ = "读档数据损坏: " + err;
        log_ += "[load] slot " + std::to_string(slot) + " FAIL: " + err + "\n";
        return false;
    }
    ui_mode_ = 0;
    log_ += "[load] slot " + std::to_string(slot) + " ok pc=" + std::to_string(pc_) + " text=" + page_text_ + "\n";
    return true;
}

void OnsEngine::ui_click(int x, int y) {
    const int px = width_ / 8, py = height_ / 10, pw = width_ * 3 / 4;
    const int bx = px + 60, bw = pw - 120, bh = std::clamp(height_ / 16, 34, 56), gap = bh / 4;
    int y0 = py + std::clamp(height_ / 14, 44, 84);
    auto hit = [&](int idx) { int ry = y0 + idx * (bh + gap); return x >= bx && x < bx + bw && y >= ry && y < ry + bh; };
    if (ui_mode_ == 1) {
        if (hit(0)) ui_open(2);
        else if (hit(1)) ui_open(3);
        else if (hit(2)) ui_open(4);
        else if (hit(3)) ui_close();
    } else if (ui_mode_ == 2 || ui_mode_ == 3) {
        for (int sl = 0; sl < 3; ++sl) {
            if (hit(sl)) {
                if (ui_mode_ == 2) save_slot(sl);
                else load_slot(sl);
                return;
            }
        }
        if (hit(3)) ui_open(1);
    } else if (ui_mode_ == 4) {
        if (hit(0)) ui_cycle("auto_delay");
        else if (hit(1)) ui_cycle("bgm_volume");
        else if (hit(2)) ui_open(1);
    }
}

void OnsEngine::render_ui() {
    const int px = width_ / 8, py = height_ / 10, pw = width_ * 3 / 4, ph = height_ * 4 / 5;
    surface_.fill_rect(px - 3, py - 3, pw + 6, ph + 6, 255, 200, 140, 220);
    surface_.fill_rect(px, py, pw, ph, 26, 24, 30, 242);
    const int bx = px + 60, bw = pw - 120, bh = std::clamp(height_ / 16, 34, 56), gap = bh / 4;
    int y0 = py + std::clamp(height_ / 14, 44, 84);
    const int fsz = std::clamp(height_ / 26, 16, 30);
    SoftTextStyle st;
    st.size = fsz;
    st.r = 255; st.g = 236; st.b = 210; st.a = 255;
    st.line_height = fsz + 8;
    st.shadow = false;
    // 标题
    const char* title = ui_mode_ == 1 ? "系统菜单" : (ui_mode_ == 2 ? "保存进度" : (ui_mode_ == 3 ? "读取进度" : "设置"));
    if (glyph_) soft_draw_text(surface_, glyph_, title, px + 60, py + 22, bw, st, 1);
    // 行
    std::vector<std::string> rows;
    if (ui_mode_ == 1) rows = {"保存进度", "读取进度", "设置", "返回游戏"};
    else if (ui_mode_ == 2 || ui_mode_ == 3) {
        for (int sl = 0; sl < 3; ++sl) {
            std::string meta;
            bool have = store_.slot_meta("ons", sl, meta);
            rows.push_back("存档 " + std::to_string(sl + 1) + "  " + (have ? meta : std::string("（空）")));
        }
        rows.push_back("返回");
    } else {
        rows.push_back("文字自动速度: " + std::to_string(auto_delay_frames_) + " 帧");
        rows.push_back("BGM 音量: " + std::to_string((int)(bgm_gain_ * 100.0f + 0.5f)) + "%");
        rows.push_back("返回");
    }
    for (size_t i = 0; i < rows.size(); ++i) {
        int ry = y0 + (int)i * (bh + gap);
        surface_.fill_rect(bx, ry, bw, bh, 58, 46, 44, 235);
        surface_.fill_rect(bx, ry, 4, bh, 255, 180, 96, 255);
        if (glyph_) soft_draw_text(surface_, glyph_, rows[i], bx + 24, ry + (bh - fsz) / 2, bw - 40, st, 1);
    }
    if (!ui_msg_.empty() && clock_ms_ < ui_msg_until_ms_) {
        SoftTextStyle ms = st;
        ms.r = 255; ms.g = 196; ms.b = 120;
        if (glyph_) soft_draw_text(surface_, glyph_, ui_msg_, px + 60, py + ph - fsz - 24, bw, ms, 1);
    }
}

void OnsEngine::pump_audio(AudioChunk& audio) {
    audio = AudioChunk{};
    if (!bgm_.playing || bgm_.pcm.frames() == 0) return;
    int rate = bgm_.pcm.sample_rate > 0 ? bgm_.pcm.sample_rate : 44100;
    int ch = bgm_.pcm.channels > 0 ? bgm_.pcm.channels : 1;
    size_t nframes = (size_t)rate * 16 / 1000;
    size_t total = bgm_.pcm.frames();
    audio.sample_rate = rate;
    audio.channels = 2;
    audio.pcm.resize(nframes * 2);
    const int16_t* src = bgm_.pcm.pcm.data();
    for (size_t i = 0; i < nframes; ++i) {
        if (bgm_.pos >= total) bgm_.pos = 0;
        int16_t l = src[bgm_.pos * (size_t)ch];
        int16_t r = ch > 1 ? src[bgm_.pos * (size_t)ch + 1] : l;
        if (bgm_gain_ < 0.999f) {
            l = (int16_t)((float)l * bgm_gain_);
            r = (int16_t)((float)r * bgm_gain_);
        }
        audio.pcm[i * 2] = l;
        audio.pcm[i * 2 + 1] = r;
        ++bgm_.pos;
    }
}

bool OnsEngine::step(Frame& frame, AudioChunk& audio) {
    audio = AudioChunk{};
    if (!running_) {
        if (err_.empty() && !finished_) err_ = "ons engine not started";
        return false;
    }
    if (finished_) return false;
    // 时钟推进
    advance_clock_ms(16);
    tick_wait();
    yield_frame_ = false;
    if (ui_mode_ == 0) run_frame_until_block(4000);
    if (!running_) return false;
    render(frame);
    pump_audio(audio);
    if (finished_) {
        running_ = false;
        return true;  // 结束帧仍返回一次
    }
    return true;
}

}  // namespace vgemu

using vgemu::OnsEngine;
REGISTER_ENGINE(OnsEngine, "ons", "ONScripter (NScripter)");
