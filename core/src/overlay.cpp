// VGEmu core — read-only layered VFS, private writes, coverage audit, text decoding
#include "vgemu/overlay.h"

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <climits>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <unordered_map>
#include <utility>

#include "vgemu/fsutil.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <iconv.h>
#endif

namespace vgemu {
namespace {

std::string normalize_path(const std::string& path) {
    if (path.empty() || path[0] == '/' || path[0] == '\\' || (path.size() > 1 && path[1] == ':')) return {};
    std::string out;
    out.reserve(path.size());
    std::string part;
    auto flush = [&]() -> bool {
        if (part.empty() || part == ".") { part.clear(); return true; }
        if (part == "..") return false;
        if (!out.empty()) out.push_back('/');
        for (unsigned char c : part) out.push_back((char)(c < 0x80 ? std::tolower(c) : c));
        part.clear();
        return true;
    };
    for (char c : path) {
        if (c == '\0') return {};
        if (c == '/' || c == '\\') {
            if (!flush()) return {};
        } else {
            part.push_back(c);
        }
    }
    if (!flush() || out.empty() || out[0] == '/' || out.find(':') != std::string::npos) return {};
    return out;
}

std::string json_escape(const std::string& s) {
    std::string o;
    for (unsigned char c : s) {
        switch (c) {
        case '"': o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\b': o += "\\b"; break;
        case '\f': o += "\\f"; break;
        case '\n': o += "\\n"; break;
        case '\r': o += "\\r"; break;
        case '\t': o += "\\t"; break;
        default:
            if (c < 0x20) {
                static const char* h = "0123456789abcdef";
                o += "\\u00"; o.push_back(h[c >> 4]); o.push_back(h[c & 15]);
            } else o.push_back((char)c);
        }
    }
    return o;
}

bool valid_utf8(const uint8_t* p, size_t n) {
    size_t i = 0;
    while (i < n) {
        uint8_t a = p[i++];
        if (a < 0x80) continue;
        uint32_t cp = 0;
        size_t more = 0;
        if (a >= 0xC2 && a <= 0xDF) { cp = a & 0x1F; more = 1; }
        else if (a >= 0xE0 && a <= 0xEF) { cp = a & 0x0F; more = 2; }
        else if (a >= 0xF0 && a <= 0xF4) { cp = a & 0x07; more = 3; }
        else return false;
        if (i + more > n) return false;
        for (size_t k = 0; k < more; ++k) {
            uint8_t b = p[i++];
            if ((b & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (b & 0x3F);
        }
        if ((more == 2 && cp < 0x800) || (more == 3 && cp < 0x10000) ||
            (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) return false;
    }
    return true;
}

void append_utf8(std::string& s, uint32_t cp) {
    if (cp < 0x80) s.push_back((char)cp);
    else if (cp < 0x800) {
        s.push_back((char)(0xC0 | (cp >> 6))); s.push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        s.push_back((char)(0xE0 | (cp >> 12))); s.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        s.push_back((char)(0x80 | (cp & 0x3F)));
    } else {
        s.push_back((char)(0xF0 | (cp >> 18))); s.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
        s.push_back((char)(0x80 | ((cp >> 6) & 0x3F))); s.push_back((char)(0x80 | (cp & 0x3F)));
    }
}

std::string decode_utf16(const uint8_t* bytes, size_t size, bool little) {
    std::string out;
    size_t end = size & ~(size_t)1;
    for (size_t i = 0; i < end; i += 2) {
        uint32_t cp = little ? (uint32_t)bytes[i] | ((uint32_t)bytes[i + 1] << 8)
                             : ((uint32_t)bytes[i] << 8) | bytes[i + 1];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 3 < end) {
            uint32_t lo = little ? (uint32_t)bytes[i + 2] | ((uint32_t)bytes[i + 3] << 8)
                                 : ((uint32_t)bytes[i + 2] << 8) | bytes[i + 3];
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + lo - 0xDC00;
                i += 2;
            } else cp = 0xFFFD;
        } else if (cp >= 0xD800 && cp <= 0xDFFF) cp = 0xFFFD;
        append_utf8(out, cp);
    }
    if (size & 1) append_utf8(out, 0xFFFD);
    return out;
}

bool decode_codepage(const uint8_t* bytes, size_t size, TextEncoding enc, std::string& out) {
#ifdef _WIN32
    UINT cp = enc == TextEncoding::Gbk ? 936u : enc == TextEncoding::Cp932 ? 932u
             : enc == TextEncoding::Gb18030 ? 54936u : 950u;
    if (size > (size_t)INT_MAX) return false;
    int wide_len = MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, (const char*)bytes, (int)size, nullptr, 0);
    if (wide_len <= 0 && size) return false;
    std::wstring wide((size_t)wide_len, L'\0');
    if (wide_len && MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, (const char*)bytes, (int)size, wide.data(), wide_len) != wide_len) return false;
    int utf8_len = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), wide_len, nullptr, 0, nullptr, nullptr);
    if (utf8_len < 0) return false;
    out.resize((size_t)utf8_len);
    if (utf8_len && WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), wide_len, out.data(), utf8_len, nullptr, nullptr) != utf8_len) return false;
    return true;
#else
    const char* name = enc == TextEncoding::Gbk ? "GBK" : enc == TextEncoding::Cp932 ? "CP932"
                     : enc == TextEncoding::Gb18030 ? "GB18030" : "BIG5";
    iconv_t cd = iconv_open("UTF-8", name);
    if (cd == (iconv_t)-1) return false;
    size_t cap = size * 4 + 16;
    out.assign(cap, '\0');
    char* in = (char*)const_cast<uint8_t*>(bytes);
    size_t inleft = size;
    char* dest = out.data();
    size_t outleft = out.size();
    errno = 0;
    size_t rc = iconv(cd, &in, &inleft, &dest, &outleft);
    iconv_close(cd);
    if (rc == (size_t)-1 || inleft != 0) { out.clear(); return false; }
    out.resize(out.size() - outleft);
    return true;
#endif
}

struct Candidate { TextEncoding enc; std::string text; int score; };
int encoding_score(const std::string& utf8, TextEncoding enc) {
    int score = 0;
    const auto* p = (const uint8_t*)utf8.data();
    for (size_t i = 0; i < utf8.size();) {
        uint32_t cp;
        uint8_t a = p[i++];
        if (a < 0x80) { if (a < 0x20 && a != '\n' && a != '\r' && a != '\t') score -= 5; continue; }
        if ((a & 0xE0) == 0xC0) { cp = a & 0x1F; cp = (cp << 6) | (p[i++] & 0x3F); }
        else if ((a & 0xF0) == 0xE0) { cp = a & 0x0F; cp = (cp << 6) | (p[i++] & 0x3F); cp = (cp << 6) | (p[i++] & 0x3F); }
        else { cp = a & 0x07; cp = (cp << 6) | (p[i++] & 0x3F); cp = (cp << 6) | (p[i++] & 0x3F); cp = (cp << 6) | (p[i++] & 0x3F); }
        if (cp >= 0x3040 && cp <= 0x30FF) score += enc == TextEncoding::Cp932 ? 5 : -1;
        else if (cp >= 0x4E00 && cp <= 0x9FFF) score += enc == TextEncoding::Gbk ? 3 : enc == TextEncoding::Big5 ? 2 : 1;
        else if (cp >= 0xFF61 && cp <= 0xFF9F) score += enc == TextEncoding::Cp932 ? 1 : -1;
        else if ((cp >= 0x2000 && cp <= 0x206F) || (cp >= 0x3000 && cp <= 0x303F)) score += 1;
    }
    return score;
}

std::string hex_bytes(const std::string& s) {
    static const char* h = "0123456789abcdef";
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) { out.push_back(h[c >> 4]); out.push_back(h[c & 15]); }
    return out;
}

bool from_hex(const std::string& s, std::string& out) {
    if (s.size() % 2) return false;
    auto digit = [](char c) { if (c >= '0' && c <= '9') return c - '0'; if (c >= 'a' && c <= 'f') return c - 'a' + 10; return -1; };
    out.clear();
    for (size_t i = 0; i < s.size(); i += 2) {
        int a = digit(s[i]), b = digit(s[i + 1]); if (a < 0 || b < 0) return false;
        out.push_back((char)((a << 4) | b));
    }
    return true;
}

} // namespace

const char* text_encoding_name(TextEncoding e) {
    switch (e) {
    case TextEncoding::Utf8: return "UTF-8";
    case TextEncoding::Utf16LE: return "UTF-16LE";
    case TextEncoding::Utf16BE: return "UTF-16BE";
    case TextEncoding::Gbk: return "GBK";
    case TextEncoding::Cp932: return "CP932";
    case TextEncoding::Big5: return "Big5";
    case TextEncoding::Gb18030: return "GB18030";
    default: return "unknown";
    }
}

TextEncoding detect_text_encoding(const uint8_t* p, size_t n, TextEncoding fallback) {
    if (!p && n) return TextEncoding::Unknown;
    if (n >= 3 && p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF) return TextEncoding::Utf8;
    if (n >= 2 && p[0] == 0xFF && p[1] == 0xFE) return TextEncoding::Utf16LE;
    if (n >= 2 && p[0] == 0xFE && p[1] == 0xFF) return TextEncoding::Utf16BE;
    if (n >= 4) {
        size_t even0 = 0, odd0 = 0;
        for (size_t i = 0; i < n; ++i) if (p[i] == 0) (i & 1 ? odd0 : even0)++;
        if (odd0 * 3 > n / 2 && even0 * 8 < n / 2) return TextEncoding::Utf16LE;
        if (even0 * 3 > n / 2 && odd0 * 8 < n / 2) return TextEncoding::Utf16BE;
    }
    if (valid_utf8(p, n)) return TextEncoding::Utf8;
    Candidate candidates[3];
    size_t count = 0;
    for (TextEncoding e : {TextEncoding::Cp932, TextEncoding::Gbk, TextEncoding::Big5}) {
        std::string decoded;
        if (decode_codepage(p, n, e, decoded)) candidates[count++] = {e, std::move(decoded), 0};
    }
    if (!count) return fallback;
    for (size_t i = 0; i < count; ++i) candidates[i].score = encoding_score(candidates[i].text, candidates[i].enc);
    if (fallback != TextEncoding::Unknown) {
        for (size_t i = 0; i < count; ++i) if (candidates[i].enc == fallback) return fallback;
    }
    auto best = std::max_element(candidates, candidates + count, [](const Candidate& a, const Candidate& b) { return a.score < b.score; });
    // Ambiguous CJK-only strings default to GBK; callers may pass the engine/game's preferred encoding.
    if (count > 1 && best->score == 0) {
        for (size_t i = 0; i < count; ++i) if (candidates[i].enc == TextEncoding::Gbk) return TextEncoding::Gbk;
    }
    return best->enc;
}

std::string decode_text_to_utf8(const uint8_t* bytes, size_t size, TextEncoding* used, TextEncoding fallback) {
    TextEncoding e = detect_text_encoding(bytes, size, fallback);
    if (used) *used = e;
    if (!bytes && size) return {};
    if (e == TextEncoding::Utf8) {
        size_t start = size >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF ? 3 : 0;
        return std::string((const char*)bytes + start, size - start);
    }
    if (e == TextEncoding::Utf16LE || e == TextEncoding::Utf16BE) {
        size_t start = size >= 2 && ((e == TextEncoding::Utf16LE && bytes[0] == 0xFF && bytes[1] == 0xFE) ||
                                     (e == TextEncoding::Utf16BE && bytes[0] == 0xFE && bytes[1] == 0xFF)) ? 2 : 0;
        return decode_utf16(bytes + start, size - start, e == TextEncoding::Utf16LE);
    }
    std::string out;
    if ((e == TextEncoding::Gbk || e == TextEncoding::Cp932 || e == TextEncoding::Big5 || e == TextEncoding::Gb18030) && decode_codepage(bytes, size, e, out)) return out;
    return std::string((const char*)bytes, size);
}

namespace {

bool decode_utf16_strict(const uint8_t* bytes, size_t size, bool little, std::string& out, std::string* err) {
    auto fail = [err](const char* msg) { if (err) *err = msg; return false; };
    if (size & 1) return fail("odd UTF-16 byte length");
    size_t start = 0;
    if (size >= 2) {
        uint16_t b0 = little ? (uint16_t)(bytes[0] | (bytes[1] << 8)) : (uint16_t)((bytes[0] << 8) | bytes[1]);
        if (b0 == 0xFEFF) start = 2;
    }
    out.clear();
    out.reserve(size);
    size_t i = start;
    while (i < size) {
        uint32_t u = little ? (uint32_t)bytes[i] | ((uint32_t)bytes[i + 1] << 8)
                            : ((uint32_t)bytes[i] << 8) | bytes[i + 1];
        i += 2;
        if (u >= 0xD800 && u <= 0xDBFF) {
            if (i + 1 >= size) return fail("truncated UTF-16 surrogate pair");
            uint32_t lo = little ? (uint32_t)bytes[i] | ((uint32_t)bytes[i + 1] << 8)
                                 : ((uint32_t)bytes[i] << 8) | bytes[i + 1];
            if (lo < 0xDC00 || lo > 0xDFFF) return fail("unpaired high surrogate in UTF-16 input");
            i += 2;
            u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
        } else if (u >= 0xDC00 && u <= 0xDFFF) {
            return fail("unpaired low surrogate in UTF-16 input");
        }
        append_utf8(out, u);
    }
    return true;
}

std::string normalize_encoding_token(const std::string& name) {
    std::string out;
    for (unsigned char c : name) {
        if (c == '-' || c == '_' || c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        out.push_back((char)std::tolower(c));
    }
    return out;
}

}  // namespace

bool text_encoding_from_name(const std::string& name, TextEncoding& out) {
    std::string t = normalize_encoding_token(name);
    if (t.empty() || t == "auto" || t == "detect" || t == "automatic") { out = TextEncoding::Unknown; return true; }
    if (t == "utf8") { out = TextEncoding::Utf8; return true; }
    if (t == "utf16le" || t == "utf16" || t == "ucs2le" || t == "ucs2") { out = TextEncoding::Utf16LE; return true; }
    if (t == "utf16be" || t == "ucs2be") { out = TextEncoding::Utf16BE; return true; }
    if (t == "gbk" || t == "cp936" || t == "gb2312" || t == "gbk936") { out = TextEncoding::Gbk; return true; }
    if (t == "gb18030") { out = TextEncoding::Gb18030; return true; }
    if (t == "cp932" || t == "shiftjis" || t == "sjis" || t == "windows31j" || t == "ms932" || t == "cp943") { out = TextEncoding::Cp932; return true; }
    if (t == "big5" || t == "cp950" || t == "big5hkscs") { out = TextEncoding::Big5; return true; }
    return false;
}

const char* text_encoding_canonical_name(TextEncoding encoding) {
    switch (encoding) {
    case TextEncoding::Utf8: return "UTF-8";
    case TextEncoding::Utf16LE: return "UTF-16LE";
    case TextEncoding::Utf16BE: return "UTF-16BE";
    case TextEncoding::Gbk: return "GBK";
    case TextEncoding::Gb18030: return "GB18030";
    case TextEncoding::Cp932: return "CP932";
    case TextEncoding::Big5: return "BIG5";
    default: return "auto";
    }
}

bool decode_text_strict(const uint8_t* bytes, size_t size, TextEncoding encoding,
                        std::string& out_utf8, std::string* err) {
    auto fail = [err, &out_utf8](const std::string& msg) { out_utf8.clear(); if (err) *err = msg; return false; };
    out_utf8.clear();
    if (!bytes && size) return fail("null text buffer");
    if (encoding == TextEncoding::Unknown) return fail("no concrete text encoding selected (auto is not allowed for strict decode)");
    if (size == 0) { if (err) err->clear(); return true; }
    switch (encoding) {
    case TextEncoding::Utf8: {
        if (!valid_utf8(bytes, size)) return fail("invalid UTF-8 byte sequence");
        size_t start = size >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF ? 3 : 0;
        out_utf8.assign((const char*)bytes + start, size - start);
        if (err) err->clear();
        return true;
    }
    case TextEncoding::Utf16LE:
        if (!decode_utf16_strict(bytes, size, true, out_utf8, err)) return false;
        if (err) err->clear();
        return true;
    case TextEncoding::Utf16BE:
        if (!decode_utf16_strict(bytes, size, false, out_utf8, err)) return false;
        if (err) err->clear();
        return true;
    case TextEncoding::Gbk:
    case TextEncoding::Gb18030:
    case TextEncoding::Cp932:
    case TextEncoding::Big5: {
        if (decode_codepage(bytes, size, encoding, out_utf8)) { if (err) err->clear(); return true; }
        return fail(std::string("invalid or unrepresentable ") + text_encoding_canonical_name(encoding) + " byte sequence");
    }
    default: break;
    }
    return fail("unsupported text encoding");
}

TextEncoding detect_text_encoding_strict(const uint8_t* p, size_t n, TextEncoding preferred, std::string* err) {
    if (!p && n) { if (err) *err = "null text buffer"; return TextEncoding::Unknown; }
    if (n == 0) { if (err) err->clear(); return TextEncoding::Unknown; }
    auto strict_ok = [p, n](TextEncoding e) {
        std::string tmp;
        return decode_text_strict(p, n, e, tmp, nullptr);
    };
    if (preferred != TextEncoding::Unknown && strict_ok(preferred)) { if (err) err->clear(); return preferred; }
    // BOM 优先（内容合法性由严格解码阶段校验；这里直接归因于 BOM 指示的编码）
    if (n >= 3 && p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF) { if (err) err->clear(); return TextEncoding::Utf8; }
    if (n >= 2 && p[0] == 0xFF && p[1] == 0xFE) { if (err) err->clear(); return TextEncoding::Utf16LE; }
    if (n >= 2 && p[0] == 0xFE && p[1] == 0xFF) { if (err) err->clear(); return TextEncoding::Utf16BE; }
    if (n >= 4) {
        size_t even0 = 0, odd0 = 0;
        for (size_t i = 0; i < n; ++i) if (p[i] == 0) (i & 1 ? odd0 : even0)++;
        if (odd0 * 3 > n / 2 && even0 * 8 < n / 2 && strict_ok(TextEncoding::Utf16LE)) { if (err) err->clear(); return TextEncoding::Utf16LE; }
        if (even0 * 3 > n / 2 && odd0 * 8 < n / 2 && strict_ok(TextEncoding::Utf16BE)) { if (err) err->clear(); return TextEncoding::Utf16BE; }
    }
    if (valid_utf8(p, n)) { if (err) err->clear(); return TextEncoding::Utf8; }
    Candidate candidates[4];
    size_t count = 0;
    for (TextEncoding e : {TextEncoding::Cp932, TextEncoding::Gbk, TextEncoding::Big5, TextEncoding::Gb18030}) {
        std::string decoded;
        if (decode_codepage(p, n, e, decoded)) candidates[count++] = {e, std::move(decoded), 0};
    }
    if (!count) { if (err) *err = "bytes are not strictly decodable as UTF-8/UTF-16/CP932/GBK/Big5/GB18030"; return TextEncoding::Unknown; }
    for (size_t i = 0; i < count; ++i) candidates[i].score = encoding_score(candidates[i].text, candidates[i].enc);
    size_t best = 0;
    for (size_t i = 1; i < count; ++i) {
        if (candidates[i].score > candidates[best].score) best = i;
        else if (candidates[i].score == candidates[best].score && candidates[i].enc == TextEncoding::Gbk) best = i;
    }
    if (err) err->clear();
    return candidates[best].enc;
}

bool decode_text_auto_strict(const uint8_t* bytes, size_t size, TextEncoding preferred,
                             std::string& out_utf8, TextEncoding* used, std::string* err) {
    out_utf8.clear();
    if (used) *used = TextEncoding::Unknown;
    if (!bytes && size) { if (err) *err = "null text buffer"; return false; }
    if (size == 0) { if (err) err->clear(); return true; }
    if (preferred != TextEncoding::Unknown) {
        std::string derr;
        if (decode_text_strict(bytes, size, preferred, out_utf8, &derr)) {
            if (used) *used = preferred;
            if (err) err->clear();
            return true;
        }
        if (used) *used = preferred;
        if (err) *err = std::string("text is not valid ") + text_encoding_canonical_name(preferred) + ": " + derr;
        return false;
    }
    std::string derr;
    TextEncoding detected = detect_text_encoding_strict(bytes, size, TextEncoding::Unknown, &derr);
    if (detected == TextEncoding::Unknown) {
        if (err) *err = derr.empty() ? std::string("unable to detect text encoding") : derr;
        return false;
    }
    if (used) *used = detected;
    if (!decode_text_strict(bytes, size, detected, out_utf8, &derr)) {
        if (err) *err = std::string("strict decode failed for detected encoding ") + text_encoding_canonical_name(detected) + ": " + derr;
        return false;
    }
    if (err) err->clear();
    return true;
}

struct OverlaySource::Impl {
    struct Entry {
        std::string path;
        std::string key;
        uint64_t size = 0;
        std::function<bool(std::vector<uint8_t>&)> read;
        std::string unavailable_reason;
        mutable uint64_t reads = 0;
    };
    struct Layer {
        std::string name;
        std::string root;
        int priority = 0;
        size_t order = 0;
        bool writable = false;
        std::vector<Entry> entries;
        std::unordered_map<std::string, std::vector<size_t>> by_key;
    };
    mutable std::mutex mutex;
    std::vector<Layer> layers;
    std::unordered_map<std::string, std::pair<int, size_t>> whiteouts;
    std::string root_hint;
    int private_index = -1;
};

namespace {

bool add_layer_entry(OverlaySource::Impl::Layer& layer, OverlaySource::Impl::Entry entry) {
    if (entry.key.empty()) return false;
    size_t i = layer.entries.size();
    layer.by_key[entry.key].push_back(i);
    layer.entries.push_back(std::move(entry));
    return true;
}

bool scan_directory(OverlaySource::Impl::Layer& layer, const std::string& root, std::string* err) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path base = fs::u8path(root);
    if (!fs::exists(base, ec) || !fs::is_directory(base, ec)) {
        if (err) *err = "overlay directory does not exist: " + root;
        return false;
    }
    fs::recursive_directory_iterator it(base, fs::directory_options::skip_permission_denied, ec), end;
    for (; it != end; it.increment(ec)) {
        if (ec) { ec.clear(); continue; }
        auto st = it->symlink_status(ec);
        if (ec) { ec.clear(); continue; }
        if (fs::is_symlink(st)) { it.disable_recursion_pending(); continue; }
        if (!fs::is_regular_file(st)) continue;
        fs::path rel = fs::relative(it->path(), base, ec);
        if (ec) { ec.clear(); continue; }
        std::string rel8 = rel.generic_u8string();
        if (layer.writable && rel8.rfind(".vgemu-whiteouts/", 0) == 0) continue;
        std::string key = normalize_path(rel8);
        if (key.empty()) continue;
        std::string actual = (base / rel).u8string();
        uint64_t size = 0;
        file_size_utf8(actual, size);
        OverlaySource::Impl::Entry e;
        e.path = rel8; e.key = key; e.size = size;
        e.read = [actual](std::vector<uint8_t>& out) { return read_file_utf8(actual, out); };
        add_layer_entry(layer, std::move(e));
    }
    return true;
}

bool write_impl(OverlaySource::Impl& impl, const std::string& rel, const void* data, size_t size, std::string* err) {
    std::string key = normalize_path(rel);
    if (key.empty()) { if (err) *err = "invalid or unsafe virtual path"; return false; }
    std::lock_guard<std::mutex> lock(impl.mutex);
    if (impl.private_index < 0 || (size && !data)) { if (err) *err = "private overlay is not configured"; return false; }
    auto& layer = impl.layers[(size_t)impl.private_index];
    std::string full = layer.root + "/" + key;
    size_t slash = full.find_last_of("/\\");
    if (slash != std::string::npos && !ensure_dir_utf8(full.substr(0, slash))) { if (err) *err = "cannot create private overlay directory"; return false; }
    if (!write_file_utf8(full, data, size)) { if (err) *err = "cannot write private overlay file"; return false; }
    auto& defs = layer.by_key[key];
    for (size_t idx : defs) layer.entries[idx].key.clear();
    OverlaySource::Impl::Entry e;
    e.path = key; e.key = key; e.size = size;
    e.read = [full](std::vector<uint8_t>& out) { return read_file_utf8(full, out); };
    add_layer_entry(layer, std::move(e));
    impl.whiteouts.erase(key);
    std::string marker = layer.root + "/.vgemu-whiteouts/" + hex_bytes(key) + ".wo";
    remove_file_utf8(marker);
    if (err) err->clear();
    return true;
}

bool read_impl(const std::shared_ptr<OverlaySource::Impl>& ptr, const std::string& rel, std::vector<uint8_t>& out,
               OverlayReadProvenance* provenance, std::string* err, bool read_content = true) {
    if (!ptr) return false;
    std::string key = normalize_path(rel);
    if (key.empty()) { if (err) *err = "invalid or unsafe virtual path"; return false; }
    std::lock_guard<std::mutex> lock(ptr->mutex);
    size_t best_layer = (size_t)-1, best_entry = 0;
    int best_priority = -2147483647;
    size_t best_order = 0;
    for (size_t li = 0; li < ptr->layers.size(); ++li) {
        const auto& layer = ptr->layers[li];
        auto found = layer.by_key.find(key);
        if (found == layer.by_key.end()) continue;
        for (size_t ei : found->second) {
            const auto& entry = layer.entries[ei];
            if (entry.key.empty()) continue;
            if (best_layer == (size_t)-1 || layer.priority > best_priority ||
                (layer.priority == best_priority && (layer.order > best_order || (layer.order == best_order && ei > best_entry)))) {
                best_layer = li; best_entry = ei; best_priority = layer.priority; best_order = layer.order;
            }
        }
    }
    auto wh = ptr->whiteouts.find(key);
    if (wh != ptr->whiteouts.end() && (best_layer == (size_t)-1 || wh->second.first > best_priority ||
        (wh->second.first == best_priority && wh->second.second >= best_order))) {
        if (err) *err = "file is hidden by a private whiteout: " + rel;
        return false;
    }
    if (best_layer == (size_t)-1) { if (err) *err = "file not found in overlay: " + rel; return false; }
    auto& layer = ptr->layers[best_layer];
    auto& entry = layer.entries[best_entry];
    if (read_content && (!entry.read || !entry.read(out))) { if (err) *err = "read failed from overlay layer " + layer.name + ": " + rel; return false; }
    if (read_content) ++entry.reads;
    if (provenance) *provenance = {layer.name, entry.path, layer.priority, read_content ? (uint64_t)out.size() : entry.size};
    if (err) err->clear();
    return true;
}

} // namespace

OverlaySource::OverlaySource() : impl_(std::make_shared<Impl>()) {}
OverlaySource::~OverlaySource() = default;
OverlaySource::OverlaySource(OverlaySource&&) noexcept = default;
OverlaySource& OverlaySource::operator=(OverlaySource&&) noexcept = default;

bool OverlaySource::add_directory(const std::string& name, const std::string& root, int priority, std::string* err) {
    Impl::Layer layer;
    layer.name = name; layer.root = root; layer.priority = priority;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        layer.order = impl_->layers.size();
    }
    if (!scan_directory(layer, root, err)) return false;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->root_hint.empty()) impl_->root_hint = root;
    impl_->layers.push_back(std::move(layer));
    if (err) err->clear();
    return true;
}

bool OverlaySource::add_entries(const std::string& name, int priority, std::vector<OverlayEntry> entries, std::string* err) {
    Impl::Layer layer;
    layer.name = name; layer.priority = priority;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        layer.order = impl_->layers.size();
    }
    for (auto& item : entries) {
        std::string key = normalize_path(item.path);
        if (key.empty()) { if (err) *err = "archive entry has an invalid virtual path: " + item.path; return false; }
        Impl::Entry e; e.path = item.path; e.key = key; e.size = item.size; e.read = std::move(item.read); e.unavailable_reason = std::move(item.unavailable_reason);
        add_layer_entry(layer, std::move(e));
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->layers.push_back(std::move(layer));
    if (err) err->clear();
    return true;
}

bool OverlaySource::set_private_overlay(const std::string& name, const std::string& root, int priority, std::string* err) {
    if (!ensure_dir_utf8(root)) { if (err) *err = "cannot create private overlay root: " + root; return false; }
    Impl::Layer layer;
    layer.name = name; layer.root = root; layer.priority = priority; layer.writable = true;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        layer.order = impl_->layers.size();
    }
    if (!scan_directory(layer, root, err)) return false;
    std::string marker_dir = root + "/.vgemu-whiteouts";
    std::vector<DirEntry> markers;
    if (list_dir_utf8(marker_dir, markers)) {
        for (const auto& marker : markers) {
            if (marker.is_dir || marker.name.size() < 4 || marker.name.substr(marker.name.size() - 3) != ".wo") continue;
            std::string key;
            if (from_hex(marker.name.substr(0, marker.name.size() - 3), key) && !key.empty())
                impl_->whiteouts[key] = {priority, layer.order};
        }
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->private_index >= 0) { if (err) *err = "private overlay already configured"; return false; }
    impl_->private_index = (int)impl_->layers.size();
    impl_->layers.push_back(std::move(layer));
    if (err) err->clear();
    return true;
}

bool OverlaySource::read_file(const std::string& path, std::vector<uint8_t>& out, OverlayReadProvenance* provenance, std::string* err) const {
    return read_impl(impl_, path, out, provenance, err);
}

bool OverlaySource::file_size(const std::string& path, uint64_t& size) const {
    OverlayReadProvenance p;
    std::vector<uint8_t> unused;
    if (!read_impl(impl_, path, unused, &p, nullptr, false)) return false;
    size = p.size;
    return true;
}

bool OverlaySource::exists(const std::string& path) const {
    OverlayReadProvenance p;
    std::vector<uint8_t> unused;
    return read_impl(impl_, path, unused, &p, nullptr, false);
}

bool OverlaySource::write_file(const std::string& path, const void* data, size_t size, std::string* err) {
    return write_impl(*impl_, path, data, size, err);
}

bool OverlaySource::whiteout(const std::string& path, std::string* err) {
    std::string key = normalize_path(path);
    if (key.empty()) { if (err) *err = "invalid or unsafe virtual path"; return false; }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->private_index < 0) { if (err) *err = "private overlay is not configured"; return false; }
    auto& layer = impl_->layers[(size_t)impl_->private_index];
    std::string dir = layer.root + "/.vgemu-whiteouts";
    if (!ensure_dir_utf8(dir)) { if (err) *err = "cannot create whiteout directory"; return false; }
    std::string marker = dir + "/" + hex_bytes(key) + ".wo";
    if (!write_file_utf8(marker, nullptr, 0)) { if (err) *err = "cannot persist whiteout marker"; return false; }
    impl_->whiteouts[key] = {layer.priority, layer.order};
    if (err) err->clear();
    return true;
}

GameSource OverlaySource::game_source() const {
    GameSource src;
    src.root = impl_->root_hint;
    auto shared = impl_;
    src.read_file = [shared](const std::string& rel, std::vector<uint8_t>& out) { return read_impl(shared, rel, out, nullptr, nullptr); };
    src.file_size = [shared](const std::string& rel, uint64_t& size) {
        std::vector<uint8_t> data;
        OverlayReadProvenance p;
        if (!read_impl(shared, rel, data, &p, nullptr, false)) return false;
        size = p.size; return true;
    };
    return src;
}

std::vector<OverlayLayerAudit> OverlaySource::audit() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::vector<OverlayLayerAudit> result(impl_->layers.size());
    std::vector<std::vector<size_t>> detail_index(impl_->layers.size());
    std::unordered_map<std::string, std::vector<std::pair<size_t, size_t>>> defs;
    for (size_t li = 0; li < impl_->layers.size(); ++li) {
        const auto& layer = impl_->layers[li];
        auto& a = result[li]; a.name = layer.name; a.priority = layer.priority;
        detail_index[li].assign(layer.entries.size(), (size_t)-1);
        for (size_t ei = 0; ei < layer.entries.size(); ++ei) {
            const auto& e = layer.entries[ei];
            if (e.key.empty()) continue;
            OverlayEntryAudit d; d.path = e.path; d.size = e.size; d.reads = e.reads; d.reason = e.unavailable_reason.empty() ? (e.reads ? "read" : "never requested") : e.unavailable_reason;
            detail_index[li][ei] = a.detail.size();
            a.detail.push_back(std::move(d));
            defs[e.key].push_back({li, ei});
            ++a.entries; a.reads += e.reads;
            if (!e.unavailable_reason.empty()) ++a.unavailable;
        }
    }
    auto score = [&](const std::pair<size_t,size_t>& x) {
        const auto& l = impl_->layers[x.first];
        return std::pair<int,size_t>{l.priority, l.order};
    };
    for (auto& kv : defs) {
        auto& v = kv.second;
        auto winner = v.front();
        for (auto x : v) {
            if (score(x) > score(winner) || (score(x) == score(winner) && x.second > winner.second)) winner = x;
        }
        auto& winning_layer_audit = result[winner.first];
        for (auto x : v) {
            auto& layer_audit = result[x.first];
            size_t di = detail_index[x.first][x.second];
            if (di == (size_t)-1) continue;
            auto& detail = layer_audit.detail[di];
            if (x == winner) {
                detail.winner = true;
                if (!detail.reads) detail.reason = "winner, never requested";
                winning_layer_audit.overrides += v.size() - 1;
            } else {
                ++layer_audit.overridden;
                if (!detail.reads) detail.reason = score(x) == score(winner) ? "shadowed by later definition in same layer" : "shadowed by higher-priority layer";
            }
        }
    }
    for (auto& a : result) for (const auto& e : a.detail) if (!e.reads && e.winner && e.reason == "winner, never requested") ++a.unused;
    return result;
}

std::string OverlaySource::audit_text() const {
    auto layers = audit();
    std::ostringstream o;
    o << "Overlay coverage audit\n";
    for (const auto& l : layers) {
        o << "Layer " << l.name << " priority=" << l.priority << " entries=" << l.entries << " reads=" << l.reads
          << " overrides=" << l.overrides << " overridden=" << l.overridden << " unused=" << l.unused
          << " hidden=" << l.hidden << " unavailable=" << l.unavailable << "\n";
        for (const auto& e : l.detail) o << "  " << e.path << " size=" << e.size << " reads=" << e.reads << (e.winner ? " winner" : "") << " reason=" << e.reason << "\n";
    }
    size_t effective_count = 0;
    for (const auto& l : layers) for (const auto& e : l.detail) if (e.winner) ++effective_count;
    o << "\nEffective mapping (" << effective_count << " entries; higher priority wins)\n";
    for (const auto& l : layers) {
        for (const auto& e : l.detail) {
            if (!e.winner) continue;
            o << "  " << e.path << " <- " << l.name << " (priority=" << l.priority << ", size=" << e.size << ", reads=" << e.reads << ")\n";
        }
    }
    return o.str();
}

std::string OverlaySource::audit_json() const {
    auto layers = audit();
    std::ostringstream o;
    o << "{\"layers\":[";
    for (size_t i = 0; i < layers.size(); ++i) {
        if (i) o << ',';
        const auto& l = layers[i];
        o << "{\"name\":\"" << json_escape(l.name) << "\",\"priority\":" << l.priority
          << ",\"entries\":" << l.entries << ",\"reads\":" << l.reads << ",\"overrides\":" << l.overrides
          << ",\"overridden\":" << l.overridden << ",\"unused\":" << l.unused << ",\"hidden\":" << l.hidden
          << ",\"unavailable\":" << l.unavailable << ",\"detail\":[";
        for (size_t j = 0; j < l.detail.size(); ++j) {
            if (j) o << ',';
            const auto& e = l.detail[j];
            o << "{\"path\":\"" << json_escape(e.path) << "\",\"size\":" << e.size << ",\"reads\":" << e.reads << ",\"winner\":" << (e.winner ? "true" : "false")
              << ",\"reason\":\"" << json_escape(e.reason) << "\"}";
        }
        o << "]}";
    }
    o << "],\"effective\":[";
    bool first = true;
    for (const auto& l : layers) {
        for (const auto& e : l.detail) {
            if (!e.winner) continue;
            if (!first) o << ',';
            first = false;
            o << "{\"path\":\"" << json_escape(e.path) << "\",\"size\":" << e.size << ",\"layer\":\"" << json_escape(l.name)
              << "\",\"priority\":" << l.priority << ",\"reads\":" << e.reads << "}";
        }
    }
    o << "]}";
    return o.str();
}

} // namespace vgemu
