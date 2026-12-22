// VGEmu core — TJS2 词法/语法分析实现（文本脚本）
#include "vgemu/tjs2.h"

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <sstream>

#include "vgemu/zip.h"  // cp932_to_utf8
#include "vgemu/game_config.h"  // game_config_decode_text（外置编码）

namespace vgemu {
namespace tjs2 {

namespace {
const VgemuConfig* g_script_text_cfg = nullptr;
}

void set_script_text_config(const VgemuConfig* cfg) { g_script_text_cfg = cfg; }

// ---------------------------------------------------------------- 文本解码

std::string decode_script_text(const std::vector<uint8_t>& raw) {
    auto decode_utf16 = [&](size_t start, bool little) -> std::string {
        std::string out;
        if (raw.size() < start) return out;
        size_t n = (raw.size() - start) / 2;
        out.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            uint32_t b0 = raw[start + i * 2], b1 = raw[start + i * 2 + 1];
            uint32_t cp = little ? (b0 | (b1 << 8)) : ((b0 << 8) | b1);
            if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < n) {
                uint32_t c0 = raw[start + (i + 1) * 2], c1 = raw[start + (i + 1) * 2 + 1];
                uint32_t lo = little ? (c0 | (c1 << 8)) : ((c0 << 8) | c1);
                if (lo >= 0xDC00 && lo < 0xE000) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    ++i;
                }
            }
            if (cp < 0x80) {
                out.push_back((char)cp);
            } else if (cp < 0x800) {
                out.push_back((char)(0xC0 | (cp >> 6)));
                out.push_back((char)(0x80 | (cp & 0x3F)));
            } else if (cp < 0x10000) {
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
        return out;
    };
    if (raw.size() >= 2 && raw[0] == 0xFF && raw[1] == 0xFE) return decode_utf16(2, true);
    if (raw.size() >= 2 && raw[0] == 0xFE && raw[1] == 0xFF) return decode_utf16(2, false);
    // 无 BOM 的 UTF-16 脚本/文本（部分汉化补丁脚本会保存为无 BOM UTF-16LE）：ASCII 源码中隔位为 0x00。
    // 若不识别，词法器会把 NUL 当空白跳过，但字符串字面量会保留 "\x00c\x00h..." 造成 storage 名错误。
    if (raw.size() >= 8) {
        size_t n = raw.size() / 2;
        size_t zeroOdd = 0, zeroEven = 0, nonzeroOdd = 0, nonzeroEven = 0;
        for (size_t i = 0; i < n; ++i) {
            if (raw[i * 2] == 0) ++zeroEven; else ++nonzeroEven;
            if (raw[i * 2 + 1] == 0) ++zeroOdd; else ++nonzeroOdd;
        }
        if (zeroOdd * 3 > n && zeroOdd > zeroEven * 3 && nonzeroEven > 0) return decode_utf16(0, true);
        if (zeroEven * 3 > n && zeroEven > zeroOdd * 3 && nonzeroOdd > 0) return decode_utf16(0, false);
    }
    if (raw.size() >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF) {
        return std::string((const char*)raw.data() + 3, raw.size() - 3);
    }
    // 外置编码（game_config / VGEMU_TEXT_ENCODING）：脚本自身 BOM 优先；无 BOM 时按显式编码严格解码，
    // 失败不回退其它编码（返回原串并输出一次诊断）。
    if (g_script_text_cfg && g_script_text_cfg->text.has_encoding) {
        std::string out, derr;
        TextEncoding used = TextEncoding::Unknown;
        if (game_config_decode_text(*g_script_text_cfg, raw.data(), raw.size(), out, &used, &derr))
            return out;
        static bool warned = false;
        if (!warned) {
            warned = true;
            std::fprintf(stderr, "[vgemu_config] script text strict decode failed (%s): %s\n",
                         g_script_text_cfg->text.encoding_name.c_str(), derr.c_str());
        }
        return std::string((const char*)raw.data(), raw.size());
    }
    std::string s((const char*)raw.data(), raw.size());
    if (is_valid_utf8(s)) return s;
    bool ok = false;
    std::string u = cp932_to_utf8(s, &ok);
    return ok ? u : s;
}

// ---------------------------------------------------------------- 词法

Lexer::Lexer(const std::string& utf8_src) : src_(utf8_src) {}

bool Lexer::starts_with(const char* s) const {
    size_t n = std::strlen(s);
    return p_ + n <= src_.size() && src_.compare(p_, n, s) == 0;
}

void Lexer::skip_ws_comments() {
    for (;;) {
        while (p_ < src_.size()) {
            unsigned char c = (unsigned char)src_[p_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f') {
                ++p_;
            } else if (c == '\n') {
                ++line_;
                ++p_;
            } else {
                break;
            }
        }
        if (p_ + 1 < src_.size() && src_[p_] == '/' && src_[p_ + 1] == '/') {
            while (p_ < src_.size() && src_[p_] != '\n') ++p_;
            continue;
        }
        if (p_ + 1 < src_.size() && src_[p_] == '/' && src_[p_ + 1] == '*') {
            p_ += 2;
            while (p_ + 1 < src_.size() && !(src_[p_] == '*' && src_[p_ + 1] == '/')) {
                if (src_[p_] == '\n') ++line_;
                ++p_;
            }
            if (p_ + 1 < src_.size()) p_ += 2;
            continue;
        }
        break;
    }
}

Token Lexer::read_number() {
    Token t;
    t.line = line_;
    size_t start = p_;
    bool real = false;
    if (src_[p_] == '0' && p_ + 1 < src_.size() && (src_[p_ + 1] == 'x' || src_[p_ + 1] == 'X')) {
        p_ += 2;
        while (p_ < src_.size() && std::isxdigit((unsigned char)src_[p_])) ++p_;
        t.kind = Tok::IntLit;
        t.text = src_.substr(start, p_ - start);
        t.num = (double)std::strtoull(t.text.c_str() + 2, nullptr, 16);
        return t;
    }
    while (p_ < src_.size() && std::isdigit((unsigned char)src_[p_])) ++p_;
    if (p_ < src_.size() && src_[p_] == '.' && !(p_ + 1 < src_.size() && src_[p_ + 1] == '.')) {
        real = true;
        ++p_;
        while (p_ < src_.size() && std::isdigit((unsigned char)src_[p_])) ++p_;
    }
    if (p_ < src_.size() && (src_[p_] == 'e' || src_[p_] == 'E')) {
        size_t save = p_;
        ++p_;
        if (p_ < src_.size() && (src_[p_] == '+' || src_[p_] == '-')) ++p_;
        if (p_ < src_.size() && std::isdigit((unsigned char)src_[p_])) {
            real = true;
            while (p_ < src_.size() && std::isdigit((unsigned char)src_[p_])) ++p_;
        } else {
            p_ = save;
        }
    }
    t.text = src_.substr(start, p_ - start);
    t.kind = real ? Tok::RealLit : Tok::IntLit;
    t.num = std::strtod(t.text.c_str(), nullptr);
    return t;
}

Token Lexer::read_string(char quote) {
    Token t;
    t.kind = Tok::StrLit;
    t.line = line_;
    ++p_;  // 跳过开引号
    std::string out;
    while (p_ < src_.size()) {
        char c = src_[p_];
        if (c == quote) {
            ++p_;
            t.text = out;
            return t;
        }
        if (c == '\\' && p_ + 1 < src_.size()) {
            char e = src_[p_ + 1];
            p_ += 2;
            switch (e) {
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case '0': out.push_back('\0'); break;
                case 'a': out.push_back('\a'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'v': out.push_back('\v'); break;
                case '\\': out.push_back('\\'); break;
                case '"': out.push_back('"'); break;
                case '\'': out.push_back('\''); break;
                case 'x': {
                    int v = 0, k = 0;
                    while (k < 2 && p_ < src_.size() && std::isxdigit((unsigned char)src_[p_])) {
                        char h = src_[p_++];
                        v = v * 16 + (h <= '9' ? h - '0' : (std::tolower((unsigned char)h) - 'a' + 10));
                        ++k;
                    }
                    out.push_back((char)v);
                    break;
                }
                case 'u': {
                    // \uXXXX → UTF-8
                    int v = 0, k = 0;
                    while (k < 4 && p_ < src_.size() && std::isxdigit((unsigned char)src_[p_])) {
                        char h = src_[p_++];
                        v = v * 16 + (h <= '9' ? h - '0' : (std::tolower((unsigned char)h) - 'a' + 10));
                        ++k;
                    }
                    if (v < 0x80) {
                        out.push_back((char)v);
                    } else if (v < 0x800) {
                        out.push_back((char)(0xC0 | (v >> 6)));
                        out.push_back((char)(0x80 | (v & 0x3F)));
                    } else {
                        out.push_back((char)(0xE0 | (v >> 12)));
                        out.push_back((char)(0x80 | ((v >> 6) & 0x3F)));
                        out.push_back((char)(0x80 | (v & 0x3F)));
                    }
                    break;
                }
                case '\n': ++line_; break;
                default: out.push_back(e); break;
            }
            continue;
        }
        if (c == '\n') ++line_;
        out.push_back(c);
        ++p_;
    }
    throw TjsError{"字符串未闭合", t.line};
}

Token Lexer::read_ident() {
    Token t;
    t.line = line_;
    size_t start = p_;
    while (p_ < src_.size()) {
        unsigned char c = (unsigned char)src_[p_];
        if (std::isalnum(c) || c == '_' || c == '$' || c >= 0x80) {
            ++p_;
        } else {
            break;
        }
    }
    t.text = src_.substr(start, p_ - start);
    t.kind = Tok::Ident;
    static const struct { const char* w; Tok k; } kws[] = {
        {"var", Tok::KwVar}, {"const", Tok::KwConst}, {"function", Tok::KwFunction}, {"class", Tok::KwClass},
        {"extends", Tok::KwExtends}, {"property", Tok::KwProperty}, {"getter", Tok::KwGetter}, {"setter", Tok::KwSetter},
        {"static", Tok::KwStatic}, {"if", Tok::KwIf}, {"else", Tok::KwElse}, {"while", Tok::KwWhile}, {"do", Tok::KwDo},
        {"for", Tok::KwFor}, {"in", Tok::KwIn}, {"switch", Tok::KwSwitch}, {"case", Tok::KwCase},
        {"default", Tok::KwDefault}, {"break", Tok::KwBreak}, {"continue", Tok::KwContinue}, {"return", Tok::KwReturn},
        {"try", Tok::KwTry}, {"catch", Tok::KwCatch}, {"finally", Tok::KwFinally}, {"throw", Tok::KwThrow},
        {"new", Tok::KwNew}, {"delete", Tok::KwDelete}, {"typeof", Tok::KwTypeof}, {"instanceof", Tok::KwInstanceof},
        {"isvalid", Tok::KwIsvalid}, {"incontextof", Tok::KwIncontextof}, {"this", Tok::KwThis}, {"super", Tok::KwSuper},
        {"global", Tok::KwGlobal}, {"true", Tok::KwTrue}, {"false", Tok::KwFalse}, {"null", Tok::KwNull},
        {"with", Tok::KwWith}, {"void", Tok::KwVoid}, {"invalidate", Tok::KwInvalidate},
    };
    for (const auto& kw : kws) {
        if (t.text == kw.w) {
            t.kind = kw.k;
            break;
        }
    }
    return t;
}

static bool regex_allowed(Tok prev) {
    switch (prev) {
        case Tok::Ident: case Tok::IntLit: case Tok::RealLit: case Tok::StrLit: case Tok::OctetLit:
        case Tok::RegexLit: case Tok::RParen: case Tok::RBracket: case Tok::RBrace:
        case Tok::PlusPlus: case Tok::MinusMinus:
        case Tok::KwThis: case Tok::KwSuper: case Tok::KwTrue: case Tok::KwFalse: case Tok::KwNull: case Tok::KwVoid:
            return false;
        default:
            return true;
    }
}

std::vector<Token> Lexer::tokenize() {
    std::vector<Token> out;
    for (;;) {
        skip_ws_comments();
        Token t;
        t.line = line_;
        if (p_ >= src_.size()) {
            t.kind = Tok::End;
            out.push_back(t);
            return out;
        }
        char c = src_[p_];
        Tok prev = out.empty() ? Tok::End : out.back().kind;
        // 正则字面量：/pattern/flags（依据前一个 token 判断是除号还是正则）
        if (c == '/' && regex_allowed(prev)) {
            size_t start = p_ + 1;
            size_t i = start;
            bool in_class = false, closed = false;
            while (i < src_.size()) {
                char ch = src_[i];
                if (ch == '\n') break;
                if (ch == '\\' && i + 1 < src_.size()) { i += 2; continue; }
                if (ch == '[') in_class = true;
                else if (ch == ']') in_class = false;
                else if (ch == '/' && !in_class) { closed = true; break; }
                ++i;
            }
            if (closed) {
                t.kind = Tok::RegexLit;
                t.text = src_.substr(start, i - start);
                ++i;
                size_t fs = i;
                while (i < src_.size() && std::isalpha((unsigned char)src_[i])) ++i;
                t.flags = src_.substr(fs, i - fs);
                p_ = i;
                out.push_back(t);
                continue;
            }
        }
        if (std::isdigit((unsigned char)c) || (c == '.' && p_ + 1 < src_.size() && std::isdigit((unsigned char)src_[p_ + 1]))) {
            out.push_back(read_number());
            continue;
        }
        if (std::isalpha((unsigned char)c) || c == '_' || (unsigned char)c >= 0x80) {
            out.push_back(read_ident());
            continue;
        }
        if (c == '"' || c == '\'') {
            out.push_back(read_string(c));
            continue;
        }
        if (c == '@' && p_ + 1 < src_.size() && (src_[p_ + 1] == '"' || src_[p_ + 1] == '\'')) {
            ++p_;
            Token it = read_string(src_[p_]);
            it.interp = true;
            it.line = t.line;
            out.push_back(it);
            continue;
        }
        if (starts_with("<%")) {
            // 八位字节串字面量：跳到 %>
            size_t e = src_.find("%>", p_ + 2);
            if (e == std::string::npos) throw TjsError{"八位字节串未闭合", t.line};
            t.kind = Tok::OctetLit;
            t.text = src_.substr(p_ + 2, e - p_ - 2);
            for (size_t i = p_; i < e; ++i)
                if (src_[i] == '\n') ++line_;
            p_ = e + 2;
            out.push_back(t);
            continue;
        }
        struct Op { const char* s; Tok k; };
        static const Op ops[] = {
            {"<->", Tok::Swap}, {"...", Tok::Ellipsis}, {">>>=", Tok::UShrAssign}, {"===", Tok::StrictEq}, {"=>", Tok::Comma}, {"!==", Tok::StrictNe}, {"<<=", Tok::ShlAssign},
            {">>=", Tok::ShrAssign}, {">>>", Tok::UShr}, {"++", Tok::PlusPlus}, {"--", Tok::MinusMinus},
            {"&&=", Tok::LogAndAssign}, {"||=", Tok::LogOrAssign},
            {"&&", Tok::AmpAmp}, {"||", Tok::PipePipe}, {"<<", Tok::Shl}, {">>", Tok::Shr}, {"<=", Tok::Le},
            {">=", Tok::Ge}, {"==", Tok::Eq}, {"!=", Tok::Ne}, {"+=", Tok::PlusAssign}, {"-=", Tok::MinusAssign},
            {"*=", Tok::StarAssign}, {"/=", Tok::SlashAssign}, {"%=", Tok::PercentAssign}, {"&=", Tok::AmpAssign},
            {"|=", Tok::PipeAssign}, {"^=", Tok::CaretAssign}, {"\\=", Tok::BackslashAssign},
        };
        bool matched = false;
        for (const auto& op : ops) {
            if (starts_with(op.s)) {
                t.kind = op.k;
                t.text = op.s;
                p_ += std::strlen(op.s);
                out.push_back(t);
                matched = true;
                break;
            }
        }
        if (matched) continue;
        Tok k = Tok::End;
        switch (c) {
            case '(': k = Tok::LParen; break;
            case ')': k = Tok::RParen; break;
            case '[': k = Tok::LBracket; break;
            case ']': k = Tok::RBracket; break;
            case '{': k = Tok::LBrace; break;
            case '}': k = Tok::RBrace; break;
            case '.': k = Tok::Dot; break;
            case ',': k = Tok::Comma; break;
            case ';': k = Tok::Semicolon; break;
            case ':': k = Tok::Colon; break;
            case '?': k = Tok::Question; break;
            case '+': k = Tok::Plus; break;
            case '-': k = Tok::Minus; break;
            case '*': k = Tok::Star; break;
            case '/': k = Tok::Slash; break;
            case '%': k = Tok::Percent; break;
            case '&': k = Tok::Amp; break;
            case '|': k = Tok::Pipe; break;
            case '^': k = Tok::Caret; break;
            case '~': k = Tok::Tilde; break;
            case '!': k = Tok::Bang; break;
            case '<': k = Tok::Lt; break;
            case '>': k = Tok::Gt; break;
            case '=': k = Tok::Assign; break;
            case '#': k = Tok::Hash; break;
            case '$': k = Tok::Dollar; break;
            case '\\': k = Tok::Backslash; break;
            default:
                throw TjsError{std::string("无法识别的字符: ") + c, t.line};
        }
        t.kind = k;
        t.text = std::string(1, c);
        ++p_;
        out.push_back(t);
    }
}

// ---------------------------------------------------------------- 语法

Parser::Parser(std::vector<Token> tokens) : t_(std::move(tokens)) {}

const Token& Parser::peek(size_t k) const {
    size_t i = p_ + k;
    if (i >= t_.size()) return t_.back();
    return t_[i];
}
const Token& Parser::next() {
    const Token& t = peek();
    if (p_ < t_.size()) ++p_;
    return t;
}
bool Parser::check(Tok k, size_t off) const { return peek(off).kind == k; }
bool Parser::match(Tok k) {
    if (check(k)) {
        next();
        return true;
    }
    return false;
}
const Token& Parser::expect(Tok k, const char* what) {
    if (!check(k)) {
        std::ostringstream os;
        os << "此处需要 " << what << "，但遇到 '" << (peek().text.empty() ? "EOF" : peek().text) << "'";
        throw TjsError{os.str(), peek().line};
    }
    return next();
}
void Parser::error(const std::string& msg) const { throw TjsError{msg, peek().line}; }

static bool is_name_token(Tok k) {
    switch (k) {
        case Tok::Ident:
        case Tok::KwVar: case Tok::KwFunction: case Tok::KwClass: case Tok::KwExtends: case Tok::KwProperty:
        case Tok::KwGetter: case Tok::KwSetter: case Tok::KwStatic: case Tok::KwIf: case Tok::KwElse:
        case Tok::KwWhile: case Tok::KwDo: case Tok::KwFor: case Tok::KwIn: case Tok::KwSwitch: case Tok::KwCase:
        case Tok::KwDefault: case Tok::KwBreak: case Tok::KwContinue: case Tok::KwReturn: case Tok::KwTry:
        case Tok::KwCatch: case Tok::KwFinally: case Tok::KwThrow: case Tok::KwNew: case Tok::KwDelete:
        case Tok::KwTypeof: case Tok::KwInstanceof: case Tok::KwIsvalid: case Tok::KwIncontextof:
        case Tok::KwThis: case Tok::KwSuper: case Tok::KwGlobal: case Tok::KwTrue: case Tok::KwFalse:
        case Tok::KwNull: case Tok::KwWith: case Tok::KwConst: case Tok::KwVoid: case Tok::KwInvalidate:
            return true;
        default:
            return false;
    }
}

const Token& Parser::expect_name(const char* what) {
    if (!is_name_token(peek().kind)) {
        std::ostringstream os;
        os << "此处需要 " << what << "，但遇到 '" << (peek().text.empty() ? "EOF" : peek().text) << "'";
        throw TjsError{os.str(), peek().line};
    }
    return next();
}

Script Parser::parse() {
    Script s;
    while (!check(Tok::End)) {
        if (match(Tok::Semicolon)) continue;
        s.body.push_back(parse_stmt());
    }
    s.token_count = t_.size();
    return s;
}

std::vector<StmtPtr> Parser::parse_block_body() {
    std::vector<StmtPtr> out;
    expect(Tok::LBrace, "'{'");
    while (!check(Tok::RBrace) && !check(Tok::End)) {
        if (match(Tok::Semicolon)) continue;
        out.push_back(parse_stmt());
    }
    expect(Tok::RBrace, "'}'");
    return out;
}

StmtPtr Parser::parse_block() {
    auto s = std::make_shared<Stmt>();
    s->kind = Stmt::Kind::Block;
    s->line = peek().line;
    s->body = parse_block_body();
    return s;
}

StmtPtr Parser::parse_var_decl(bool need_semi) {
    auto s = std::make_shared<Stmt>();
    s->kind = Stmt::Kind::VarDecl;
    s->line = peek().line;
    for (;;) {
        const Token& id = expect(Tok::Ident, "变量名");
        skip_optional_type();
        ExprPtr init;
        if (match(Tok::Assign)) init = parse_assign();
        s->decls.emplace_back(id.text, init);
        if (!match(Tok::Comma)) break;
    }
    if (need_semi) match(Tok::Semicolon);
    return s;
}

StmtPtr Parser::parse_if() {
    auto s = std::make_shared<Stmt>();
    s->kind = Stmt::Kind::If;
    s->line = peek().line;
    expect(Tok::LParen, "'('");
    s->expr = parse_expr();
    expect(Tok::RParen, "')'");
    s->body.push_back(parse_stmt());
    if (match(Tok::KwElse)) s->body2.push_back(parse_stmt());
    return s;
}

StmtPtr Parser::parse_while() {
    auto s = std::make_shared<Stmt>();
    s->kind = Stmt::Kind::While;
    s->line = peek().line;
    expect(Tok::LParen, "'('");
    s->expr = parse_expr();
    expect(Tok::RParen, "')'");
    s->body.push_back(parse_stmt());
    return s;
}

StmtPtr Parser::parse_do() {
    auto s = std::make_shared<Stmt>();
    s->kind = Stmt::Kind::DoWhile;
    s->line = peek().line;
    s->body.push_back(parse_stmt());
    expect(Tok::KwWhile, "'while'");
    expect(Tok::LParen, "'('");
    s->expr = parse_expr();
    expect(Tok::RParen, "')'");
    match(Tok::Semicolon);
    return s;
}

StmtPtr Parser::parse_for() {
    int line = peek().line;
    expect(Tok::LParen, "'('");
    // for (var k in obj) / for (k in obj)
    if (check(Tok::KwVar) || check(Tok::KwConst)) {
        next();
        const Token& id = expect(Tok::Ident, "变量名");
        if (match(Tok::KwIn)) {
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::ForIn;
            s->line = line;
            s->name = id.text;
            s->expr = parse_expr();
            expect(Tok::RParen, "')'");
            s->body.push_back(parse_stmt());
            return s;
        }
        auto s = std::make_shared<Stmt>();
        s->kind = Stmt::Kind::For;
        s->line = line;
        auto vd = std::make_shared<Stmt>();
        vd->kind = Stmt::Kind::VarDecl;
        ExprPtr init;
        if (match(Tok::Assign)) init = parse_assign();
        vd->decls.emplace_back(id.text, init);
        while (match(Tok::Comma)) {
            const Token& id2 = expect(Tok::Ident, "变量名");
            ExprPtr init2;
            if (match(Tok::Assign)) init2 = parse_assign();
            vd->decls.emplace_back(id2.text, init2);
        }
        s->body.push_back(vd);  // body[0] = 初始化
        expect(Tok::Semicolon, "';'");
        if (!check(Tok::Semicolon)) s->expr = parse_expr();
        expect(Tok::Semicolon, "';'");
        if (!check(Tok::RParen)) s->expr2 = parse_expr();
        expect(Tok::RParen, "')'");
        s->body.push_back(parse_stmt());
        return s;
    }
    auto s = std::make_shared<Stmt>();
    s->kind = Stmt::Kind::For;
    s->line = line;
    if (!check(Tok::Semicolon)) {
        s->expr = parse_expr();
        if (match(Tok::KwIn)) {
            // for (k in obj)：左值必须是标识符
            if (s->expr && s->expr->kind == Expr::Kind::Ident) {
                auto fi = std::make_shared<Stmt>();
                fi->kind = Stmt::Kind::ForIn;
                fi->line = line;
                fi->name = s->expr->text;
                fi->expr = parse_expr();
                expect(Tok::RParen, "')'");
                fi->body.push_back(parse_stmt());
                return fi;
            }
            error("for-in 左侧必须是变量名");
        }
    }
    expect(Tok::Semicolon, "';'");
    if (!check(Tok::Semicolon)) s->expr2 = parse_expr();
    expect(Tok::Semicolon, "';'");
    if (!check(Tok::RParen)) s->expr3 = parse_expr();
    expect(Tok::RParen, "')'");
    s->body.push_back(parse_stmt());
    return s;
}

StmtPtr Parser::parse_switch() {
    auto s = std::make_shared<Stmt>();
    s->kind = Stmt::Kind::Switch;
    s->line = peek().line;
    expect(Tok::LParen, "'('");
    s->expr = parse_expr();
    expect(Tok::RParen, "')'");
    expect(Tok::LBrace, "'{'");
    while (!check(Tok::RBrace) && !check(Tok::End)) {
        Stmt::Case c;
        if (match(Tok::KwCase)) {
            c.value = parse_expr();
            expect(Tok::Colon, "':'");
        } else if (match(Tok::KwDefault)) {
            c.is_default = true;
            expect(Tok::Colon, "':'");
        } else {
            error("switch 中需要 case 或 default");
        }
        while (!check(Tok::KwCase) && !check(Tok::KwDefault) && !check(Tok::RBrace) && !check(Tok::End)) {
            if (match(Tok::Semicolon)) continue;
            c.stmts.push_back(parse_stmt());
        }
        s->cases.push_back(std::move(c));
    }
    expect(Tok::RBrace, "'}'");
    return s;
}

StmtPtr Parser::parse_try() {
    auto s = std::make_shared<Stmt>();
    s->kind = Stmt::Kind::Try;
    s->line = peek().line;
    s->body = parse_block_body();
    if (match(Tok::KwCatch)) {
        if (match(Tok::LParen)) {
            // TJS2 允许 catch (e) { }（绑定异常变量）与 catch (...) { } / catch () { }（不关心异常值）
            if (!match(Tok::Ellipsis) && !check(Tok::RParen)) {
                s->name = expect(Tok::Ident, "异常变量名").text;
            }
            expect(Tok::RParen, "')'");
        }
        s->body3 = parse_block_body();
    }
    if (match(Tok::KwFinally)) {
        s->body2 = parse_block_body();
    }
    return s;
}

std::vector<std::string> Parser::parse_params(std::vector<ExprPtr>* defaults) {
    std::vector<std::string> out;
    expect(Tok::LParen, "'('");
    if (!check(Tok::RParen)) {
        for (;;) {
            // TJS2 匿名可变参数：function f(a, *)  （接收剩余实参但不绑定名字）
            if (check(Tok::Star)) {
                next();
                out.push_back("*");
                if (defaults) defaults->push_back(nullptr);
                if (!match(Tok::Comma)) break;
                continue;
            }
            if (check(Tok::Amp)) next();  // 引用参数 &x（暂按值传递）
            const Token& id = expect(Tok::Ident, "参数名");
            std::string pname = id.text;
            skip_optional_type();  // TJS2 可选参数类型注解 `a : int`
            // TJS2 可变参数：name* 收集从该位置起的所有剩余实参为 Array（在 Vm::call 里绑定）
            if (match(Tok::Star)) pname += "*";
            out.push_back(pname);
            ExprPtr def;
            if (pname.empty() || pname.back() != '*') {
                if (match(Tok::Assign)) def = parse_assign();
            }
            if (defaults) defaults->push_back(def);
            if (!match(Tok::Comma)) break;
        }
    }
    expect(Tok::RParen, "')'");
    return out;
}

StmtPtr Parser::parse_func_decl() {
    auto s = std::make_shared<Stmt>();
    s->kind = Stmt::Kind::FuncDecl;
    s->line = peek().line;
    s->name = expect(Tok::Ident, "函数名").text;
    // TJS2 允许省略空参数表：function lockMotion { ... }
    if (check(Tok::LParen)) s->params = parse_params(&s->param_defaults);
    skip_optional_type();  // 可选返回类型注解
    s->body = parse_block_body();
    return s;
}

void Parser::skip_optional_type() {
    // TJS2 variable_type: `: 类型名`（void/int/real/string/octet 或任意符号），运行期忽略类型
    if (check(Tok::Colon) && is_name_token(peek(1).kind)) {
        next();
        next();
    }
}

void Parser::parse_property_body(ClassMember& m) {
    if (match(Tok::Assign)) {
        m.init = parse_assign();
        match(Tok::Semicolon);
        return;
    }
    expect(Tok::LBrace, "'{'");
    while (!check(Tok::RBrace) && !check(Tok::End)) {
        if (match(Tok::Semicolon)) continue;
        if (match(Tok::KwGetter)) {
            m.has_getter = true;
            if (match(Tok::LParen)) expect(Tok::RParen, "')'");
            skip_optional_type();
            m.getter_body = parse_block_body();
        } else if (match(Tok::KwSetter)) {
            m.has_setter = true;
            if (match(Tok::LParen)) {
                m.setter_param = expect(Tok::Ident, "参数名").text;
                skip_optional_type();
                expect(Tok::RParen, "')'");
            }
            m.setter_body = parse_block_body();
        } else {
            error("property 块中需要 getter 或 setter");
        }
    }
    expect(Tok::RBrace, "'}'");
}

std::vector<ClassMember> Parser::parse_class_body() {
    std::vector<ClassMember> out;
    expect(Tok::LBrace, "'{'");
    while (!check(Tok::RBrace) && !check(Tok::End)) {
        if (match(Tok::Semicolon)) continue;
        ClassMember m;
        m.line = peek().line;
        if (match(Tok::KwStatic)) m.is_static = true;
        if (match(Tok::KwVar) || match(Tok::KwConst)) {
            m.kind = ClassMember::Kind::Var;
            m.name = expect(Tok::Ident, "成员变量名").text;
            skip_optional_type();
            if (match(Tok::Assign)) m.init = parse_assign();
            while (match(Tok::Comma)) {
                ClassMember m2;
                m2.kind = ClassMember::Kind::Var;
                m2.is_static = m.is_static;
                m2.line = peek().line;
                m2.name = expect(Tok::Ident, "成员变量名").text;
                skip_optional_type();
                if (match(Tok::Assign)) m2.init = parse_assign();
                out.push_back(std::move(m2));
            }
            match(Tok::Semicolon);
            out.push_back(std::move(m));
        } else if (match(Tok::KwFunction)) {
            m.kind = ClassMember::Kind::Function;
            m.name = expect(Tok::Ident, "方法名").text;
            // TJS2 允许省略空参数表：function setGain { ... }
            if (check(Tok::LParen)) m.params = parse_params(&m.param_defaults);
            skip_optional_type();
            m.body = parse_block_body();
            out.push_back(std::move(m));
        } else if (match(Tok::KwProperty)) {
            m.kind = ClassMember::Kind::Property;
            m.name = expect(Tok::Ident, "属性名").text;
            parse_property_body(m);
            out.push_back(std::move(m));
        } else {
            // class 体内允许普通语句（类定义时执行，如 wwFollowing += wwFollowingWeak;）
            m.kind = ClassMember::Kind::Stmt;
            m.body.push_back(parse_stmt());
            out.push_back(std::move(m));
        }
    }
    expect(Tok::RBrace, "'}'");
    return out;
}

StmtPtr Parser::parse_class_decl() {
    auto s = std::make_shared<Stmt>();
    s->kind = Stmt::Kind::ClassDecl;
    s->line = peek().line;
    s->name = expect(Tok::Ident, "类名").text;
    if (match(Tok::KwExtends)) {
        s->base = parse_incontextof();
        s->bases.push_back(s->base);
        while (match(Tok::Comma)) s->bases.push_back(parse_incontextof());
    }
    s->members = parse_class_body();
    return s;
}

StmtPtr Parser::parse_stmt() {
    int line = peek().line;
    switch (peek().kind) {
        case Tok::LBrace: return parse_block();
        case Tok::KwVar:
        case Tok::KwConst:
            next();
            return parse_var_decl(true);
        case Tok::KwIf: next(); return parse_if();
        case Tok::KwWhile: next(); return parse_while();
        case Tok::KwDo: next(); return parse_do();
        case Tok::KwFor: next(); return parse_for();
        case Tok::KwSwitch: next(); return parse_switch();
        case Tok::KwTry: next(); return parse_try();
        case Tok::KwFunction: next(); return parse_func_decl();
        case Tok::KwClass: next(); return parse_class_decl();
        case Tok::KwWith: {
            next();
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::With;
            s->line = line;
            expect(Tok::LParen, "'('");
            s->expr = parse_expr();
            expect(Tok::RParen, "')'");
            s->body.push_back(parse_stmt());
            return s;
        }
        case Tok::KwBreak: {
            next();
            match(Tok::Semicolon);
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::Break;
            s->line = line;
            return s;
        }
        case Tok::KwContinue: {
            next();
            match(Tok::Semicolon);
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::Continue;
            s->line = line;
            return s;
        }
        case Tok::KwReturn: {
            next();
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::Return;
            s->line = line;
            if (!check(Tok::Semicolon) && !check(Tok::RBrace) && !check(Tok::End)) s->expr = parse_expr();
            match(Tok::Semicolon);
            return s;
        }
        case Tok::KwThrow: {
            next();
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::Throw;
            s->line = line;
            s->expr = parse_expr();
            match(Tok::Semicolon);
            return s;
        }
        case Tok::Semicolon: {
            next();
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::Empty;
            s->line = line;
            return s;
        }
        case Tok::KwProperty: {
            next();
            ClassMember m;
            m.kind = ClassMember::Kind::Property;
            m.line = line;
            m.name = expect(Tok::Ident, "属性名").text;
            parse_property_body(m);
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::PropertyDecl;
            s->line = line;
            s->name = m.name;
            s->members.push_back(std::move(m));
            return s;
        }
        default: {
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::Expr;
            s->line = line;
            s->expr = parse_expr();
            // TJS2 后缀 if：expr if (cond);（注意必须在吃掉分号之前判断，否则会把下一条 if 语句误当后缀）
            if (match(Tok::KwIf)) {
                auto cond = parse_expr();
                match(Tok::Semicolon);
                auto st = std::make_shared<Stmt>();
                st->kind = Stmt::Kind::If;
                st->line = line;
                st->expr = cond;
                st->body.push_back(s);
                return st;
            }
            match(Tok::Semicolon);
            return s;
        }
    }
}

ExprPtr Parser::parse_expr() {
    ExprPtr e = parse_assign();
    while (check(Tok::Comma)) {
        int line = peek().line;
        next();
        auto b = std::make_shared<Expr>();
        b->kind = Expr::Kind::Binary;
        b->text = ",";
        b->line = line;
        b->items.push_back(e);
        b->items.push_back(parse_assign());
        e = b;
    }
    // TJS2 后缀 if：`expr if cond`（krkrz T_IF：先求 cond，真则求 expr 并返回其值，否则返回 void）。
    // 例：`close() if (autoclose > 0);`、`x \= 2 if (align == 0);`。
    if (check(Tok::KwIf)) {
        int line = next().line;
        ExprPtr cond = parse_expr();
        auto t = std::make_shared<Expr>();
        t->kind = Expr::Kind::Ternary;
        t->text = "if";
        t->line = line;
        t->items.push_back(cond);
        t->items.push_back(e);
        auto vd = std::make_shared<Expr>();
        vd->kind = Expr::Kind::Null;
        vd->line = line;
        t->items.push_back(vd);
        return t;
    }
    return e;
}

ExprPtr Parser::parse_assign() {
    ExprPtr lhs = parse_incontextof();
    Tok k = peek().kind;
    if (k == Tok::Swap) {
        int line = peek().line;
        next();
        auto e = std::make_shared<Expr>();
        e->kind = Expr::Kind::Swap;
        e->text = "<->";
        e->line = line;
        e->items.push_back(lhs);
        e->items.push_back(parse_incontextof());
        return e;
    }
    bool is_assign = k == Tok::Assign || k == Tok::PlusAssign || k == Tok::MinusAssign || k == Tok::StarAssign ||
                     k == Tok::SlashAssign || k == Tok::PercentAssign || k == Tok::AmpAssign || k == Tok::PipeAssign ||
                     k == Tok::CaretAssign || k == Tok::ShlAssign || k == Tok::ShrAssign || k == Tok::UShrAssign ||
                     k == Tok::BackslashAssign || k == Tok::LogAndAssign || k == Tok::LogOrAssign;
    if (is_assign) {
        int line = peek().line;
        next();
        auto e = std::make_shared<Expr>();
        e->kind = Expr::Kind::Assign;
        e->text = t_[p_ - 1].text;
        e->line = line;
        e->items.push_back(lhs);
        e->items.push_back(parse_assign());
        return e;
    }
    return lhs;
}

ExprPtr Parser::parse_incontextof() {
    ExprPtr e = parse_ternary();
    while (check(Tok::KwIncontextof)) {
        int line = peek().line;
        next();
        auto b = std::make_shared<Expr>();
        b->kind = Expr::Kind::InContextOf;
        b->text = "incontextof";
        b->line = line;
        b->items.push_back(e);
        b->items.push_back(parse_ternary());
        e = b;
    }
    return e;
}

ExprPtr Parser::parse_ternary() {
    ExprPtr c = parse_binary(1);
    if (check(Tok::Question)) {
        int line = peek().line;
        next();
        auto e = std::make_shared<Expr>();
        e->kind = Expr::Kind::Ternary;
        e->line = line;
        e->items.push_back(c);
        e->items.push_back(parse_assign());
        expect(Tok::Colon, "':'");
        e->items.push_back(parse_assign());
        return e;
    }
    return c;
}

static int bin_prec(Tok k) {
    switch (k) {
        case Tok::PipePipe: return 1;
        case Tok::AmpAmp: return 2;
        case Tok::Pipe: return 3;
        case Tok::Caret: return 4;
        case Tok::Amp: return 5;
        case Tok::Eq: case Tok::Ne: case Tok::StrictEq: case Tok::StrictNe: return 6;
        case Tok::Lt: case Tok::Gt: case Tok::Le: case Tok::Ge: case Tok::KwInstanceof: case Tok::KwIn: return 7;
        case Tok::Shl: case Tok::Shr: case Tok::UShr: return 8;
        case Tok::Plus: case Tok::Minus: return 9;
        case Tok::Star: case Tok::Slash: case Tok::Percent: case Tok::Backslash: return 10;
        default: return 0;
    }
}

ExprPtr Parser::parse_binary(int prec) {
    if (prec > 10) return parse_unary();
    ExprPtr lhs = parse_binary(prec + 1);
    for (;;) {
        int p = bin_prec(peek().kind);
        if (p != prec) break;
        // 调用实参后缀 `expr*`（TJS2 展开语法）：乘号后紧跟 ',' 或 ')' 时不是乘法，留给实参解析器处理
        if (peek().kind == Tok::Star && (peek(1).kind == Tok::Comma || peek(1).kind == Tok::RParen)) break;
        int line = peek().line;
        Token op = next();
        auto e = std::make_shared<Expr>();
        e->kind = (op.kind == Tok::AmpAmp || op.kind == Tok::PipePipe) ? Expr::Kind::Logical : Expr::Kind::Binary;
        e->text = op.text;
        e->line = line;
        e->items.push_back(lhs);
        e->items.push_back(parse_binary(prec + 1));
        lhs = e;
    }
    return lhs;
}

ExprPtr Parser::parse_unary() {
    int line = peek().line;
    Tok k = peek().kind;
    // 类型转换：int expr / real expr / string expr / (int) expr / (real) expr / (string) expr
    if ((k == Tok::Ident && (peek().text == "int" || peek().text == "real" || peek().text == "string")) &&
        !check(Tok::LParen, 1)) {
        // 仅当后跟表达式开头（非运算符/分隔符）时按转换处理，避免把同名变量误判
        Tok nk = peek(1).kind;
        if (nk == Tok::Ident || nk == Tok::IntLit || nk == Tok::RealLit || nk == Tok::StrLit || nk == Tok::LParen ||
            nk == Tok::KwThis || nk == Tok::KwSuper || nk == Tok::KwGlobal || nk == Tok::Bang || nk == Tok::Minus ||
            nk == Tok::Plus || nk == Tok::Tilde) {
            std::string ty = next().text;
            auto e = std::make_shared<Expr>();
            e->kind = Expr::Kind::Cast;
            e->text = ty;
            e->line = line;
            e->items.push_back(parse_unary());
            return e;
        }
    }
    // TJS2 常量内联字面量：`(const)[ ... ]` / `(const)%[ ... ]`（运行期等价于普通内联数组/字典）
    if (k == Tok::LParen && (peek(1).kind == Tok::KwConst || (peek(1).kind == Tok::Ident && peek(1).text == "const")) &&
        peek(2).kind == Tok::RParen) {
        next();
        next();
        next();
        return parse_array_or_dict();
    }
    if (k == Tok::LParen && peek(1).kind == Tok::Ident &&
        (peek(1).text == "int" || peek(1).text == "real" || peek(1).text == "string") && peek(2).kind == Tok::RParen) {
        next();
        std::string ty = next().text;
        next();
        auto e = std::make_shared<Expr>();
        e->kind = Expr::Kind::Cast;
        e->text = ty;
        e->line = line;
        e->items.push_back(parse_unary());
        return e;
    }
    if (k == Tok::Bang || k == Tok::Tilde || k == Tok::Minus || k == Tok::Plus || k == Tok::PlusPlus ||
        k == Tok::MinusMinus || k == Tok::Hash || k == Tok::Dollar || k == Tok::Amp || k == Tok::Star) {
        Token op = next();
        auto e = std::make_shared<Expr>();
        e->kind = Expr::Kind::Unary;
        e->text = op.text;
        e->line = line;
        e->items.push_back(parse_unary());
        return e;
    }
    if (k == Tok::KwTypeof) {
        next();
        auto e = std::make_shared<Expr>();
        e->kind = Expr::Kind::TypeOf;
        e->text = "typeof";
        e->line = line;
        e->items.push_back(parse_unary());
        return e;
    }
    if (k == Tok::KwIsvalid) {
        next();
        auto e = std::make_shared<Expr>();
        e->kind = Expr::Kind::IsValid;
        e->text = "isvalid";
        e->line = line;
        e->items.push_back(parse_unary());
        return e;
    }
    if (k == Tok::KwDelete) {
        next();
        auto e = std::make_shared<Expr>();
        e->kind = Expr::Kind::Delete;
        e->text = "delete";
        e->line = line;
        e->items.push_back(parse_unary());
        return e;
    }
    if (k == Tok::Ellipsis) {
        next();
        auto e = std::make_shared<Expr>();
        e->kind = Expr::Kind::Omit;
        e->text = "...";
        e->line = line;
        return e;
    }
    if (k == Tok::KwInvalidate) {
        next();
        auto e = std::make_shared<Expr>();
        e->kind = Expr::Kind::Unary;
        e->text = "invalidate";
        e->line = line;
        e->items.push_back(parse_unary());
        return e;
    }
    if (k == Tok::KwNew) {
        next();
        auto e = std::make_shared<Expr>();
        e->kind = Expr::Kind::New;
        e->line = line;
        // new 的优先级：new Class(args) —— 先读 callee（postfix 中的成员访问），再可选参数
        ExprPtr callee = parse_primary();
        while (check(Tok::Dot) || check(Tok::LBracket)) {
            if (match(Tok::Dot)) {
                auto m = std::make_shared<Expr>();
                m->kind = Expr::Kind::Member;
                m->line = peek().line;
                m->items.push_back(callee);
                const Token& id = expect_name("成员名");
                m->text = id.text;
                callee = m;
            } else {
                next();
                auto m = std::make_shared<Expr>();
                m->kind = Expr::Kind::Member;
                m->line = peek().line;
                m->text = "";  // 下标访问
                m->items.push_back(callee);
                m->items.push_back(parse_expr());
                expect(Tok::RBracket, "']'");
                callee = m;
            }
        }
        e->items.push_back(callee);
        if (check(Tok::LParen)) {
            next();
            if (!check(Tok::RParen)) {
                for (;;) {
                    if (check(Tok::Comma) || check(Tok::RParen)) {
                        auto vd = std::make_shared<Expr>();
                        vd->kind = Expr::Kind::Null;
                        vd->line = peek().line;
                        e->items.push_back(vd);
                    } else if (check(Tok::Star) && (peek(1).kind == Tok::Comma || peek(1).kind == Tok::RParen)) {
                        // 裸 `*` 实参：展开当前函数的全部实参
                        int ln = peek().line;
                        next();
                        auto se = std::make_shared<Expr>();
                        se->kind = Expr::Kind::Spread;
                        se->text = "*";
                        se->line = ln;
                        e->items.push_back(se);
                    } else {
                        ExprPtr a = parse_assign();
                        if (match(Tok::Star)) {  // 实参展开 arr*
                            auto se = std::make_shared<Expr>();
                            se->kind = Expr::Kind::Spread;
                            se->text = "*";
                            se->line = a ? a->line : peek().line;
                            se->items.push_back(a);
                            a = se;
                        }
                        e->items.push_back(a);
                    }
                    if (!match(Tok::Comma)) break;
                }
            }
            expect(Tok::RParen, "')'");
        }
        return e;
    }
    return parse_postfix();
}

ExprPtr Parser::parse_postfix() {
    ExprPtr e = parse_primary();
    for (;;) {
        int line = peek().line;
        if (check(Tok::LParen)) {
            next();
            auto c = std::make_shared<Expr>();
            c->kind = Expr::Kind::Call;
            c->line = line;
            c->items.push_back(e);
            if (!check(Tok::RParen)) {
                for (;;) {
                    if (check(Tok::Comma) || check(Tok::RParen)) {
                        auto vd = std::make_shared<Expr>();
                        vd->kind = Expr::Kind::Null;
                        vd->line = peek().line;
                        c->items.push_back(vd);
                    } else if (check(Tok::Star) && (peek(1).kind == Tok::Comma || peek(1).kind == Tok::RParen)) {
                        // 裸 `*` 实参：展开当前函数的全部实参
                        int ln = peek().line;
                        next();
                        auto se = std::make_shared<Expr>();
                        se->kind = Expr::Kind::Spread;
                        se->text = "*";
                        se->line = ln;
                        c->items.push_back(se);
                    } else {
                        ExprPtr a = parse_assign();
                        if (match(Tok::Star)) {  // 实参展开 arr*
                            auto se = std::make_shared<Expr>();
                            se->kind = Expr::Kind::Spread;
                            se->text = "*";
                            se->line = a ? a->line : peek().line;
                            se->items.push_back(a);
                            a = se;
                        }
                        c->items.push_back(a);
                    }
                    if (!match(Tok::Comma)) break;
                }
            }
            expect(Tok::RParen, "')'");
            e = c;
        } else if (check(Tok::Dot)) {
            next();
            auto m = std::make_shared<Expr>();
            m->kind = Expr::Kind::Member;
            m->line = line;
            m->items.push_back(e);
            const Token& id = expect_name("成员名");
            m->text = id.text;
            e = m;
        } else if (check(Tok::LBracket)) {
            next();
            auto m = std::make_shared<Expr>();
            m->kind = Expr::Kind::Member;
            m->line = line;
            m->text = "";
            m->items.push_back(e);
            m->items.push_back(parse_expr());
            expect(Tok::RBracket, "']'");
            e = m;
        } else if (check(Tok::PlusPlus) || check(Tok::MinusMinus)) {
            auto p = std::make_shared<Expr>();
            p->kind = Expr::Kind::Postfix;
            p->text = next().text;
            p->line = line;
            p->items.push_back(e);
            e = p;
        } else if (check(Tok::KwIsvalid)) {
            next();
            auto p = std::make_shared<Expr>();
            p->kind = Expr::Kind::IsValid;
            p->text = "isvalid";
            p->line = line;
            p->items.push_back(e);
            e = p;
        } else if (check(Tok::Bang)) {
            // 后缀 !（T_EVAL：强制求值，结果不变）
            next();
            auto p = std::make_shared<Expr>();
            p->kind = Expr::Kind::Eval;
            p->text = "!";
            p->line = line;
            p->items.push_back(e);
            e = p;
        } else {
            break;
        }
    }
    return e;
}

ExprPtr Parser::parse_func_expr() {
    auto e = std::make_shared<Expr>();
    e->kind = Expr::Kind::FuncExpr;
    e->line = peek().line;
    if (check(Tok::LParen)) e->params = parse_params(&e->param_defaults);  // function { } 可省略参数表
    skip_optional_type();
    e->body = parse_block_body();
    return e;
}

ExprPtr Parser::parse_array_or_dict() {
    int line = peek().line;
    if (check(Tok::Percent)) {
        next();
        expect(Tok::LBracket, "'['");
        auto e = std::make_shared<Expr>();
        e->kind = Expr::Kind::DictLit;
        e->line = line;
        if (!check(Tok::RBracket)) {
            for (;;) {
                // TJS2 dic_elm: `expr , expr`（键/值表达式对）或 `symbol : expr`；扩展兼容 `expr => expr`。
                ExprPtr key = parse_assign();
                if (match(Tok::Colon)) {
                    // TJS2：%[ ident: value ] 的标识符键按字面字符串处理
                    if (key->kind == Expr::Kind::Ident) {
                        auto ks = std::make_shared<Expr>();
                        ks->kind = Expr::Kind::StrLit;
                        ks->text = key->text;
                        ks->line = key->line;
                        key = ks;
                    }
                    e->items.push_back(key);
                    e->items.push_back(parse_assign());
                } else if (match(Tok::FatArrow)) {
                    e->items.push_back(key);
                    e->items.push_back(parse_assign());
                } else if (match(Tok::Comma)) {
                    // 键/值对：key_expr , value_expr（key 为求值后的表达式）
                    e->items.push_back(key);
                    e->items.push_back(parse_assign());
                } else {
                    error("字典字面量需要 ','、':' 或 '=>'");
                }
                if (!match(Tok::Comma)) break;
                if (check(Tok::RBracket)) break;
            }
        }
        expect(Tok::RBracket, "']'");
        return e;
    }
    expect(Tok::LBracket, "'['");
    auto e = std::make_shared<Expr>();
    e->kind = Expr::Kind::ArrayLit;
    e->line = line;
    if (!check(Tok::RBracket)) {
        for (;;) {
            if (check(Tok::Comma) || check(Tok::RBracket)) {
                auto vd = std::make_shared<Expr>();
                vd->kind = Expr::Kind::Null;
                vd->line = peek().line;
                e->items.push_back(vd);
            } else {
                e->items.push_back(parse_assign());
            }
            if (!match(Tok::Comma)) break;
            if (check(Tok::RBracket)) break;
        }
    }
    expect(Tok::RBracket, "']'");
    return e;
}

ExprPtr Parser::parse_primary() {
    int line = peek().line;
    const Token& t = peek();
    auto mk = [&](Expr::Kind k) {
        auto e = std::make_shared<Expr>();
        e->kind = k;
        e->line = line;
        return e;
    };
    switch (t.kind) {
        case Tok::IntLit: {
            next();
            auto e = mk(Expr::Kind::IntLit);
            e->num = t.num;
            e->text = t.text;
            return e;
        }
        case Tok::RealLit: {
            next();
            auto e = mk(Expr::Kind::RealLit);
            e->num = t.num;
            e->text = t.text;
            return e;
        }
        case Tok::StrLit: {
            next();
            auto e = mk(Expr::Kind::StrLit);
            e->text = t.text;
            e->interp = t.interp;
            // TJS2 相邻字符串字面量隐式拼接："abc" "def" == "abcdef"
            while (check(Tok::StrLit)) {
                const Token& nt = next();
                e->text += nt.text;
                if (nt.interp) e->interp = true;
            }
            return e;
        }
        case Tok::OctetLit: {
            next();
            auto e = mk(Expr::Kind::OctetLit);
            e->text = t.text;
            return e;
        }
        case Tok::Ident: {
            next();
            auto e = mk(Expr::Kind::Ident);
            e->text = t.text;
            return e;
        }
        case Tok::KwThis: next(); return mk(Expr::Kind::This);
        case Tok::KwSuper: next(); return mk(Expr::Kind::Super);
        case Tok::KwGlobal: next(); return mk(Expr::Kind::Global);
        case Tok::KwTrue: next(); return mk(Expr::Kind::True);
        case Tok::KwFalse: next(); return mk(Expr::Kind::False);
        case Tok::KwNull: next(); return mk(Expr::Kind::Null);
        case Tok::KwVoid: next(); return mk(Expr::Kind::Null);  // void 值
        case Tok::RegexLit: {
            next();
            auto e = mk(Expr::Kind::RegexLit);
            e->text = t.text;
            e->flags = t.flags;
            return e;
        }
        case Tok::Dot: {
            // .name = 当前上下文对象的成员（with / incontextof 的作用对象）
            next();
            auto ctx = mk(Expr::Kind::Context);
            const Token& id = expect_name("成员名");
            auto m = std::make_shared<Expr>();
            m->kind = Expr::Kind::Member;
            m->line = line;
            m->items.push_back(ctx);
            m->text = id.text;
            return m;
        }
        case Tok::LParen: {
            next();
            ExprPtr e = parse_expr();
            expect(Tok::RParen, "')'");
            return e;
        }
        case Tok::LBracket:
        case Tok::Percent: return parse_array_or_dict();
        case Tok::KwFunction: {
            next();
            return parse_func_expr();
        }
        default:
            error("无法识别的表达式");
    }
}

Script parse_script(const std::string& utf8_src) {
    Lexer lx(utf8_src);
    Parser ps(lx.tokenize());
    return ps.parse();
}

ExprPtr Parser::parse_single_expr() {
    ExprPtr e = parse_expr();
    if (!check(Tok::End)) error("表达式后有多余内容");
    return e;
}

ExprPtr parse_expression(const std::string& utf8_src) {
    Lexer lx(utf8_src);
    Parser ps(lx.tokenize());
    return ps.parse_single_expr();
}

// ---------------------------------------------------------------- AST 转储 / 统计

namespace {
const char* expr_kind_name(Expr::Kind k) {
    switch (k) {
        case Expr::Kind::IntLit: return "Int";
        case Expr::Kind::RealLit: return "Real";
        case Expr::Kind::StrLit: return "Str";
        case Expr::Kind::OctetLit: return "Octet";
        case Expr::Kind::Ident: return "Ident";
        case Expr::Kind::This: return "this";
        case Expr::Kind::Super: return "super";
        case Expr::Kind::Global: return "global";
        case Expr::Kind::True: return "true";
        case Expr::Kind::False: return "false";
        case Expr::Kind::Null: return "null";
        case Expr::Kind::ArrayLit: return "Array";
        case Expr::Kind::DictLit: return "Dict";
        case Expr::Kind::FuncExpr: return "FuncExpr";
        case Expr::Kind::Unary: return "Unary";
        case Expr::Kind::Postfix: return "Postfix";
        case Expr::Kind::Binary: return "Binary";
        case Expr::Kind::Logical: return "Logical";
        case Expr::Kind::Assign: return "Assign";
        case Expr::Kind::Ternary: return "Ternary";
        case Expr::Kind::Call: return "Call";
        case Expr::Kind::Member: return "Member";
        case Expr::Kind::New: return "New";
        case Expr::Kind::InContextOf: return "InContextOf";
        case Expr::Kind::Delete: return "delete";
        case Expr::Kind::IsValid: return "isvalid";
        case Expr::Kind::TypeOf: return "typeof";
        case Expr::Kind::Omit: return "...";
        case Expr::Kind::Context: return ".";
        case Expr::Kind::RegexLit: return "Regex";
        case Expr::Kind::Swap: return "Swap";
        case Expr::Kind::Eval: return "Eval";
        case Expr::Kind::Cast: return "Cast";
        case Expr::Kind::Spread: return "Spread";
    }
    return "?";
}

void dump_expr(const ExprPtr& e, std::ostream& os, int ind);
void dump_body(const std::vector<StmtPtr>& body, std::ostream& os, int ind);

void dump_stmt(const StmtPtr& s, std::ostream& os, int ind) {
    std::string pad((size_t)ind * 2, ' ');
    switch (s->kind) {
        case Stmt::Kind::Block:
            os << pad << "Block\n";
            dump_body(s->body, os, ind + 1);
            break;
        case Stmt::Kind::VarDecl:
            for (const auto& d : s->decls) {
                os << pad << "Var " << d.first;
                if (d.second) {
                    os << " =\n";
                    dump_expr(d.second, os, ind + 1);
                } else {
                    os << "\n";
                }
            }
            break;
        case Stmt::Kind::Expr:
            os << pad << "ExprStmt\n";
            dump_expr(s->expr, os, ind + 1);
            break;
        case Stmt::Kind::If:
            os << pad << "If\n";
            dump_expr(s->expr, os, ind + 1);
            dump_body(s->body, os, ind + 1);
            if (!s->body2.empty()) {
                os << pad << "Else\n";
                dump_body(s->body2, os, ind + 1);
            }
            break;
        case Stmt::Kind::While:
            os << pad << "While\n";
            dump_expr(s->expr, os, ind + 1);
            dump_body(s->body, os, ind + 1);
            break;
        case Stmt::Kind::DoWhile:
            os << pad << "DoWhile\n";
            dump_body(s->body, os, ind + 1);
            dump_expr(s->expr, os, ind + 1);
            break;
        case Stmt::Kind::For:
            os << pad << "For\n";
            if (!s->body.empty()) dump_stmt(s->body[0], os, ind + 1);
            if (s->expr) dump_expr(s->expr, os, ind + 1);
            if (s->expr2) dump_expr(s->expr2, os, ind + 1);
            if (s->expr3) dump_expr(s->expr3, os, ind + 1);
            if (s->body.size() > 1) dump_stmt(s->body[1], os, ind + 1);
            break;
        case Stmt::Kind::ForIn:
            os << pad << "ForIn " << s->name << "\n";
            dump_expr(s->expr, os, ind + 1);
            dump_body(s->body, os, ind + 1);
            break;
        case Stmt::Kind::Switch:
            os << pad << "Switch\n";
            dump_expr(s->expr, os, ind + 1);
            for (const auto& c : s->cases) {
                os << pad << "  " << (c.is_default ? "default:" : "case:") << "\n";
                if (c.value) dump_expr(c.value, os, ind + 2);
                for (const auto& st : c.stmts) dump_stmt(st, os, ind + 2);
            }
            break;
        case Stmt::Kind::Break: os << pad << "Break\n"; break;
        case Stmt::Kind::Continue: os << pad << "Continue\n"; break;
        case Stmt::Kind::Return:
            os << pad << "Return\n";
            if (s->expr) dump_expr(s->expr, os, ind + 1);
            break;
        case Stmt::Kind::Throw:
            os << pad << "Throw\n";
            dump_expr(s->expr, os, ind + 1);
            break;
        case Stmt::Kind::Try:
            os << pad << "Try\n";
            dump_body(s->body, os, ind + 1);
            if (!s->body3.empty()) {
                os << pad << "Catch " << s->name << "\n";
                dump_body(s->body3, os, ind + 1);
            }
            if (!s->body2.empty()) {
                os << pad << "Finally\n";
                dump_body(s->body2, os, ind + 1);
            }
            break;
        case Stmt::Kind::FuncDecl:
            os << pad << "FuncDecl " << s->name << "(";
            for (size_t i = 0; i < s->params.size(); ++i) os << (i ? "," : "") << s->params[i];
            os << ")\n";
            dump_body(s->body, os, ind + 1);
            break;
        case Stmt::Kind::ClassDecl:
            os << pad << "Class " << s->name;
            if (s->base) {
                os << " extends\n";
                dump_expr(s->base, os, ind + 1);
            } else {
                os << "\n";
            }
            for (const auto& m : s->members) {
                os << pad << "  " << (m.is_static ? "static " : "") << "member ";
                if (m.kind == ClassMember::Kind::Var) os << "var ";
                else if (m.kind == ClassMember::Kind::Function) os << "func ";
                else os << "prop ";
                os << m.name << "\n";
                if (m.init) dump_expr(m.init, os, ind + 2);
                for (const auto& st : m.body) dump_stmt(st, os, ind + 2);
                for (const auto& st : m.getter_body) dump_stmt(st, os, ind + 2);
                for (const auto& st : m.setter_body) dump_stmt(st, os, ind + 2);
            }
            break;
        case Stmt::Kind::PropertyDecl:
            os << pad << "Property " << s->name << "\n";
            for (const auto& m : s->members) {
                if (m.init) dump_expr(m.init, os, ind + 1);
                for (const auto& st : m.getter_body) dump_stmt(st, os, ind + 1);
                for (const auto& st : m.setter_body) dump_stmt(st, os, ind + 1);
            }
            break;
        case Stmt::Kind::Empty: break;
        case Stmt::Kind::With:
            os << pad << "With\n";
            dump_expr(s->expr, os, ind + 1);
            dump_body(s->body, os, ind + 1);
            break;
    }
}

void dump_body(const std::vector<StmtPtr>& body, std::ostream& os, int ind) {
    for (const auto& s : body) dump_stmt(s, os, ind);
}

void dump_expr(const ExprPtr& e, std::ostream& os, int ind) {
    if (!e) return;
    std::string pad((size_t)ind * 2, ' ');
    os << pad << expr_kind_name(e->kind);
    if (!e->text.empty() && e->kind != Expr::Kind::StrLit) os << " '" << e->text << "'";
    if (e->kind == Expr::Kind::IntLit || e->kind == Expr::Kind::RealLit) os << " " << e->text;
    if (e->kind == Expr::Kind::StrLit) os << " \"" << e->text << "\"";
    if (e->kind == Expr::Kind::FuncExpr) {
        os << "(";
        for (size_t i = 0; i < e->params.size(); ++i) os << (i ? "," : "") << e->params[i];
        os << ")";
    }
    os << "\n";
    for (const auto& it : e->items) dump_expr(it, os, ind + 1);
    for (const auto& s : e->body) dump_stmt(s, os, ind + 1);
}

size_t count_expr(const ExprPtr& e);
size_t count_body(const std::vector<StmtPtr>& body);

size_t count_stmt(const StmtPtr& s) {
    if (!s) return 0;
    size_t n = 1;
    n += count_body(s->body) + count_body(s->body2) + count_body(s->body3);
    n += count_expr(s->expr) + count_expr(s->expr2) + count_expr(s->expr3) + count_expr(s->base);
    for (const auto& b : s->bases) n += count_expr(b);
    for (const auto& d : s->decls) n += count_expr(d.second);
    for (const auto& m : s->members) {
        n += 1 + count_expr(m.init) + count_body(m.body) + count_body(m.getter_body) + count_body(m.setter_body);
    }
    for (const auto& c : s->cases) {
        n += 1 + count_expr(c.value);
        for (const auto& st : c.stmts) n += count_stmt(st);
    }
    return n;
}

size_t count_body(const std::vector<StmtPtr>& body) {
    size_t n = 0;
    for (const auto& s : body) n += count_stmt(s);
    return n;
}

size_t count_expr(const ExprPtr& e) {
    if (!e) return 0;
    size_t n = 1;
    for (const auto& it : e->items) n += count_expr(it);
    n += count_body(e->body);
    return n;
}

}  // namespace

std::string dump_ast(const Script& s) {
    std::ostringstream os;
    dump_body(s.body, os, 0);
    return os.str();
}

size_t count_nodes(const Script& s) {
    return count_body(s.body);
}

}  // namespace tjs2
}  // namespace vgemu
