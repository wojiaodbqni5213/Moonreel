// VGEmu core — 通用引擎（Generic）：未识别出专用引擎时的兜底播放模式
#include "vgemu/generic_engine.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "vgemu/fsutil.h"
#include "vgemu/audio_codecs.h"
#include "vgemu/game_config.h"
#include "vgemu/image_io.h"
#include "vgemu/mp4_video.h"
#include "vgemu/ogv_video.h"
#include "vgemu/zip.h"  // is_valid_utf8 / gbk_to_utf8 / cp932_to_utf8

namespace vgemu {

namespace {

constexpr int kMaxDepth = 5;
constexpr int kMaxImages = 400;
constexpr int kMaxVideos = 16;
constexpr int kMaxTexts = 16;
constexpr int kMaxAudios = 16;
constexpr int kMaxScenes = 520;
constexpr int kFadeFrames = 14;

bool is_skip_dir(const std::string& lower) {
    static const char* kSkip[] = {"__macosx",
                                  "system volume information",
                                  "$recycle.bin",
                                  "node_modules",
                                  ".git",
                                  ".svn",
                                  "save",
                                  "savedata",
                                  "saves",
                                  "core",
                                  "build",
                                  "win32",
                                  "linux",
                                  "android",
                                  "windows",
                                  "mac",
                                  "macos",
                                  "osx"};
    for (const char* s : kSkip)
        if (lower == s) return true;
    return false;
}

void append_cp_utf8(uint32_t cp, std::string& out) {
    if (cp < 0x80) out.push_back((char)cp);
    else if (cp < 0x800) {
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

// UTF-16（LE/BE，含代理对）→ UTF-8；奇数尾部残余字节忽略
void utf16_to_utf8(const uint8_t* p, size_t n, bool big_endian, std::string& out) {
    auto unit = [&](size_t i) -> uint32_t {
        return big_endian ? (((uint32_t)p[i] << 8) | p[i + 1])
                          : ((uint32_t)p[i] | ((uint32_t)p[i + 1] << 8));
    };
    for (size_t i = 0; i + 1 < n; i += 2) {
        uint32_t cp = unit(i);
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 3 < n) {
            uint32_t lo = unit(i + 2);
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                i += 2;
            }
        }
        append_cp_utf8(cp, out);
    }
}

// 无 BOM UTF-16 探测：ASCII/半角为主的 UTF-16LE(高字节 0x00 在奇数位)/BE(偶数位) 呈现明显交替 0x00
bool detect_utf16_nobom(const uint8_t* p, size_t n, bool& big_endian) {
    if (n < 8 || (n & 1)) return false;  // 至少 4 个码元，避免短二进制串误判
    const size_t pairs = n / 2;
    size_t z_even = 0, z_odd = 0;
    for (size_t i = 0; i + 1 < n; i += 2) {
        if (p[i] == 0) ++z_even;
        if (p[i + 1] == 0) ++z_odd;
    }
    const double r_even = (double)z_even / (double)pairs;
    const double r_odd = (double)z_odd / (double)pairs;
    if (r_odd >= 0.30 && r_even <= 0.02 && r_odd >= 4.0 * r_even) {
        big_endian = false;
        return true;
    }
    if (r_even >= 0.30 && r_odd <= 0.02 && r_even >= 4.0 * r_odd) {
        big_endian = true;
        return true;
    }
    return false;
}

// 既有逻辑：清洗非法 UTF-8 字节（至少保留 ASCII 与换行）
void sanitize_utf8_bytes(const uint8_t* p, size_t n, std::string& out) {
    size_t i = 0;
    while (i < n) {
        uint8_t c = p[i];
        size_t len = 0;
        if (c < 0x80) len = 1;
        else if ((c & 0xE0) == 0xC0 && c >= 0xC2) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0 && c <= 0xF4) len = 4;
        bool ok = len > 0 && i + len <= n;
        if (ok) {
            for (size_t k = 1; k < len; ++k)
                if ((p[i + k] & 0xC0) != 0x80) { ok = false; break; }
        }
        if (ok) {
            out.append((const char*)p + i, len);
            i += len;
        } else {
            ++i;
        }
    }
}

// 解码后 UTF-8 文本的特征计数（用于 GBK / Shift-JIS 启发式判定）
struct TextCharStats {
    int cjk = 0;     // CJK 统一表意文字 U+4E00..9FFF
    int kana = 0;    // 平假名/片假名 U+3040..30FF
    int half_kana = 0;  // CP932 半角片假名 U+FF61..FF9F
    int punct = 0;   // 中文/日文标点与全角符号 U+3000..303F / FF01..FF60 / FFE0..FFE5
};

TextCharStats decode_char_stats(const std::string& u) {
    TextCharStats st;
    const uint8_t* p = (const uint8_t*)u.data();
    const size_t n = u.size();
    for (size_t i = 0; i < n;) {
        uint8_t c = p[i];
        uint32_t cp = c;
        size_t len = 1;
        if (c < 0x80) {
            len = 1;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < n) {
            len = 2;
            cp = ((uint32_t)(c & 0x1F) << 6) | (p[i + 1] & 0x3F);
        } else if ((c & 0xF0) == 0xE0 && i + 2 < n) {
            len = 3;
            cp = ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)(p[i + 1] & 0x3F) << 6) | (p[i + 2] & 0x3F);
        } else if ((c & 0xF8) == 0xF0 && i + 3 < n) {
            len = 4;
            cp = ((uint32_t)(c & 0x07) << 18) | ((uint32_t)(p[i + 1] & 0x3F) << 12) |
                 ((uint32_t)(p[i + 2] & 0x3F) << 6) | (p[i + 3] & 0x3F);
        }
        i += len;
        if (cp >= 0x4E00 && cp <= 0x9FFF) ++st.cjk;
        else if (cp >= 0x3040 && cp <= 0x30FF) ++st.kana;
        else if (cp >= 0xFF61 && cp <= 0xFF9F) ++st.half_kana;
        else if ((cp >= 0x3000 && cp <= 0x303F) || (cp >= 0xFF01 && cp <= 0xFF60) ||
                 (cp >= 0xFFE0 && cp <= 0xFFE5))
            ++st.punct;
    }
    return st;
}

// 原始字节层面统计 GBK / CP932 的“合法双字节特征”
int raw_gbk_common_score(const std::string& s) {
    const uint8_t* p = (const uint8_t*)s.data();
    const size_t n = s.size();
    int score = 0;
    for (size_t i = 0; i < n;) {
        uint8_t b = p[i];
        if (b < 0x80) { ++i; continue; }
        if (b >= 0x81 && b <= 0xFE && i + 1 < n) {
            uint8_t t = p[i + 1];
            if (t >= 0x40 && t <= 0xFE && t != 0x7F) {
                if (b >= 0xA1 && b <= 0xF7 && t >= 0xA1) ++score;  // GB2312 区（常用汉字/标点）
                i += 2;
                continue;
            }
        }
        ++i;
    }
    return score;
}

int raw_sjis_score(const std::string& s, int* half_out) {
    const uint8_t* p = (const uint8_t*)s.data();
    const size_t n = s.size();
    int score = 0, half = 0;
    for (size_t i = 0; i < n;) {
        uint8_t b = p[i];
        if (b < 0x80) { ++i; continue; }
        if (b >= 0xA1 && b <= 0xDF) { ++half; ++i; continue; }  // 半角片假名单字节
        if ((b >= 0x81 && b <= 0x9F) || (b >= 0xE0 && b <= 0xFC)) {
            if (i + 1 < n) {
                uint8_t t = p[i + 1];
                if ((t >= 0x40 && t <= 0x7E) || (t >= 0x80 && t <= 0xFC)) {
                    if (b == 0x82 || b == 0x83) score += 2;            // 平假名/片假名引导字节
                    else if (b >= 0x88 && b <= 0x9F) score += 1;       // JIS 第一水准汉字引导字节
                    else if (b >= 0xE0 && b <= 0xEA) score += 1;       // JIS 第二水准汉字
                    i += 2;
                    continue;
                }
            }
        }
        ++i;
    }
    if (half_out) *half_out = half;
    return score;
}

int score_gbk_candidate(const std::string& u, const std::string& raw) {
    TextCharStats st = decode_char_stats(u);
    return 3 * st.cjk + 2 * st.punct - 4 * st.half_kana - 3 * st.kana + raw_gbk_common_score(raw);
}

int score_sjis_candidate(const std::string& u, const std::string& raw) {
    TextCharStats st = decode_char_stats(u);
    int half = 0;
    int rs = raw_sjis_score(raw, &half);
    return 4 * st.kana + 3 * st.cjk + 2 * st.punct - 4 * st.half_kana + rs - 2 * half;
}

}  // namespace

// 视频播放状态（mp4/ogv 解码器只在当前场景是视频时持有）
struct GenericEngine::VideoState {
    enum Kind { MP4, OGV } kind = MP4;
    std::unique_ptr<Mp4VideoFile> mp4;
    std::unique_ptr<OgvVideoFile> ogv;
    std::string rel;
    int w = 0, h = 0;
    double fps = 30.0;
    double frame_ms = 33.3;
    double accum_ms = 0.0;
    bool ok = false;
    bool finished = false;
    int frames_decoded = 0;
    Image frame;
};

GenericEngine::GenericEngine() = default;
GenericEngine::~GenericEngine() = default;

std::string GenericEngine::to_lower_ascii(std::string s) {
    for (auto& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

std::string GenericEngine::base_name(const std::string& path) {
    size_t p = path.find_last_of("/\\");
    return p == std::string::npos ? path : path.substr(p + 1);
}

void GenericEngine::scan_dir(const std::string& root, const std::string& rel, int depth, Scan& out,
                             bool probe_mode) {
    if (depth > kMaxDepth) return;
    if ((int)out.images.size() >= (probe_mode ? 8 : kMaxImages) &&
        (int)out.videos.size() >= (probe_mode ? 1 : kMaxVideos) &&
        (int)out.texts.size() >= (probe_mode ? 1 : kMaxTexts) &&
        (int)out.audios.size() >= (probe_mode ? 1 : kMaxAudios))
        return;
    const std::string dir = rel.empty() ? root : root + "/" + rel;
    std::vector<DirEntry> entries;
    if (!list_dir_utf8(dir, entries)) return;
    std::sort(entries.begin(), entries.end(),
              [](const DirEntry& a, const DirEntry& b) { return a.name < b.name; });
    int visited = 0;
    for (const auto& e : entries) {
        if (++visited > (probe_mode ? 800 : 4000)) { out.truncated = true; break; }
        if (e.name.empty() || e.name[0] == '.') continue;
        const std::string full_rel = rel.empty() ? e.name : rel + "/" + e.name;
        const std::string low = to_lower_ascii(e.name);
        if (e.is_dir) {
            if (is_skip_dir(low)) continue;
            scan_dir(root, full_rel, depth + 1, out, probe_mode);
            if (probe_mode && out.images.size() >= 4 &&
                (!out.texts.empty() || !out.audios.empty() || !out.videos.empty()))
                return;
            continue;
        }
        size_t dot = low.find_last_of('.');
        if (dot == std::string::npos) continue;
        const std::string ext = low.substr(dot);
        if (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".bmp" || ext == ".webp") {
            if ((int)out.images.size() < (probe_mode ? 8 : kMaxImages)) out.images.push_back(full_rel);
        } else if (ext == ".txt" || ext == ".md") {
            if ((int)out.texts.size() < (probe_mode ? 4 : kMaxTexts)) out.texts.push_back(full_rel);
        } else if (ext == ".ogg" || ext == ".wav" || ext == ".m4a" || ext == ".aac" || ext == ".alac" || ext == ".mid" ||
                   ext == ".midi") {
            // R11：除 Ogg Vorbis 外也收集 WAV / MIDI / AAC(.m4a/.aac/.alac) —— BGM 解码回退 decode_audio_file_auto
            if ((int)out.audios.size() < (probe_mode ? 4 : kMaxAudios)) out.audios.push_back(full_rel);
        } else if (ext == ".mp4" || ext == ".m4v" || ext == ".ogv") {
            if ((int)out.videos.size() < (probe_mode ? 4 : kMaxVideos)) out.videos.push_back(full_rel);
        }
    }
}

int GenericEngine::probe(const GameSource& src) const {
    if (src.root.empty()) return 0;
    Scan sc;
    scan_dir(src.root, "", 0, sc, true);
    if (sc.images.empty() && sc.texts.empty() && sc.audios.empty() && sc.videos.empty()) return 0;
    // 低分兜底：专用引擎（ons 40+/artemis 95 等）永远优先
    int score = 10;
    if ((int)sc.images.size() >= 4) score += 5;
    if (!sc.texts.empty() || !sc.audios.empty() || !sc.videos.empty()) score += 5;
    return std::min(score, 20);
}

bool GenericEngine::decode_text(const std::vector<uint8_t>& raw, std::string& out, std::string* enc, bool* tie) const {
    out.clear();
    auto set_enc = [&](const char* e) {
        if (enc) *enc = e;
    };
    if (raw.empty()) {
        set_enc("empty");
        return true;
    }
    // per-game 外置显式编码（vgemu_config.json text.encoding > VGEMU_TEXT_ENCODING）：严格解码，
    // 失败即返回 false 并报错，不回退到 BOM/UTF-16 探测/GBK/SJIS 启发式或替换符。
    if (game_cfg_.text.has_encoding) {
        std::string dec, derr;
        TextEncoding used = TextEncoding::Unknown;
        if (game_config_decode_text(game_cfg_, raw.data(), raw.size(), dec, &used, &derr)) {
            if (dec.size() >= 3 && (uint8_t)dec[0] == 0xEF && (uint8_t)dec[1] == 0xBB && (uint8_t)dec[2] == 0xBF)
                dec.erase(0, 3);
            out.swap(dec);
            switch (used) {
                case TextEncoding::Utf8: set_enc("utf8"); break;
                case TextEncoding::Utf16LE: set_enc("utf16le"); break;
                case TextEncoding::Utf16BE: set_enc("utf16be"); break;
                case TextEncoding::Gbk: case TextEncoding::Gb18030: set_enc("gbk"); break;
                case TextEncoding::Cp932: set_enc("sjis"); break;
                default: set_enc("utf8"); break;
            }
            return true;
        }
        set_enc("strict-fail");
        return false;
    }
    const uint8_t* p = raw.data();
    size_t n = raw.size();
    bool had_utf8_bom = false;
    if (n >= 3 && p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF) {
        p += 3;
        n -= 3;
        had_utf8_bom = true;
    } else if (n >= 2 && p[0] == 0xFF && p[1] == 0xFE) {  // UTF-16LE BOM
        p += 2;
        n -= 2;
        utf16_to_utf8(p, n, false, out);
        set_enc("utf16le");
        return true;
    } else if (n >= 2 && p[0] == 0xFE && p[1] == 0xFF) {  // UTF-16BE BOM
        p += 2;
        n -= 2;
        utf16_to_utf8(p, n, true, out);
        set_enc("utf16be");
        return true;
    }

    // 无 BOM：交替 0x00 模式明显的 UTF-16（LE/BE）优先于 UTF-8 判定（UTF-16 ASCII 文本本身也是合法 UTF-8 字节流）
    if (!had_utf8_bom) {
        bool be = false;
        if (detect_utf16_nobom(p, n, be)) {
            utf16_to_utf8(p, n, be, out);
            set_enc(be ? "utf16be" : "utf16le");
            return true;
        }
    }

    const std::string s((const char*)p, n);
    if (is_valid_utf8(s)) {
        out = s;
        set_enc(had_utf8_bom ? "utf8-bom" : "utf8");
        return true;
    }
    if (had_utf8_bom) {
        // UTF-8 BOM 文本：保持旧行为，只清洗非法字节，不做 GBK/SJIS 猜测
        sanitize_utf8_bytes(p, n, out);
        set_enc("utf8-bom");
        return true;
    }

    // 非合法 UTF-8：尝试 GBK(CP936) 与 Shift-JIS(CP932)
    bool gok = false, sok = false;
    std::string g = gbk_to_utf8(s, &gok);
    std::string j = cp932_to_utf8(s, &sok);
    if (gok && !sok) {
        out = std::move(g);
        set_enc("gbk");
        return true;
    }
    if (sok && !gok) {
        out = std::move(j);
        set_enc("sjis");
        return true;
    }
    if (gok && sok) {
        const int gs = score_gbk_candidate(g, s);
        const int js = score_sjis_candidate(j, s);
        if (js > gs) {
            out = std::move(j);
            set_enc("sjis");
        } else {
            // 平手默认 GBK（打平时由调用方日志记录 tie）
            out = std::move(g);
            set_enc("gbk");
            if (tie && js == gs) *tie = true;
        }
        return true;
    }
    // 两者都失败：回退旧的非法字节清洗；确保不空输出
    sanitize_utf8_bytes(p, n, out);
    if (out.empty() && n > 0) out = "\xEF\xBF\xBD";  // U+FFFD
    set_enc("fallback");
    return true;
}

std::vector<std::string> GenericEngine::wrap_lines(const std::string& text, int size, int max_width) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t nl = text.find('\n', pos);
        std::string line = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        // 去掉行尾 \r 与两端空白
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
        if (line.empty()) {
            out.push_back(std::string());
        } else {
            auto parts = soft_wrap_text(line, size, std::max(120, max_width));
            if (parts.empty()) out.push_back(line);
            else
                for (auto& s : parts) out.push_back(std::move(s));
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    // 合并连续空行
    std::vector<std::string> comp;
    for (auto& l : out) {
        if (l.empty() && (comp.empty() || comp.back().empty())) continue;
        comp.push_back(l);
    }
    while (!comp.empty() && comp.back().empty()) comp.pop_back();
    return comp;
}

void GenericEngine::build_text_scenes(const std::string& rel) {
    std::vector<uint8_t> raw;
    if (!read_file_utf8(src_.root + "/" + rel, raw)) {
        log_line("text read fail: " + rel);
        return;
    }
    if (raw.size() > 512 * 1024) raw.resize(512 * 1024);
    std::string text, enc;
    bool tie = false;
    if (!decode_text(raw, text, &enc, &tie)) {
        ++cfg_text_strict_fail_;
        stats_.last_encoding = enc;
        log_line("text decode failed (strict " + (game_cfg_.text.has_encoding ? game_cfg_.text.encoding_name : std::string("auto")) +
                 ", no fallback): " + rel);
        return;
    }
    if (enc == "gbk") ++stats_.enc_gbk;
    else if (enc == "sjis") ++stats_.enc_sjis;
    else if (enc == "utf16le" || enc == "utf16be") ++stats_.enc_utf16;
    else if (enc == "fallback") ++stats_.enc_fallback;
    else ++stats_.enc_utf8;
    stats_.last_encoding = enc;
    log_line("text enc: " + enc + (tie ? " (gbk/sjis tie, default gbk)" : "") + " file=" + rel);
    text += '\n';
    const int margin = width_ >= 1400 ? 96 : 64;
    const int maxw = width_ - margin * 2;
    auto lines = wrap_lines(text, font_size_, maxw);
    const int line_h = std::max(font_size_ + 8, (int)(font_size_ * 1.5));
    int per_page = std::max(4, (height_ - 160) / line_h);
    const int total_pages = std::max(1, ((int)lines.size() + per_page - 1) / per_page);
    const std::string label = base_name(rel);
    for (int pg = 0; pg < total_pages && (int)scenes_.size() < kMaxScenes; ++pg) {
        std::string body;
        for (int i = pg * per_page; i < std::min((int)lines.size(), (pg + 1) * per_page); ++i) {
            body += lines[(size_t)i];
            body += '\n';
        }
        if (!body.empty() && body.back() == '\n') body.pop_back();
        Scene s;
        s.is_text = true;
        s.rel = rel;
        s.label = label;
        s.page = pg;
        s.text = std::move(body);
        scenes_.push_back(std::move(s));
        ++stats_.text_pages;
    }
    log_line("text: " + rel + " lines=" + std::to_string(lines.size()) + " pages=" + std::to_string(total_pages));
}

bool GenericEngine::start(const GameSource& src, std::string* err) {
    src_ = src;
    running_ = false;
    finished_ = false;
    err_.clear();
    status_.clear();
    log_.clear();
    stats_ = GenericStats{};
    scenes_.clear();
    img_cache_.clear();
    img_cache_order_.clear();
    img_tried_.clear();
    cur_img_rel_.clear();
    video_.reset();
    glyph_cache_.clear();
    bgm_ = Bgm{};
    scene_ = 0;
    fade_ = 0;
    auto_timer_ = 0;
    width_ = 1280;
    height_ = 720;
    if (src_.root.empty() || !path_exists_utf8(src_.root)) {
        err_ = "generic: invalid game directory";
        if (err) *err = err_;
        return false;
    }
    title_ = base_name(src_.root);
    // per-game 外置辅助配置（vgemu_config.json > VGEMU_TEXT_ENCODING / VGEMU_FONT_FILE > 自动检测）：
    // 只读、不写游戏目录；编码严格失败不回退（见 decode_text）。
    game_cfg_ = VgemuConfig{};
    cfg_text_strict_fail_ = 0;
    if (!load_vgemu_config(src.root, game_cfg_)) {
        err_ = "vgemu_config: " + game_cfg_.error;
        if (err) *err = err_;
        return false;
    }
    for (const auto& n : game_cfg_.notes) log_line("[vgemu_config] " + n);
    if (game_cfg_.text.has_font_file) {
        std::string fp, fe;
        if (game_config_resolve_font(game_cfg_, src.root, fp, &fe))
            log_line("[vgemu_config] font_file=" + fp + " (字形族覆盖由平台字形光栅/宿主消费)");
        else
            log_line("[vgemu_config] font ignored: " + fe);
    }
    if (game_cfg_.text.has_encoding)
        log_line("[vgemu_config] encoding=" + game_cfg_.text.encoding_name + " source=" + game_cfg_.text.encoding_source + " (strict)");
    Scan sc;
    scan_dir(src_.root, "", 0, sc, false);
    std::sort(sc.images.begin(), sc.images.end());
    std::sort(sc.videos.begin(), sc.videos.end());
    std::sort(sc.texts.begin(), sc.texts.end());
    std::sort(sc.audios.begin(), sc.audios.end());
    stats_.images_found = (int)sc.images.size();
    stats_.videos_found = (int)sc.videos.size();
    stats_.text_files = (int)sc.texts.size();
    stats_.audio_files = (int)sc.audios.size();
    log_line("scan: images=" + std::to_string(sc.images.size()) + " videos=" + std::to_string(sc.videos.size()) +
             " texts=" + std::to_string(sc.texts.size()) + " audios=" + std::to_string(sc.audios.size()) +
             " root=" + src_.root + (sc.truncated ? " (truncated)" : ""));
    if (sc.images.empty() && sc.texts.empty() && sc.audios.empty() && sc.videos.empty()) {
        err_ = "generic: no playable files (image / video / text / audio) in directory";
        if (err) *err = err_;
        return false;
    }
    // 画布尺寸：按首张能解码的图片尺寸（上限 1920x1080，过小则 1280x720）
    for (const auto& rel : sc.images) {
        std::vector<uint8_t> bytes;
        if (!read_file_utf8(src_.root + "/" + rel, bytes)) continue;
        Image img;
        if (!decode_image_auto(bytes.data(), bytes.size(), img, nullptr) || img.width <= 0 || img.height <= 0)
            continue;
        int dw = img.width, dh = img.height;
        if (dw > 1920) { dh = dh * 1920 / dw; dw = 1920; }
        if (dh > 1080) { dw = dw * 1080 / dh; dh = 1080; }
        if (dw < 640 || dh < 360) { dw = 1280; dh = 720; }
        width_ = std::max(320, dw & ~1);
        height_ = std::max(240, dh & ~1);
        break;
    }
    font_size_ = std::clamp(height_ / 25, 18, 44);

    // 场景：图片在前、视频其次、文本页在后
    for (const auto& rel : sc.images) {
        if ((int)scenes_.size() >= kMaxScenes) break;
        Scene s;
        s.is_text = false;
        s.rel = rel;
        s.label = base_name(rel);
        scenes_.push_back(std::move(s));
    }
    for (const auto& rel : sc.videos) {
        if ((int)scenes_.size() >= kMaxScenes) break;
        Scene s;
        s.is_video = true;
        s.rel = rel;
        s.label = base_name(rel);
        scenes_.push_back(std::move(s));
    }
    int txt_used = 0;
    for (const auto& rel : sc.texts) {
        if (txt_used >= 4 || (int)scenes_.size() >= kMaxScenes) break;
        build_text_scenes(rel);
        ++txt_used;
    }
    if (scenes_.empty()) {
        err_ = "generic: nothing to display";
        if (err) *err = err_;
        return false;
    }
    stats_.scenes = (int)scenes_.size();
    stats_.width = width_;
    stats_.height = height_;
    stats_.title = title_;
    stats_.first_scene = scenes_.front().rel;
    // 首个音频：优先名字带 bgm/title/theme/main/op 的 ogg，否则第一个
    if (!sc.audios.empty()) {
        std::string pick = sc.audios.front();
        for (const auto& rel : sc.audios) {
            std::string low = to_lower_ascii(rel);
            if (low.find("bgm") != std::string::npos || low.find("title") != std::string::npos ||
                low.find("theme") != std::string::npos || low.find("main") != std::string::npos) {
                pick = rel;
                break;
            }
        }
        std::vector<uint8_t> bytes;
        const std::string audio_path = src_.root + "/" + pick;
        // R11：Ogg Vorbis 优先（内存）；失败回退 decode_audio_file_auto（WAV/MIDI/AAC .m4a/.aac 等按路径）
        bool aok = read_file_utf8(audio_path, bytes) && decode_ogg(bytes.data(), bytes.size(), bgm_.pcm);
        if (!aok) aok = decode_audio_file_auto(audio_path, bgm_.pcm, nullptr);
        if (aok) {
            bgm_.rel = pick;
            bgm_.pos = 0;
            bgm_.playing = bgm_.pcm.frames() > 0;
            log_line("audio: " + pick + " sr=" + std::to_string(bgm_.pcm.sample_rate) + " ch=" +
                     std::to_string(bgm_.pcm.channels) + " frames=" + std::to_string(bgm_.pcm.frames()));
        } else {
            log_line("audio decode fail: " + pick);
        }
    }
    surface_.reset(width_, height_);
    running_ = true;
    if (stats_.enc_utf8 + stats_.enc_utf16 + stats_.enc_gbk + stats_.enc_sjis + stats_.enc_fallback > 0)
        log_line("text enc summary: utf8=" + std::to_string(stats_.enc_utf8) + " utf16=" +
                 std::to_string(stats_.enc_utf16) + " gbk=" + std::to_string(stats_.enc_gbk) + " sjis=" +
                 std::to_string(stats_.enc_sjis) + " fallback=" + std::to_string(stats_.enc_fallback));
    log_line("generic: title=" + title_ + " scenes=" + std::to_string(scenes_.size()) + " canvas=" +
             std::to_string(width_) + "x" + std::to_string(height_));
    int img_scenes = 0, vid_scenes = 0;
    for (const auto& s : scenes_) {
        if (s.is_video) ++vid_scenes;
        else if (!s.is_text) ++img_scenes;
    }
    status_ = "generic scenes=" + std::to_string(scenes_.size()) + " images=" + std::to_string(img_scenes) +
              " videos=" + std::to_string(vid_scenes) + " text_pages=" + std::to_string(stats_.text_pages) +
              " texts=" + std::to_string(sc.texts.size()) +
              " cfg=" + (game_cfg_.present || game_cfg_.text.has_encoding || game_cfg_.text.has_font_file
                             ? (game_cfg_.text.has_encoding ? game_cfg_.text.encoding_name : std::string("auto")) +
                                   "/" + game_cfg_.text.encoding_source
                             : std::string("none")) +
              (cfg_text_strict_fail_ ? " strict_fail=" + std::to_string(cfg_text_strict_fail_) : std::string()) +
              " root=" + src_.root;
    return true;
}

void GenericEngine::set_glyph_raster(SoftGlyphRaster r) {
    glyph_ = std::move(r);
    glyph_cache_.clear();
}

void GenericEngine::log_line(const std::string& s) {
    if (log_.size() > 200000) return;
    log_ += s;
    log_ += '\n';
}

const SoftGlyph* GenericEngine::get_glyph(uint32_t cp, int size) {
    uint64_t key = ((uint64_t)cp << 16) | (uint32_t)(size & 0xFFFF);
    auto it = glyph_cache_.find(key);
    if (it != glyph_cache_.end()) return it->second.width > 0 ? &it->second : nullptr;
    SoftGlyph g;
    bool ok = glyph_ && glyph_(cp, size, g) && g.width > 0 && g.height > 0 &&
              g.alpha.size() >= (size_t)g.width * (size_t)g.height;
    if (!ok) {
        glyph_cache_[key] = SoftGlyph{};
        return nullptr;
    }
    auto res = glyph_cache_.emplace(key, std::move(g));
    return &res.first->second;
}

bool GenericEngine::ensure_image(const std::string& rel) {
    if (img_cache_.count(rel)) return true;
    auto ti = img_tried_.find(rel);
    if (ti != img_tried_.end() && !ti->second) return false;
    std::vector<uint8_t> bytes;
    Image img;
    bool ok = read_file_utf8(src_.root + "/" + rel, bytes) && !bytes.empty() &&
              decode_image_auto(bytes.data(), bytes.size(), img, nullptr) && img.width > 0 && img.height > 0;
    img_tried_[rel] = ok;
    if (!ok) {
        ++stats_.images_failed;
        log_line("image fail: " + rel);
        return false;
    }
    ++stats_.images_loaded;
    log_line("image: " + rel + " " + std::to_string(img.width) + "x" + std::to_string(img.height));
    // 只保留最近 3 张图，避免大目录吃内存
    img_cache_order_.push_back(rel);
    img_cache_[rel] = std::move(img);
    while (img_cache_order_.size() > 3) {
        const std::string victim = img_cache_order_.front();
        img_cache_order_.erase(img_cache_order_.begin());
        if (victim != rel) img_cache_.erase(victim);
    }
    return true;
}

bool GenericEngine::ensure_video(const std::string& rel) {
    if (video_ && video_->rel == rel) return video_->ok;
    video_.reset(new VideoState());
    video_->rel = rel;
    std::vector<uint8_t> bytes;
    if (!read_file_utf8(src_.root + "/" + rel, bytes) || bytes.empty()) {
        log_line("video read fail: " + rel);
        return false;
    }
    const std::string low = to_lower_ascii(rel);
    const bool is_ogv = low.size() >= 4 && low.compare(low.size() - 4, 4, ".ogv") == 0;
    const uint8_t* bgra = nullptr;
    std::string verr;
    if (is_ogv) {
        video_->kind = VideoState::OGV;
        video_->ogv.reset(new OgvVideoFile());
        if (video_->ogv->open(bytes, &verr) && video_->ogv->decode_next()) {
            bgra = video_->ogv->frame_bgra();
            video_->w = video_->ogv->width();
            video_->h = video_->ogv->height();
            video_->fps = video_->ogv->fps() > 1.0 ? video_->ogv->fps() : 25.0;
            video_->ok = bgra != nullptr && video_->w > 0 && video_->h > 0;
        }
    } else {
        video_->kind = VideoState::MP4;
        video_->mp4.reset(new Mp4VideoFile());
        if (video_->mp4->open(bytes, &verr) && video_->mp4->decode_next()) {
            bgra = video_->mp4->frame_bgra();
            video_->w = video_->mp4->width();
            video_->h = video_->mp4->height();
            video_->fps = video_->mp4->fps() > 1.0 ? video_->mp4->fps() : 30.0;
            video_->ok = bgra != nullptr && video_->w > 0 && video_->h > 0;
        }
    }
    if (!video_->ok) {
        log_line("video fail: " + rel + (verr.empty() ? std::string() : " (" + verr + ")"));
        return false;
    }
    video_->frame_ms = 1000.0 / video_->fps;
    video_->accum_ms = 0.0;
    video_->frame.width = video_->w;
    video_->frame.height = video_->h;
    video_->frame.has_alpha = false;
    video_->frame.bgra.assign(bgra, bgra + (size_t)video_->w * (size_t)video_->h * 4);
    video_->frames_decoded = 1;
    ++stats_.videos_played;
    log_line("video: " + rel + " " + std::to_string(video_->w) + "x" + std::to_string(video_->h) + " @" +
             std::to_string((int)(video_->fps + 0.5)) + "fps " + (is_ogv ? "ogv" : "mp4"));
    return true;
}

void GenericEngine::pump_video() {
    if (!video_ || !video_->ok || video_->finished) return;
    // 固定按 60fps 步进累加时间（与 player 主循环一致）
    video_->accum_ms += 1000.0 / 60.0;
    if (video_->accum_ms < video_->frame_ms) return;
    video_->accum_ms -= video_->frame_ms;
    if (video_->accum_ms > video_->frame_ms * 2.0) video_->accum_ms = 0.0;
    const uint8_t* bgra = nullptr;
    if (video_->kind == VideoState::MP4) {
        if (!video_->mp4->finished() && video_->mp4->decode_next()) bgra = video_->mp4->frame_bgra();
        else video_->finished = true;
    } else {
        if (!video_->ogv->finished() && video_->ogv->decode_next()) bgra = video_->ogv->frame_bgra();
        else video_->finished = true;
    }
    if (bgra && video_->w > 0 && video_->h > 0) {
        video_->frame.width = video_->w;
        video_->frame.height = video_->h;
        video_->frame.has_alpha = false;
        video_->frame.bgra.assign(bgra, bgra + (size_t)video_->w * (size_t)video_->h * 4);
        ++video_->frames_decoded;
    }
}

void GenericEngine::advance_scene(int delta) {
    if (scenes_.empty()) return;
    const int n = (int)scenes_.size();
    scene_ = (scene_ + delta) % n;
    if (scene_ < 0) scene_ += n;
    fade_ = 0;
    auto_timer_ = 0;
    video_.reset();
}

void GenericEngine::input(int action, bool down) {
    if (!down || scenes_.empty()) return;
    if (action == 2 || action == 1) advance_scene(-1);  // 上/取消：上一场景
    else advance_scene(1);                              // 确认/滚轮下：下一场景
}

void GenericEngine::set_pointer(int x, int y) {
    pointer_x_ = x;
    pointer_y_ = y;
    pointer_valid_ = true;
}

void GenericEngine::pump_audio(AudioChunk& audio) {
    if (!bgm_.playing || bgm_.pcm.frames() == 0) return;
    const OggPcm& pcm = bgm_.pcm;
    const size_t total = pcm.frames();
    const int sr = pcm.sample_rate > 0 ? pcm.sample_rate : 44100;
    const size_t frames = (size_t)sr * 16 / 1000;
    audio.sample_rate = sr;
    audio.channels = 2;
    audio.pcm.reserve(frames * 2);
    for (size_t i = 0; i < frames; ++i) {
        size_t idx = bgm_.pos % total;
        for (int c = 0; c < 2; ++c) {
            int sc = std::min(c, pcm.channels - 1);
            audio.pcm.push_back(pcm.pcm[idx * (size_t)pcm.channels + (size_t)sc]);
        }
        ++bgm_.pos;
    }
}

void GenericEngine::render(Frame& frame) {
    surface_.clear(13, 14, 20);
    const Scene& sc = scenes_[(size_t)std::clamp(scene_, 0, (int)scenes_.size() - 1)];
    auto draw_contained = [&](const Image& img, uint8_t opacity) {
        if (img.width <= 0 || img.height <= 0) return;
        const double fx = (double)width_ / img.width, fy = (double)height_ / img.height;
        const double f = std::min(fx, fy);
        int dw = std::max(1, (int)(img.width * f));
        int dh = std::max(1, (int)(img.height * f));
        int dx = (width_ - dw) / 2, dy = (height_ - dh) / 2;
        surface_.blit_bgra_scaled(img, dx, dy, dw, dh, opacity);
    };
    if (sc.is_video) {
        if (video_ && video_->rel == sc.rel && video_->ok && video_->frame.width > 0) {
            draw_contained(video_->frame, 255);
        } else if (glyph_) {
            SoftTextStyle st;
            st.size = font_size_;
            st.r = 200; st.g = 200; st.b = 208;
            st.shadow = true;
            soft_draw_text(surface_, glyph_, "无法解码视频: " + sc.rel, 60, height_ / 2 - font_size_, width_ - 120,
                           st, 2);
        }
    } else if (!sc.is_text) {
        if (ensure_image(sc.rel)) {
            const Image& img = img_cache_[sc.rel];
            const uint8_t op = (uint8_t)std::clamp(255 * fade_ / kFadeFrames, 0, 255);
            draw_contained(img, op);
        } else if (glyph_) {
            SoftTextStyle st;
            st.size = font_size_;
            st.r = 200; st.g = 200; st.b = 208;
            st.shadow = true;
            soft_draw_text(surface_, glyph_, "无法解码图片: " + sc.rel, 60, height_ / 2 - font_size_, width_ - 120,
                           st, 2);
        }
    } else {
        const int margin = width_ >= 1400 ? 96 : 64;
        SoftTextStyle st;
        st.size = font_size_;
        st.r = 232; st.g = 234; st.b = 240;
        st.line_height = std::max(font_size_ + 8, (int)(font_size_ * 1.5));
        st.shadow = true;
        if (glyph_) soft_draw_text(surface_, glyph_, sc.text, margin, 76, width_ - margin * 2, st, 0);
    }
    // 顶部信息条
    surface_.fill_rect(0, 0, width_, 44, 6, 8, 14, 185);
    // 底部操作提示条：按画布宽度选字号/文案并居中，避免小画布被裁掉或挡住进度条
    const int hint_size = width_ >= 1200 ? 18 : 15;
    const std::string hint_text = width_ >= 1000
        ? "点击 / 确认键 切换 · 滚轮 / 取消键 返回 · Ctrl 自动播放"
        : "点击/确认切换 · 滚轮/取消返回 · Ctrl 自动";
    auto est_width = [](const std::string& s, int sz) {
        int w = 0;
        for (size_t i = 0; i < s.size();) {
            unsigned char c = (unsigned char)s[i];
            uint32_t cp = c;
            int n = 1;
            if (c >= 0xF0) { cp = c & 0x07; n = 4; }
            else if (c >= 0xE0) { cp = c & 0x0F; n = 3; }
            else if (c >= 0xC0) { cp = c & 0x1F; n = 2; }
            if (i + (size_t)n > s.size()) break;
            for (int k = 1; k < n; ++k) cp = (cp << 6) | ((unsigned char)s[i + (size_t)k] & 0x3F);
            i += (size_t)n;
            if (cp >= 0x2E80) w += sz;
            else if (cp == ' ') w += sz / 3;
            else w += (int)(sz * 0.56f);
        }
        return w;
    };
    const int hint_bar_h = hint_size + 12;
    const int hint_y = height_ - 4 - hint_bar_h;
    surface_.fill_rect(0, hint_y, width_, hint_bar_h, 6, 8, 14, 170);
    if (glyph_) {
        SoftTextStyle hs;
        hs.size = 20;
        hs.r = 225; hs.g = 230; hs.b = 240;
        hs.shadow = true;
        std::string head = "通用模式 | " + title_;
        if (!scenes_.empty()) head += " | " + std::to_string(scene_ + 1) + "/" + std::to_string(scenes_.size());
        if (!sc.label.empty()) head += " | " + sc.label;
        soft_draw_text(surface_, glyph_, head, 16, 11, width_ - 32, hs, 1);
        SoftTextStyle hint;
        hint.size = hint_size;
        hint.r = 190; hint.g = 200; hint.b = 220;
        hint.shadow = true;
        int hx = std::max(16, (width_ - est_width(hint_text, hint_size)) / 2);
        soft_draw_text(surface_, glyph_, hint_text, hx, hint_y + 5, width_ - 32, hint, 1);
    }
    // 底部进度条
    surface_.fill_rect(0, height_ - 4, width_, 4, 32, 34, 46, 255);
    if (!scenes_.empty()) {
        int pw = (int)((int64_t)width_ * (scene_ + 1) / (int)scenes_.size());
        surface_.fill_rect(0, height_ - 4, std::max(2, pw), 4, 92, 168, 255, 255);
    }
    if (fade_ < kFadeFrames) ++fade_;
    surface_.to_frame(frame);
}

bool GenericEngine::step(Frame& frame, AudioChunk& audio) {
    if (!running_) {
        err_ = "generic: not started";
        return false;
    }
    if (scenes_.empty()) {
        err_ = "generic: no scenes";
        return false;
    }
    const Scene& sc = scenes_[(size_t)std::clamp(scene_, 0, (int)scenes_.size() - 1)];
    if (sc.is_video) {
        if (!video_ || video_->rel != sc.rel) ensure_video(sc.rel);
        pump_video();
    }
    if (auto_click_ && !sc.is_video) {
        const int interval = sc.is_text ? 240 : auto_interval_;
        if (++auto_timer_ >= interval) advance_scene(1);
    }
    render(frame);
    pump_audio(audio);
    if (sc.is_video && scenes_.size() > 1 && (!video_ || !video_->ok || video_->finished)) {
        advance_scene(1);  // 视频播完/解码失败自动进入下一场景
    }
    status_ = "generic scene=" + std::to_string(scene_ + 1) + "/" + std::to_string(scenes_.size()) +
              " loaded=" + std::to_string(stats_.images_loaded) + " failed=" + std::to_string(stats_.images_failed);
    return true;
}

REGISTER_ENGINE(GenericEngine, "generic", "通用引擎 (Generic)")

}  // namespace vgemu
