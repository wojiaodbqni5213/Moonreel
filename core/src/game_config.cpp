// VGEmu core — per-game 配置 vgemu_config.json 解析与严格文本设置（详见 game_config.h）
#include "vgemu/game_config.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "vgemu/fsutil.h"

namespace vgemu {
namespace {

// ---------- 极简严格 JSON（RFC 8259 子集，含 \uXXXX 代理对；深度 ≤ 64）----------
struct JsonValue {
    enum Type { Null, Bool, Number, String, Array, Object } type = Null;
    std::string str;
    bool boolean = false;
    std::vector<JsonValue> arr;
    std::vector<std::pair<std::string, JsonValue>> obj;

    const JsonValue* find(const std::string& key) const {
        const JsonValue* found = nullptr;
        for (const auto& kv : obj) if (kv.first == key) found = &kv.second;  // last wins
        return found;
    }
};

void append_utf8_cp(std::string& s, uint32_t cp) {
    if (cp < 0x80) s.push_back((char)cp);
    else if (cp < 0x800) {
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
}

class JsonParser {
public:
    explicit JsonParser(const std::string& text) : s_(text) {}
    bool parse(JsonValue& out, std::string& err) {
        if (s_.size() >= 3 && (unsigned char)s_[0] == 0xEF && (unsigned char)s_[1] == 0xBB && (unsigned char)s_[2] == 0xBF) pos_ = 3;
        skip_ws();
        if (!parse_value(out, 0, err)) return false;
        skip_ws();
        if (pos_ != s_.size()) { err = at("unexpected trailing content after JSON value"); return false; }
        return true;
    }

private:
    std::string at(const std::string& msg) const { return "vgemu_config.json: " + msg + " at byte " + std::to_string(pos_); }
    void skip_ws() {
        while (pos_ < s_.size()) {
            char c = s_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++pos_;
            else break;
        }
    }
    bool parse_value(JsonValue& out, int depth, std::string& err) {
        if (depth > 64) { err = at("JSON nesting exceeds 64 levels"); return false; }
        if (pos_ >= s_.size()) { err = at("unexpected end of JSON"); return false; }
        char c = s_[pos_];
        switch (c) {
        case '{': return parse_object(out, depth, err);
        case '[': return parse_array(out, depth, err);
        case '"': out.type = JsonValue::String; return parse_string(out.str, err);
        case 't': return parse_literal("true", out, true, err);
        case 'f': return parse_literal("false", out, false, err);
        case 'n': return parse_null(out, err);
        default:
            if (c == '-' || (c >= '0' && c <= '9')) return parse_number(out, err);
            err = at("unexpected character in JSON");
            return false;
        }
    }
    bool parse_literal(const char* lit, JsonValue& out, bool value, std::string& err) {
        size_t n = std::strlen(lit);
        if (s_.compare(pos_, n, lit) != 0) { err = at("invalid JSON literal"); return false; }
        pos_ += n;
        out.type = JsonValue::Bool;
        out.boolean = value;
        return true;
    }
    bool parse_null(JsonValue& out, std::string& err) {
        if (s_.compare(pos_, 4, "null") != 0) { err = at("invalid JSON literal"); return false; }
        pos_ += 4;
        out.type = JsonValue::Null;
        return true;
    }
    bool parse_number(JsonValue& out, std::string& err) {
        size_t start = pos_;
        if (s_[pos_] == '-') ++pos_;
        if (pos_ >= s_.size()) { err = at("invalid JSON number"); return false; }
        if (s_[pos_] == '0') ++pos_;
        else if (s_[pos_] >= '1' && s_[pos_] <= '9') { while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_; }
        else { err = at("invalid JSON number"); return false; }
        if (pos_ < s_.size() && s_[pos_] == '.') {
            ++pos_;
            if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') { err = at("invalid JSON number fraction"); return false; }
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') { err = at("invalid JSON number exponent"); return false; }
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        }
        out.type = JsonValue::Number;
        out.str = s_.substr(start, pos_ - start);
        return true;
    }
    bool hex4(uint32_t& out, std::string& err) {
        if (pos_ + 4 > s_.size()) { err = at("truncated \\u escape"); return false; }
        out = 0;
        for (int i = 0; i < 4; ++i) {
            char c = s_[pos_ + (size_t)i];
            uint32_t v;
            if (c >= '0' && c <= '9') v = (uint32_t)(c - '0');
            else if (c >= 'a' && c <= 'f') v = (uint32_t)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v = (uint32_t)(c - 'A' + 10);
            else { err = at("invalid hex digit in \\u escape"); return false; }
            out = (out << 4) | v;
        }
        pos_ += 4;
        return true;
    }
    bool parse_string(std::string& out, std::string& err) {
        out.clear();
        if (pos_ >= s_.size() || s_[pos_] != '"') { err = at("expected string"); return false; }
        ++pos_;
        while (pos_ < s_.size()) {
            unsigned char c = (unsigned char)s_[pos_++];
            if (c == '"') return true;
            if (c < 0x20) { err = at("unescaped control character in JSON string"); return false; }
            if (c != '\\') { out.push_back((char)c); continue; }
            if (pos_ >= s_.size()) { err = at("truncated escape in JSON string"); return false; }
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
                uint32_t cp = 0;
                if (!hex4(cp, err)) return false;
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    if (pos_ + 2 > s_.size() || s_[pos_] != '\\' || s_[pos_ + 1] != 'u') { err = at("unpaired high surrogate in JSON string"); return false; }
                    pos_ += 2;
                    uint32_t lo = 0;
                    if (!hex4(lo, err)) return false;
                    if (lo < 0xDC00 || lo > 0xDFFF) { err = at("invalid low surrogate in JSON string"); return false; }
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    err = at("unpaired low surrogate in JSON string");
                    return false;
                }
                append_utf8_cp(out, cp);
                break;
            }
            default: err = at("invalid escape in JSON string"); return false;
            }
        }
        err = at("unterminated JSON string");
        return false;
    }
    bool parse_array(JsonValue& out, int depth, std::string& err) {
        out.type = JsonValue::Array;
        ++pos_;
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == ']') { ++pos_; return true; }
        for (;;) {
            skip_ws();
            JsonValue v;
            if (!parse_value(v, depth + 1, err)) return false;
            out.arr.push_back(std::move(v));
            skip_ws();
            if (pos_ >= s_.size()) { err = at("unterminated JSON array"); return false; }
            if (s_[pos_] == ',') { ++pos_; continue; }
            if (s_[pos_] == ']') { ++pos_; return true; }
            err = at("expected ',' or ']' in JSON array");
            return false;
        }
    }
    bool parse_object(JsonValue& out, int depth, std::string& err) {
        out.type = JsonValue::Object;
        ++pos_;
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == '}') { ++pos_; return true; }
        for (;;) {
            skip_ws();
            std::string key;
            if (!parse_string(key, err)) return false;
            skip_ws();
            if (pos_ >= s_.size() || s_[pos_] != ':') { err = at("expected ':' after JSON object key"); return false; }
            ++pos_;
            skip_ws();
            JsonValue v;
            if (!parse_value(v, depth + 1, err)) return false;
            out.obj.emplace_back(std::move(key), std::move(v));
            skip_ws();
            if (pos_ >= s_.size()) { err = at("unterminated JSON object"); return false; }
            if (s_[pos_] == ',') { ++pos_; continue; }
            if (s_[pos_] == '}') { ++pos_; return true; }
            err = at("expected ',' or '}' in JSON object");
            return false;
        }
    }

    const std::string& s_;
    size_t pos_ = 0;
};

std::string normalize_rel_path(const std::string& in, bool& ok) {
    ok = false;
    if (in.empty()) { ok = true; return {}; }
    if (in[0] == '/' || in[0] == '\\') return {};
    if (in.size() > 1 && in[1] == ':') return {};
    std::string out;
    std::string part;
    auto flush = [&]() -> bool {
        if (part.empty() || part == ".") { part.clear(); return true; }
        if (part == "..") return false;
        for (unsigned char c : part) if (c < 0x20 || c == 0x7F || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') return false;
        if (!out.empty()) out.push_back('/');
        out += part;
        part.clear();
        return true;
    };
    for (char c : in) {
        if (c == '/' || c == '\\') { if (!flush()) return {}; }
        else part.push_back(c);
    }
    if (!flush() || out.empty()) return {};
    ok = true;
    return out;
}

}  // namespace

bool is_supported_font_file(const std::string& path, std::string* err) {
    std::FILE* fp = open_file_utf8(path, "rb");
    if (!fp) { if (err) *err = "cannot open font file: " + path; return false; }
    unsigned char magic[4] = {0, 0, 0, 0};
    size_t got = std::fread(magic, 1, 4, fp);
    std::fclose(fp);
    if (got != 4) { if (err) *err = "font file is too small: " + path; return false; }
    const bool ok = (magic[0] == 0x00 && magic[1] == 0x01 && magic[2] == 0x00 && magic[3] == 0x00) ||  // TrueType
                    (magic[0] == 'O' && magic[1] == 'T' && magic[2] == 'T' && magic[3] == 'O') ||       // CFF OpenType
                    (magic[0] == 't' && magic[1] == 't' && magic[2] == 'c' && magic[3] == 'f') ||       // TrueType collection
                    (magic[0] == 't' && magic[1] == 'r' && magic[2] == 'u' && magic[3] == 'e') ||       // Apple TrueType
                    (magic[0] == 't' && magic[1] == 'y' && magic[2] == 'p' && magic[3] == '1');         // PostScript Type 1 sfnt
    if (!ok) { if (err) *err = "file does not start with a supported TTF/OTF/TTC font signature: " + path; return false; }
    if (err) err->clear();
    return true;
}

bool parse_vgemu_config_json(const std::string& json, const std::string& game_root, VgemuConfig& out) {
    out = VgemuConfig();
    out.present = true;
    out.path = "<memory>";
    auto fail = [&out](const std::string& msg) { out.valid = false; out.error = msg; return false; };
    if (json.size() > kVgemuConfigMaxBytes) return fail("vgemu_config.json exceeds 1 MiB limit (" + std::to_string(json.size()) + " bytes)");
    JsonValue root;
    std::string perr;
    JsonParser parser(json);
    if (!parser.parse(root, perr)) return fail(perr);
    if (root.type != JsonValue::Object) return fail("vgemu_config.json: top-level JSON value must be an object");
    const JsonValue* text = root.find("text");
    if (!text || text->type == JsonValue::Null) { out.valid = true; return true; }
    if (text->type != JsonValue::Object) return fail("vgemu_config.json: \"text\" must be an object");
    if (const JsonValue* enc = text->find("encoding")) {
        if (enc->type == JsonValue::Null) { /* treat as inherit */ }
        else if (enc->type != JsonValue::String) return fail("vgemu_config.json: \"text.encoding\" must be a string");
        else {
            TextEncoding parsed = TextEncoding::Unknown;
            if (!text_encoding_from_name(enc->str, parsed))
                return fail("vgemu_config.json: unknown \"text.encoding\" value \"" + enc->str +
                            "\" (accepted: auto, UTF-8, UTF-16LE, UTF-16BE, GBK, GB18030, CP932, BIG5)");
            out.text.encoding = parsed;
            out.text.encoding_name = parsed == TextEncoding::Unknown ? std::string() : std::string(text_encoding_canonical_name(parsed));
            out.text.has_encoding = parsed != TextEncoding::Unknown;
        }
    }
    if (const JsonValue* ff = text->find("font_file")) {
        if (ff->type == JsonValue::Null) { /* inherit */ }
        else if (ff->type != JsonValue::String) return fail("vgemu_config.json: \"text.font_file\" must be a string");
        else if (!ff->str.empty()) {
            bool ok = false;
            std::string rel = normalize_rel_path(ff->str, ok);
            if (!ok) return fail("vgemu_config.json: \"text.font_file\" must be a relative path inside the game directory: \"" + ff->str + "\"");
            out.text.font_file = rel;
            out.text.has_font_file = true;
            if (!game_root.empty()) {
                std::string full = game_root;
                if (!full.empty() && full.back() != '/' && full.back() != '\\') full.push_back('/');
                full += rel;
                uint64_t sz = 0;
                if (!file_size_utf8(full, sz)) return fail("vgemu_config.json: font_file not found in game directory: \"" + rel + "\"");
                if (sz == 0 || sz > kVgemuFontMaxBytes)
                    return fail("vgemu_config.json: font_file size out of range (1 B..32 MiB): \"" + rel + "\" (" + std::to_string(sz) + " bytes)");
                std::string ferr;
                if (!is_supported_font_file(full, &ferr)) return fail("vgemu_config.json: invalid font_file \"" + rel + "\": " + ferr);
            }
        }
    }
    out.valid = true;
    return true;
}

bool load_vgemu_config(const std::string& game_root, VgemuConfig& out) {
    out = VgemuConfig();
    if (game_root.empty()) return true;
    std::string path = game_root;
    if (path.back() != '/' && path.back() != '\\') path.push_back('/');
    path += "vgemu_config.json";
    out.path = path;
    if (!path_exists_utf8(path)) { out.present = false; out.valid = true; return true; }
    out.present = true;
    std::vector<uint8_t> bytes;
    if (!read_file_utf8(path, bytes)) {
        out.valid = false;
        out.error = "vgemu_config.json: cannot read file: " + path;
        return false;
    }
    if (bytes.size() > kVgemuConfigMaxBytes) {
        out.valid = false;
        out.error = "vgemu_config.json exceeds 1 MiB limit (" + std::to_string(bytes.size()) + " bytes)";
        return false;
    }
    VgemuConfig parsed;
    std::string json((const char*)bytes.data(), bytes.size());
    if (!parse_vgemu_config_json(json, game_root, parsed)) {
        out.valid = false;
        out.error = parsed.error;
        return false;
    }
    parsed.path = path;
    out = std::move(parsed);
    return true;
}

TextEncoding game_config_preferred_encoding(const VgemuConfig& cfg) {
    if (!cfg.valid || !cfg.text.has_encoding) return TextEncoding::Unknown;
    return cfg.text.encoding;
}

bool game_config_decode_text(const VgemuConfig& cfg, const uint8_t* bytes, size_t size,
                             std::string& out_utf8, TextEncoding* used, std::string* err) {
    if (!cfg.valid) {
        out_utf8.clear();
        if (used) *used = TextEncoding::Unknown;
        if (err) *err = cfg.error.empty() ? std::string("invalid vgemu_config.json") : cfg.error;
        return false;
    }
    return decode_text_auto_strict(bytes, size, game_config_preferred_encoding(cfg), out_utf8, used, err);
}

bool game_config_resolve_font(const VgemuConfig& cfg, const std::string& game_root, std::string& out_path, std::string* err) {
    out_path.clear();
    if (!cfg.valid) { if (err) *err = cfg.error; return false; }
    if (!cfg.text.has_font_file || cfg.text.font_file.empty()) { if (err) *err = "no font_file configured"; return false; }
    if (game_root.empty()) { if (err) *err = "game root is empty"; return false; }
    std::string full = game_root;
    if (full.back() != '/' && full.back() != '\\') full.push_back('/');
    full += cfg.text.font_file;
    uint64_t sz = 0;
    if (!file_size_utf8(full, sz)) { if (err) *err = "font_file not found: " + cfg.text.font_file; return false; }
    if (sz == 0 || sz > kVgemuFontMaxBytes) { if (err) *err = "font_file size out of range: " + cfg.text.font_file; return false; }
    std::string ferr;
    if (!is_supported_font_file(full, &ferr)) { if (err) *err = ferr; return false; }
    out_path = full;
    if (err) err->clear();
    return true;
}

}  // namespace vgemu
