// VGEmu — SiglusEngine (Rewrite+ 汉化版) 运行时原型
//
// 真实数据来源：Scene.chs（加密压缩字节码与 UTF-16LE 中文文本）、Gameexe.chs、g00/*.g00、bgm/*.ogg。
// 本文件有意保持自包含、只依赖公共头与 vgemu::siglus_format；不触碰平台播放器。
// 覆盖范围与限制见 core/tests/harness_siglus.cpp 末尾注释及交付汇报。
#include "vgemu/siglus_engine.h"
#include "vgemu/audio.h"
#include "vgemu/fsutil.h"
#include "vgemu/game_config.h"
#include "vgemu/ogv_video.h"
#include "vgemu/siglus_format.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

extern "C" {
#include <ogg/ogg.h>
#include <theora/codec.h>
#include <theora/theoradec.h>
}

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace vgemu {
namespace {

using siglus::Bytes;
using siglus::Scene;
using siglus::G00Cut;

std::wstring widen(const std::string& s) {
#ifdef _WIN32
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring r(size_t(std::max(0, n)), L'\0');
    if (n) MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), r.data(), n);
    return r;
#else
    (void)s;
    return {};
#endif
}

std::string upper_ascii(std::string s) {
    for (char& c : s)
        if (c >= 'a' && c <= 'z') c = char(c - 'a' + 'A');
    return s;
}

// Gameexe 配置按行解析为 "小写键=值"（跳过凭证类条目，绝不记录或使用）。
std::vector<std::string> parse_config(const std::string& text) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(pos, end - pos);
        pos = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
        if (line.empty() || line[0] != '#') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = siglus::lower_ascii(line.substr(1, eq - 1));
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.pop_back();
        if (key.rfind("twitter.", 0) == 0 || key.find("api_key") != std::string::npos ||
            key.find("api_secret") != std::string::npos)
            continue;
        std::string val = line.substr(eq + 1);
        size_t a = val.find_first_not_of(" \t");
        if (a == std::string::npos) continue;
        val.erase(0, a);
        while (!val.empty() && (val.back() == ' ' || val.back() == '\t')) val.pop_back();
        size_t q = val.find_first_of("\"'");
        if (q != std::string::npos) {
            size_t e = val.find(val[q], q + 1);
            if (e != std::string::npos) val = val.substr(q + 1, e - q - 1);
        }
        out.push_back(key + "=" + val);
    }
    return out;
}
std::string cfg_get(const std::vector<std::string>& c, const std::string& key, const std::string& def = {}) {
    std::string p = siglus::lower_ascii(key) + "=";
    for (const auto& s : c)
        if (s.compare(0, p.size(), p) == 0) return s.substr(p.size());
    return def;
}
bool cfg_has(const std::vector<std::string>& c, const std::string& key) {
    std::string p = siglus::lower_ascii(key) + "=";
    for (const auto& s : c)
        if (s.compare(0, p.size(), p) == 0) return true;
    return false;
}
int parse_int(const std::string& s, int def) {
    if (s.empty()) return def;
    char* end = nullptr;
    long v = std::strtol(s.c_str(), &end, 10);
    if (end == s.c_str() || v < -1000000 || v > 1000000) return def;
    return int(v);
}
std::pair<int, int> parse_pair(const std::string& s, int da, int db) {
    size_t comma = s.find(',');
    if (comma == std::string::npos) return {parse_int(s, da), db};
    return {parse_int(s.substr(0, comma), da), parse_int(s.substr(comma + 1), db)};
}
// 从 TTF/OTF/TTC sfnt 的 'name' 表读取字体族名（优先 nameID=1；Windows Unicode UTF-16BE 或 Mac Roman）。
std::string ttf_family_name(const Bytes& b) {
    auto u16 = [&](size_t p) -> uint32_t { return p + 2 <= b.size() ? (uint32_t(b[p]) << 8) | b[p + 1] : 0; };
    auto u32 = [&](size_t p) -> uint32_t { return p + 4 <= b.size() ? (uint32_t(b[p]) << 24) | (uint32_t(b[p + 1]) << 16) | (uint32_t(b[p + 2]) << 8) | b[p + 3] : 0; };
    if (b.size() < 12) return {};
    size_t base = 0;
    if (std::memcmp(b.data(), "ttcf", 4) == 0) {
        if (b.size() < 16) return {};
        base = u32(12);
        if (base + 12 > b.size()) return {};
    }
    const uint32_t ver = u32(base);
    if (ver != 0x00010000u && std::memcmp(b.data() + base, "OTTO", 4) != 0 && std::memcmp(b.data() + base, "true", 4) != 0) return {};
    const uint32_t ntables = u16(base + 4);
    std::string best_win, best_mac;
    for (uint32_t i = 0; i < ntables && i < 512; ++i) {
        const size_t rec = base + 12 + size_t(i) * 16;
        if (rec + 16 > b.size()) break;
        if (std::memcmp(b.data() + rec, "name", 4) != 0) continue;
        const size_t noff = u32(rec + 8), nlen = u32(rec + 12);
        if (noff > b.size() || nlen > b.size() - noff || nlen < 6) break;
        const size_t count = u16(noff + 2), soff = noff + u16(noff + 4);
        for (size_t k = 0; k < count; ++k) {
            const size_t r = noff + 6 + k * 12;
            if (r + 12 > noff + nlen) break;
            const uint32_t plat = u16(r), enc = u16(r + 2), lang = u16(r + 4), nid = u16(r + 6);
            const size_t len = u16(r + 8), off = soff + u16(r + 10);
            if (nid != 1 && nid != 16) continue;
            if (off > b.size() || len > b.size() - off) continue;
            std::string name;
            if (plat == 3 || plat == 0) {  // UTF-16BE
                for (size_t q = 0; q + 1 < len; q += 2) {
                    uint32_t cp = (uint32_t(b[off + q]) << 8) | b[off + q + 1];
                    if (cp >= 0xd800 && cp <= 0xdbff && q + 3 < len) {
                        uint32_t lo = (uint32_t(b[off + q + 2]) << 8) | b[off + q + 3];
                        cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00); q += 2;
                    }
                    if (cp < 0x80) name.push_back(char(cp));
                    else if (cp < 0x800) { name.push_back(char(0xc0 | (cp >> 6))); name.push_back(char(0x80 | (cp & 63))); }
                    else if (cp < 0x10000) { name.push_back(char(0xe0 | (cp >> 12))); name.push_back(char(0x80 | ((cp >> 6) & 63))); name.push_back(char(0x80 | (cp & 63))); }
                    else { name.push_back(char(0xf0 | (cp >> 18))); name.push_back(char(0x80 | ((cp >> 12) & 63))); name.push_back(char(0x80 | ((cp >> 6) & 63))); name.push_back(char(0x80 | (cp & 63))); }
                }
                if (!name.empty() && nid == 1) best_win = name;
            } else if (plat == 1 && best_mac.empty()) {
                for (size_t q = 0; q < len; ++q) name.push_back(char(b[off + q] & 0x7f));
                if (nid == 1) best_mac = name;
            }
            (void)enc; (void)lang;
        }
        break;
    }
    return !best_win.empty() ? best_win : best_mac;
}
bool utf8_cont(unsigned char c) { return (c & 0xC0) == 0x80; }
size_t utf8_count(const std::string& s) {
    size_t n = 0;
    for (unsigned char c : s) if (!utf8_cont(c)) ++n;
    return n;
}
// 取前 n 个码点的字节前缀；若 n 超过总码点数，返回整串并把 *complete 置 true。
std::string utf8_prefix(const std::string& s, size_t n, bool* complete = nullptr) {
    size_t seen = 0, i = 0;
    while (i < s.size() && seen < n) {
        ++i;
        while (i < s.size() && utf8_cont((unsigned char)s[i])) ++i;
        ++seen;
    }
    if (complete) *complete = (i >= s.size());
    return s.substr(0, i);
}

std::vector<std::string>& chs_hit_list();
// 资源读取：GameSource 抽象（桌面=本地目录，iOS=沙盒/解包回调）。
// 尝试原样、全小写、全大写三种大小写，兼容脚本里小写引用与 Windows 混排文件名（iOS 大小写敏感卷）。
bool read_resource(const GameSource& src, const std::string& raw, Bytes& out, std::string* chosen = nullptr) {
    if (!src.read_file || raw.empty() || raw.size() > 512) return false;
    std::string name = raw;
    std::replace(name.begin(), name.end(), '\\', '/');
    if (name.find("..") != std::string::npos) return false;
    size_t slash = name.rfind('/');
    std::string dir = slash == std::string::npos ? "" : name.substr(0, slash + 1);
    std::string file = slash == std::string::npos ? name : name.substr(slash + 1);
    std::vector<std::string> bases;
    auto add_raw = [&](const std::string& b) {
        if (b.empty()) return;
        for (const auto& x : bases)
            if (x == b) return;
        bases.push_back(b);
    };
    // 补丁优先：汉化/字体/修正补丁以同名 .chs 覆盖 g00 资源（如 ef_title_logo.g00 → ef_title_logo.chs）。
    // 每次查资源时先尝试 .chs 覆盖文件，再回退原版资源；不修改游戏目录。
    auto add = [&](const std::string& b) {
        if (b.empty()) return;
        std::string lo = siglus::lower_ascii(b);
        size_t slash = lo.rfind('/');
        size_t dot = lo.rfind('.');
        if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
            std::string ext = lo.substr(dot);
            if (ext == ".g00") {
                std::string stem = b.substr(0, dot);
                add_raw(stem + ".chs");
                add_raw(siglus::lower_ascii(stem) + ".chs");
                // 补丁可能以同名 .g01 提供覆盖/修订版 g00（如在月 EVB 汉化补丁 g00/_mj_SE*.g01）；
                // 补丁优先：存在时先读 .g01，再回退原版 .g00。
                add_raw(stem + ".g01");
                add_raw(siglus::lower_ascii(stem) + ".g01");
            } else if (ext == ".chs") {
                add_raw(b);
                return;
            }
        } else if (lo.size() < 4 || lo.compare(lo.size() - 4, 4, ".chs") != 0) {
            // 无扩展名引用（常见于 g00 逻辑名）：先试 <.chs> 覆盖
            if (lo.rfind("g00/", 0) == 0 || lo.rfind("dat/", 0) == 0 || lo.rfind("mov/", 0) == 0 || lo.rfind("bgm/", 0) == 0 || lo.rfind("wav/", 0) == 0 || lo.rfind("koe/", 0) == 0 || lo.rfind("gan/", 0) == 0)
                add_raw(b + ".chs");
        }
        add_raw(b);
    };
    if (!dir.empty()) {
        add(name);
        add(siglus::lower_ascii(name));
        add(upper_ascii(name));
    } else {
        for (const char* d : {"g00/", "bg/", "bgm/", "wav/"}) {
            (void)d;
        }
        add(name);
        add(siglus::lower_ascii(name));
        add(upper_ascii(name));
        if (file.find('.') == std::string::npos) {
            add("g00/" + name + ".g00");
            add("g00/" + siglus::lower_ascii(name) + ".g00");
            add("g00/" + upper_ascii(name) + ".g00");
        } else {
            add("g00/" + name);
            add("g00/" + siglus::lower_ascii(name));
            add("g00/" + upper_ascii(name));
        }
    }
    for (const auto& p : bases)
        if (src.read_file(p, out)) {
            std::string lo = siglus::lower_ascii(p);
            const bool is_chs = lo.size() >= 4 && lo.compare(lo.size() - 4, 4, ".chs") == 0;
            const bool is_g01 = lo.size() >= 4 && lo.compare(lo.size() - 4, 4, ".g01") == 0;
            if (is_chs || is_g01) {
                auto& hits = chs_hit_list();
                if (std::find(hits.begin(), hits.end(), p) == hits.end()) hits.push_back(p);
            }
            if (chosen) *chosen = p;
            return true;
        }
    return false;
}
std::vector<std::string>& chs_hit_list() {
    static std::vector<std::string> v;
    return v;
}
std::vector<std::string>& evb_hit_list();
}  // namespace

// ---------- EVB（Enigma Virtual Box）只读虚拟文件系统层 ----------
// 用途：把游戏目录里自带的“EVB 封装汉化补丁 exe”当作最高优先级补丁资源只读挂载
// （Scene.chs→Scene.pck、Gameexe.chs→Gameexe.dat、g00/*.g01、dat 字体）。只解析容器内嵌的
// VFS 表并用 fseek/fread 读取内嵌文件；不执行该 exe、不写入/改动游戏目录、不触碰任何授权/认证。
// 树解析与开源 evbunpack（mos9527，Apache-2.0）的 pe_external_tree 格式一致。
struct EvbEntry {
    std::string path;      // 容器内相对路径（原始大小写）
    uint64_t offset = 0;   // 数据在容器文件中的偏移
    uint64_t stored = 0;   // 存储大小
    uint64_t original = 0; // 原始大小（!= stored 表示压缩，当前样本均为未压缩）
    mutable bool read_hit = false;
    mutable uint64_t read_bytes = 0;
};
struct EvbVfs {
    std::string exe_path;   // 容器 exe 路径（UTF-8）
    std::FILE* fp = nullptr;
    uint64_t file_len = 0;
    uint64_t magic_off = 0;
    uint32_t format_entries = 0;    // VFS 表内文件节点
    uint32_t format_folders = 0;
    std::vector<EvbEntry> entries;
    std::unordered_map<std::string, size_t> index;  // 小写相对路径 → entries 下标
    std::vector<std::string> warnings;
    ~EvbVfs() { if (fp) std::fclose(fp); }

    bool pread(uint64_t off, void* buf, size_t n) const {
        if (!fp || off > file_len || uint64_t(n) > file_len - off) return false;
#ifdef _WIN32
        if (_fseeki64(fp, (__int64)off, SEEK_SET) != 0) return false;
#else
        if (fseeko(fp, (off_t)off, SEEK_SET) != 0) return false;
#endif
        return std::fread(buf, 1, n, fp) == n;
    }
    static std::string norm_key(std::string s) {
        std::replace(s.begin(), s.end(), '\\', '/');
        while (!s.empty() && s[0] == '/') s.erase(0, 1);
        while (!s.empty() && s.back() == '/') s.pop_back();
        return siglus::lower_ascii(s);
    }
    // 解析 main 节点之后的一张 VFS 表。成功返回 true 并填充 entries/index。
    bool parse_at(uint64_t magic) {
        static const char kMagic[4] = {'E', 'V', 'B', '\0'};
        uint8_t hdr[80];
        if (!pread(magic, hdr, sizeof hdr)) return false;
        if (std::memcmp(hdr, kMagic, 4) != 0) return false;
        const uint32_t main_size = siglus::le32(hdr + 64);
        const uint32_t main_objects = siglus::le32(hdr + 76);
        if (main_size < 16 || main_size > 256u * 1024 * 1024 || main_objects == 0 || main_objects > 65536) return false;
        uint64_t abs_offset = magic + 80 + main_size - 12;  // 与 evbunpack 的 abs_offset 定义一致
        struct Node { uint32_t hdr_size = 0, objects = 0; std::string name; uint8_t type = 0; uint64_t offset = 0, stored = 0, original = 0; };
        std::vector<Node> nodes;
        nodes.reserve(4096);
        uint64_t cur = magic + 79;  // 与 evbunpack 一致：读完 main 节点后回退 1 字节再读首个子节点
        uint32_t max_objects = 0, current = 0;
        const uint32_t kMaxNodes = 100000;
        while (nodes.size() < kMaxNodes) {
            uint8_t hb[16];
            if (!pread(cur, hb, sizeof hb)) break;
            cur += 16;
            Node nd;
            nd.hdr_size = siglus::le32(hb);
            nd.objects = siglus::le32(hb + 12);
            // 文件名：UTF-16LE，以 0x0000 结尾；随后 1 字节类型
            std::vector<uint8_t> nb;
            bool name_ok = true;
            for (;;) {
                uint8_t pair[2];
                if (nb.size() > 1024 || !pread(cur, pair, 2)) { name_ok = false; break; }
                cur += 2;
                if (pair[0] == 0 && pair[1] == 0) break;
                nb.push_back(pair[0]); nb.push_back(pair[1]);
            }
            if (!name_ok) break;
            uint8_t tb = 0;
            if (!pread(cur, &tb, 1)) break;
            cur += 1;
            nd.type = tb;
            nd.name = siglus::utf16le(nb.data(), nb.size() / 2);
            if (tb == 2) {  // FILE：可选文件节点 53 字节（2s, orig, 4s, 3×8s, 15s, stored）
                uint8_t fb[53];
                if (!pread(cur, fb, sizeof fb)) break;
                cur += 53;
                nd.original = siglus::le32(fb + 2);
                nd.stored = siglus::le32(fb + 49);  // 2s, orig, 4s, 3×8s, 15s, stored（共 53 字节）
                nd.offset = abs_offset;
                abs_offset += nd.stored;
                ++current;
            } else if (tb == 3) {  // FOLDER：跳过 25 字节
                if (cur + 25 > file_len) break;
                cur += 25;
                max_objects += nd.objects;
                ++current;
            } else {
                break;  // 非文件/目录节点：表结束
            }
            nodes.push_back(std::move(nd));
            if (current > max_objects && max_objects > 0) break;
        }
        if (nodes.size() < 2) return false;
        // 按 evbunpack traverse_next_node 的 DFS 语义还原相对路径
        std::vector<EvbEntry> found;
        size_t idx = 0;
        bool bad = false;
        std::function<void(uint32_t, const std::string&)> level = [&](uint32_t count, const std::string& prefix) {
            for (uint32_t k = 0; k < count && !bad; ++k) {
                if (idx >= nodes.size()) { bad = true; return; }
                Node& nd = nodes[idx++];
                if (nd.type == 3) {
                    std::string nm = nd.name;
                    if (nm == "%DEFAULT FOLDER%") nm.clear();
                    if (nm.empty()) { level(nd.objects, prefix); continue; }
                    if (nm.find("..") != std::string::npos || nm.find('/') != std::string::npos || nm.find('\\') != std::string::npos || nm.find(':') != std::string::npos) { bad = true; return; }
                    level(nd.objects, prefix + nm + "/");
                } else if (nd.type == 2) {
                    if (nd.name.empty() || nd.name == "." || nd.name == ".." || nd.name.find('/') != std::string::npos ||
                        nd.name.find('\\') != std::string::npos || nd.name.find(':') != std::string::npos) { bad = true; return; }
                    EvbEntry e;
                    e.path = prefix + nd.name;
                    e.offset = nd.offset; e.stored = nd.stored; e.original = nd.original;
                    found.push_back(std::move(e));
                } else { bad = true; return; }
            }
        };
        level(main_objects, "");
        if (bad || idx != nodes.size() || found.empty()) return false;
        entries = std::move(found);
        index.clear();
        format_entries = format_folders = 0;
        for (size_t i = 0; i < entries.size(); ++i) {
            index[norm_key(entries[i].path)] = i;
            ++format_entries;
        }
        magic_off = magic;
        return true;
    }
    bool open(const std::string& path_utf8) {
        exe_path = path_utf8;
        fp = open_file_utf8(path_utf8, "rb");
        if (!fp) return false;
        if (!file_size_utf8(path_utf8, file_len) || file_len < 1024) { std::fclose(fp); fp = nullptr; return false; }
        // 在文件中查找 EVB\0 魔数（文件体积可达百 MB，分块扫描 + 3 字节重叠）
        const size_t kChunk = 1u << 20;
        std::vector<uint8_t> buf(kChunk + 8);
        uint64_t pos = 0;
        bool ok = false;
        while (pos < file_len && !ok) {
            size_t want = size_t(std::min<uint64_t>(kChunk + 3, file_len - pos));
            if (!pread(pos, buf.data(), want)) break;
            for (size_t i = 0; i + 4 <= want;) {
                if (buf[i] == 'E' && buf[i + 1] == 'V' && buf[i + 2] == 'B' && buf[i + 3] == 0) {
                    if (parse_at(pos + i)) { ok = true; break; }
                    i += 4;
                } else {
                    ++i;
                }
            }
            if (want <= 3) break;
            pos += want - 3;
        }
        if (!ok) {
            std::fclose(fp); fp = nullptr;
            entries.clear(); index.clear();
        }
        return ok;
    }
    bool has(const std::string& rel) const { return index.count(norm_key(rel)) != 0; }
    // 只读读取一个内嵌文件；compressed 置 true 表示命中但为 aPLib 分块压缩（当前实现不展开）。
    bool read(const std::string& rel, Bytes& out, bool* compressed = nullptr) const {
        if (compressed) *compressed = false;
        auto it = index.find(norm_key(rel));
        if (it == index.end()) return false;
        const EvbEntry& e = entries[it->second];
        if (e.original != e.stored) { if (compressed) *compressed = true; return false; }
        if (e.stored > 512ull * 1024 * 1024) return false;
        out.resize(size_t(e.stored));
        if (e.stored && !pread(e.offset, out.data(), size_t(e.stored))) { out.clear(); return false; }
        e.read_hit = true;
        e.read_bytes += e.stored;
        return true;
    }
};
namespace {
std::vector<std::string>& evb_hit_list() {
    static std::vector<std::string> v;
    return v;
}

// ---------------------------------------------------------------------------
// Siglus OMV 过场/特效动画容器（mov/*.omv）→ 自带 libtheora 解码（含透明视频 alpha 还原）
// 格式事实参考（仅阅读公开资料，未拷贝代码）：
//   N0zoM1z0/siglusengine-reverse-engineering docs/RE_NOTES.md（MIT）；
//   xmoezzz/omvdecoder src/main.rs（无许可，仅作布局事实）。
// OMV 1.1 头（0xa8 字节）：
//   0x00 u32 header_size=0xa8；0x04 u8 major/minor=1.1；0x28 u32 layout mode（1=透明视频，2=普通 YCbCr）；
//   0x2c display width；0x30 display height；0x3c 帧周期(us，33333=30fps)；0x40 Ogg 逻辑流 serial；
//   0x4c Ogg 页索引条数；0x50 帧/seek 记录条数；数据区起点 = 0xa8 + 28*page_count + 32*frame_count，
//   其后即一条标准 Ogg Theora 逻辑流到文件尾（无音轨）。
// mode 1（在月/SSR 的 ef_* 特效用）：Theora 4:4:4 编码高度 = ceil(4*display_h/3)；三个全分辨率平面
//   直接作为 B/G/R（不做 YCbCr 变换），alpha 存在每个平面可见行之后的尾部：组大小 gs = coded_h - H，
//   显示行 y 的 alpha 取 plane[g=min(2,y/gs)] 的第 H + (y - g*gs) 行。
// mode 2（SR_* 等普通视频）：按 BT.601 limited YCbCr→BGRA 不透明输出。
// ---------------------------------------------------------------------------
struct OmvInfo {
    uint32_t mode = 0, disp_w = 0, disp_h = 0, period_us = 0, serial = 0, page_count = 0, frame_count = 0;
    size_t data_base = 0;
};
bool omv_prepare(const Bytes& raw, OmvInfo& h, Bytes& ogv, std::string& info) {
    if (raw.size() < 0xb0 || siglus::le32(raw.data()) != 0xa8) return false;
    h.mode = siglus::le32(raw.data() + 0x28);
    h.disp_w = siglus::le32(raw.data() + 0x2c);
    h.disp_h = siglus::le32(raw.data() + 0x30);
    h.period_us = siglus::le32(raw.data() + 0x3c);
    h.serial = siglus::le32(raw.data() + 0x40);
    h.page_count = siglus::le32(raw.data() + 0x4c);
    h.frame_count = siglus::le32(raw.data() + 0x50);
    if (h.page_count > 200000 || h.frame_count > 200000) return false;
    uint64_t d64 = 0xa8ull + 28ull * h.page_count + 32ull * h.frame_count;
    size_t d = 0;
    if (d64 + 4 <= raw.size() && std::memcmp(raw.data() + d64, "OggS", 4) == 0) d = size_t(d64);
    else {
        for (size_t i = 0xa8; i + 4 <= raw.size(); ++i)
            if (raw[i] == 'O' && raw[i + 1] == 'g' && raw[i + 2] == 'g' && raw[i + 3] == 'S') { d = i; break; }
    }
    if (!d) return false;
    h.data_base = d;
    ogv.assign(raw.begin() + long(d), raw.end());
    char buf[160];
    std::snprintf(buf, sizeof buf, "mode=%u disp=%ux%u pages=%u frames=%u ogv_bytes=%zu data_base=0x%zx",
                  h.mode, h.disp_w, h.disp_h, h.page_count, h.frame_count, ogv.size(), d);
    info = buf;
    return true;
}

struct OmvPacket { std::vector<uint8_t> data; int64_t granule = -1; bool eos = false; };
// 从 Ogg 页流抽取指定 serial 的完整包（lacing/续包重组；Ogg 封装方式与 core/src/ogv_video.cpp 相同）
bool omv_ogg_packets(const Bytes& ogv, uint32_t want_serial, std::vector<OmvPacket>& out, uint32_t* serial_out) {
    auto rd32 = [](const uint8_t* p) { return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24); };
    auto rd64 = [](const uint8_t* p) { uint64_t v = 0; for (int i = 7; i >= 0; --i) v = (v << 8) | p[i]; return int64_t(v); };
    size_t pos = 0;
    uint32_t serial = want_serial;
    bool have = want_serial != 0;
    std::vector<uint8_t> cur;
    int pages = 0;
    while (pos + 27 <= ogv.size()) {
        if (std::memcmp(ogv.data() + pos, "OggS", 4) != 0) {
            const uint8_t* q = (const uint8_t*)std::memchr(ogv.data() + pos + 1, 'O', ogv.size() - pos - 1);
            if (!q) break;
            pos = size_t(q - ogv.data());
            continue;
        }
        uint8_t htype = ogv[pos + 5];
        int64_t gran = rd64(ogv.data() + pos + 6);
        uint32_t s = rd32(ogv.data() + pos + 14);
        uint8_t nseg = ogv[pos + 26];
        if (pos + 27 + size_t(nseg) > ogv.size()) break;
        const uint8_t* lace = ogv.data() + pos + 27;
        size_t payload = pos + 27 + nseg, total = 0;
        for (int i = 0; i < nseg; ++i) total += lace[i];
        if (payload + total > ogv.size()) break;
        if (!have && (htype & 0x02) && nseg > 0 && lace[0] >= 7 && total >= 7 && ogv[payload] == 0x80 &&
            std::memcmp(ogv.data() + payload + 1, "theora", 6) == 0) {
            have = true;
            serial = s;
        }
        if (have && s == serial) {
            if (!(htype & 0x01)) cur.clear();
            size_t off = 0;
            for (int i = 0; i < nseg; ++i) {
                size_t seg = lace[i];
                cur.insert(cur.end(), ogv.data() + payload + off, ogv.data() + payload + off + seg);
                off += seg;
                if (seg < 255) {
                    OmvPacket p;
                    p.data.swap(cur);
                    p.eos = (htype & 0x04) != 0 && i == nseg - 1;
                    p.granule = (i == nseg - 1) ? gran : -1;
                    out.push_back(std::move(p));
                    cur.clear();
                }
            }
        }
        pos = payload + total;
        ++pages;
    }
    if (!have) return false;
    if (serial_out) *serial_out = serial;
    return !out.empty();
}

// 自带 Theora 解码：输出原始平面（Y/Cb/Cr 各自连续存放），由调用方按 OMV mode 组装 BGRA。
class OmvTheoraDecoder {
public:
    ~OmvTheoraDecoder() { clear(); }
    void clear() {
        if (dec) { th_decode_free(dec); dec = nullptr; }
        if (setup) { th_setup_free(setup); setup = nullptr; }
        th_comment_clear(&comment);
        th_info_clear(&info);
        packets.clear();
        next_packet = 0;
    }
    bool open(const Bytes& ogv, uint32_t serial_hint, std::string* err) {
        clear();
        std::vector<OmvPacket> all;
        uint32_t serial = 0;
        if (!omv_ogg_packets(ogv, serial_hint, all, &serial)) { if (err) *err = "ogg: no theora stream"; return false; }
        th_info_init(&info);
        th_comment_init(&comment);
        int ret = 1;
        size_t i = 0;
        for (; i < all.size() && ret != 0; ++i) {
            ogg_packet op{};
            op.packet = all[i].data.data();
            op.bytes = long(all[i].data.size());
            op.b_o_s = (i == 0) ? 1 : 0;
            op.e_o_s = all[i].eos ? 1 : 0;
            op.granulepos = all[i].granule;
            op.packetno = ogg_int64_t(i);
            ret = th_decode_headerin(&info, &comment, &setup, &op);
            if (ret < 0) { if (err) *err = "theora: bad header"; return false; }
        }
        if (!setup || info.frame_width == 0 || info.frame_height == 0) { if (err) *err = "theora: missing headers"; return false; }
        dec = th_decode_alloc(&info, setup);
        if (!dec) { if (err) *err = "theora: decode alloc failed"; return false; }
        for (; i < all.size(); ++i) packets.push_back(std::move(all[i]));
        fps = (info.fps_numerator > 0 && info.fps_denominator > 0) ? double(info.fps_numerator) / double(info.fps_denominator) : 30.0;
        return true;
    }
    bool decode_next() {
        if (!dec) return false;
        while (next_packet < packets.size()) {
            const OmvPacket& pk = packets[next_packet++];
            ogg_packet op{};
            op.packet = const_cast<unsigned char*>(pk.data.data());
            op.bytes = long(pk.data.size());
            op.e_o_s = pk.eos ? 1 : 0;
            op.granulepos = pk.granule;
            op.packetno = ogg_int64_t(next_packet + 3);
            ogg_int64_t gp = -1;
            int r = th_decode_packetin(dec, &op, &gp);
            if (r < 0) continue;
            th_ycbcr_buffer buf;
            std::memset(buf, 0, sizeof buf);
            if (th_decode_ycbcr_out(dec, buf) != 0) continue;
            for (int pl = 0; pl < 3; ++pl) {
                int w = buf[pl].width, h = buf[pl].height;
                plane[pl].assign(size_t(w) * size_t(h), 0);
                pw[pl] = w; ph[pl] = h;
                for (int y = 0; y < h; ++y)
                    std::memcpy(plane[pl].data() + size_t(y) * w, buf[pl].data + size_t(y) * buf[pl].stride, size_t(w));
            }
            ++decoded_count;
            return true;
        }
        return false;
    }
    void rewind() {
        if (!dec) return;
        th_decode_free(dec);
        dec = th_decode_alloc(&info, setup);
        next_packet = 0;
        decoded_count = 0;
    }
    th_info info{};
    double fps = 30.0;
    int decoded_count = 0;
    std::vector<uint8_t> plane[3];
    int pw[3] = {0, 0, 0}, ph[3] = {0, 0, 0};
private:
    th_comment comment{};
    th_setup_info* setup = nullptr;
    th_dec_ctx* dec = nullptr;
    std::vector<OmvPacket> packets;
    size_t next_packet = 0;
};

// 把一帧 Theora 平面按 OMV mode 组装为 BGRA Image（mode1：直通平面 + 尾部 alpha；其余：BT.601 YCbCr→不透明 BGRA）
bool omv_frame_to_image(const OmvTheoraDecoder& dec, const OmvInfo& h, Image& out, bool* has_alpha) {
    const int fw = int(dec.info.frame_width), fh = int(dec.info.frame_height);
    if (!fw || !fh || dec.plane[0].empty()) return false;
    const bool mode1 = h.mode == 1 && dec.info.pixel_fmt == TH_PF_444 && h.disp_w == uint32_t(fw) && h.disp_h > 0 && uint32_t(fh) > h.disp_h;
    if (mode1) {
        const int W = int(h.disp_w), H = int(h.disp_h), gs = fh - H;  // gs = 每平面尾部 alpha 行数
        if (gs <= 0 || 3 * gs < H) return false;
        out.width = W; out.height = H; out.has_alpha = true;
        out.bgra.assign(size_t(W) * size_t(H) * 4, 0);
        for (int y = 0; y < H; ++y) {
            const int g = std::min(2, y / gs);
            const int tail = H + (y - g * gs);
            const uint8_t* pb = dec.plane[0].data() + size_t(y) * fw;        // B
            const uint8_t* pg = dec.plane[1].data() + size_t(y) * fw;        // G
            const uint8_t* pr = dec.plane[2].data() + size_t(y) * fw;        // R
            const uint8_t* pa = (tail < dec.ph[g]) ? dec.plane[g].data() + size_t(tail) * dec.pw[g] : nullptr;
            uint8_t* o = out.bgra.data() + size_t(y) * W * 4;
            for (int x = 0; x < W; ++x) {
                o[x * 4 + 0] = pb[x]; o[x * 4 + 1] = pg[x]; o[x * 4 + 2] = pr[x];
                o[x * 4 + 3] = pa ? pa[x] : 255;
            }
        }
        if (has_alpha) *has_alpha = true;
        return true;
    }
    // 普通视频：pic 区域（pic_width x pic_height）YCbCr → BGRA，不透明
    const int W = int(dec.info.pic_width > 0 ? dec.info.pic_width : fw);
    const int H = int(dec.info.pic_height > 0 ? dec.info.pic_height : fh);
    const int pic_x = int(dec.info.pic_x), pic_y = int(dec.info.pic_y);
    const int fmt = dec.info.pixel_fmt;
    const int sx = (fmt == TH_PF_422 || fmt == TH_PF_420) ? 1 : 0;  // 色度水平/垂直子采样
    const int sy = (fmt == TH_PF_420) ? 1 : 0;
    out.width = W; out.height = H; out.has_alpha = false;
    out.bgra.assign(size_t(W) * size_t(H) * 4, 0);
    for (int y = 0; y < H; ++y) {
        int yy = std::clamp(pic_y + y, 0, dec.ph[0] - 1);
        int cy = std::clamp(sy ? ((pic_y + y) >> 1) : (pic_y + y), 0, dec.ph[1] - 1);
        const uint8_t* yrow = dec.plane[0].data() + size_t(yy) * dec.pw[0];
        const uint8_t* cbrow = dec.plane[1].data() + size_t(cy) * dec.pw[1];
        const uint8_t* crrow = dec.plane[2].data() + size_t(cy) * dec.pw[2];
        uint8_t* o = out.bgra.data() + size_t(y) * W * 4;
        for (int x = 0; x < W; ++x) {
            int xx = std::clamp(pic_x + x, 0, dec.pw[0] - 1);
            int cx = std::clamp(sx ? ((pic_x + x) >> 1) : (pic_x + x), 0, dec.pw[1] - 1);
            int Yv = std::max(0, int(yrow[xx]) - 16);
            int cb = int(cbrow[cx]) - 128, cr = int(crrow[cx]) - 128;
            int r = (298 * Yv + 409 * cr + 128) >> 8;
            int g = (298 * Yv - 100 * cb - 208 * cr + 128) >> 8;
            int b = (298 * Yv + 516 * cb + 128) >> 8;
            o[x * 4 + 0] = uint8_t(std::clamp(b, 0, 255));
            o[x * 4 + 1] = uint8_t(std::clamp(g, 0, 255));
            o[x * 4 + 2] = uint8_t(std::clamp(r, 0, 255));
            o[x * 4 + 3] = 255;
        }
    }
    if (has_alpha) *has_alpha = false;
    return true;
}

// ---------------------------------------------------------------------------
// NWA 音频解码（wav/*.nwa：BGV_* 语音与 se_*.nwa 音效）与 Ogg Vorbis 语音包 OVK（koe/zNNNN.ovk）
// 格式事实参考：
//   N0zoM1z0/siglusengine-reverse-engineering nwa_decoder.c（MIT，Copyright (c) 2026）；
//   Yamato6/VNTools siglus-engine/siglus_audio.py（MIT；其 NWA 源自 GARbro AudioNWA.cs）。
// 下列 C++ 实现按公开格式独立编写并保留来源声明（见 siglus6/SUMMARY.md 许可清单）。
// NWA：44 字节头 + block_offsets[]；每块前导为各通道起始预测样本（8/16bit），其后为 LSB-first 位流：
//   3bit 命令 e；e==7：1bit 为 1→预测值清零，否则大 delta；e∈1..6：小 delta；e==0 且 rle：重复计数。
// OVK：u32 n + n×{u32 压缩长, u32 文件偏移, u32 local_voice_id, u32 解码长度/时长}；每项是一段完整 Ogg Vorbis。
// ---------------------------------------------------------------------------
int nwa_decode_block_ref(const uint8_t* packed, size_t packed_size, uint32_t sample_count, int channels,
                         int bits_per_sample, int compression_level, int use_runlength, uint8_t* output,
                         size_t output_size) {
    // 按 N0zoM1z0/siglusengine-reverse-engineering nwa_decoder.c（MIT）移植的最小块解码器
    struct BitReader { const uint8_t* data; size_t size; size_t bit_position; int failed; };
    auto read_bits = [](BitReader* r, unsigned int count) -> uint32_t {
        uint32_t value = 0;
        if (count > 31 || r->bit_position + count > r->size * 8) { r->failed = 1; return 0; }
        for (unsigned int ob = 0; ob < count; ++ob) {
            size_t bi = r->bit_position >> 3;
            unsigned int ii = (unsigned int)(r->bit_position & 7);
            value |= (uint32_t)((r->data[bi] >> ii) & 1) << ob;
            ++r->bit_position;
        }
        return value;
    };
    int32_t predictors[2] = {0, 0};
    if (!packed || !output || (channels != 1 && channels != 2)) return -1;
    if (bits_per_sample != 8 && bits_per_sample != 16) return -2;
    if (compression_level < 0 || compression_level > 5) return -3;
    size_t bps = (size_t)bits_per_sample / 8, pred_bytes = (size_t)channels * bps;
    if (packed_size < pred_bytes || output_size != (size_t)sample_count * bps) return -4;
    if (bits_per_sample == 8) {
        predictors[0] = packed[0];
        if (channels == 2) predictors[1] = packed[1];
    } else {
        predictors[0] = (int32_t)((uint32_t)packed[0] | ((uint32_t)packed[1] << 8));
        if (channels == 2) predictors[1] = (int32_t)((uint32_t)packed[2] | ((uint32_t)packed[3] << 8));
    }
    BitReader reader{packed + pred_bytes, packed_size - pred_bytes, 0, 0};
    size_t op = 0;
    int channel = 0, runlength = 0;
    for (uint32_t si = 0; si < sample_count; ++si) {
        if (runlength == 0) {
            uint32_t exponent = read_bits(&reader, 3);
            if (reader.failed) return -5;
            if (exponent == 7) {
                if (read_bits(&reader, 1) != 0) predictors[channel] = 0;
                else {
                    unsigned int bit_count = (compression_level >= 3) ? 8u : (unsigned int)(8 - compression_level);
                    unsigned int shift = (compression_level >= 3) ? 9u : (unsigned int)(9 + compression_level);
                    uint32_t sign_mask = (uint32_t)1 << (bit_count - 1), mag_mask = sign_mask - 1;
                    uint32_t value = read_bits(&reader, bit_count);
                    int32_t delta = (int32_t)((value & mag_mask) << shift);
                    predictors[channel] += (value & sign_mask) ? -delta : delta;
                }
            } else if (exponent != 0) {
                unsigned int bit_count = (compression_level >= 3) ? (unsigned int)(compression_level + 3) : (unsigned int)(5 - compression_level);
                unsigned int shift = (compression_level >= 3) ? (unsigned int)(1 + exponent) : (unsigned int)(2 + exponent + compression_level);
                uint32_t sign_mask = (uint32_t)1 << (bit_count - 1), mag_mask = sign_mask - 1;
                uint32_t value = read_bits(&reader, bit_count);
                int32_t delta = (int32_t)((value & mag_mask) << shift);
                predictors[channel] += (value & sign_mask) ? -delta : delta;
            } else if (use_runlength == 1) {
                runlength = (int)read_bits(&reader, 1);
                if (runlength == 1) {
                    runlength = (int)read_bits(&reader, 2);
                    if (runlength == 3) runlength = (int)read_bits(&reader, 8);
                }
            }
            if (reader.failed) return -5;
        } else {
            --runlength;
        }
        if (bits_per_sample == 8) output[op++] = (uint8_t)predictors[channel];
        else { uint16_t smp = (uint16_t)predictors[channel]; output[op++] = (uint8_t)(smp & 0xff); output[op++] = (uint8_t)(smp >> 8); }
        if (channels == 2) channel ^= 1;
    }
    return 0;
}

bool nwa_decode_pcm(const Bytes& d, OggPcm& out) {
    if (d.size() < 44) return false;
    int ch = siglus::le16(d.data()), bps = siglus::le16(d.data() + 2);
    uint32_t rate = siglus::le32(d.data() + 4);
    int32_t level = int32_t(siglus::le32(d.data() + 8)), rle = int32_t(siglus::le32(d.data() + 12));
    uint32_t blocks = siglus::le32(d.data() + 16), pcm_size = siglus::le32(d.data() + 20);
    uint32_t bsize = siglus::le32(d.data() + 32), final_n = siglus::le32(d.data() + 36);
    if (!((ch == 1 || ch == 2) && (bps == 8 || bps == 16) && rate > 0 && rate <= 192000) || pcm_size > 512u * 1024 * 1024) return false;
    out.sample_rate = int(rate);
    out.channels = ch;
    out.pcm.clear();
    if (level == -1) {
        if (d.size() < 44ull + pcm_size) return false;
        out.pcm.resize(pcm_size / 2);
        std::memcpy(out.pcm.data(), d.data() + 44, pcm_size & ~1u);
        return pcm_size / 2 > 0;
    }
    if (level < 0 || level > 5 || blocks == 0 || blocks > 20000000 || 44ull + 4ull * blocks > d.size()) return false;
    size_t bps_bytes = size_t(bps) / 8;
    std::vector<uint8_t> pcm;
    pcm.reserve(pcm_size);
    for (uint32_t i = 0; i < blocks && pcm.size() < pcm_size; ++i) {
        uint32_t start = siglus::le32(d.data() + 44 + 4 * i);
        uint32_t end = (i + 1 < blocks) ? siglus::le32(d.data() + 44 + 4 * (i + 1)) : uint32_t(d.size());
        if (start >= d.size() || end > d.size() || start >= end) return false;
        uint32_t n = (i == blocks - 1 && final_n > 0) ? final_n : bsize;
        if (n == 0 || n > 1u << 24) return false;
        size_t need = size_t(n) * bps_bytes;
        std::vector<uint8_t> blk(need);
        if (nwa_decode_block_ref(d.data() + start, end - start, n, ch, bps, level, rle, blk.data(), blk.size()) != 0) return false;
        size_t take = std::min(blk.size(), pcm_size - pcm.size());
        pcm.insert(pcm.end(), blk.begin(), blk.begin() + long(take));
    }
    if (pcm.size() < pcm_size) return false;
    if (bps == 16) {
        out.pcm.resize(pcm_size / 2);
        std::memcpy(out.pcm.data(), pcm.data(), pcm_size & ~1u);
    } else {
        out.pcm.resize(pcm_size);
        for (size_t i = 0; i < pcm_size; ++i) out.pcm[i] = int16_t((int(pcm[i]) - 128) << 8);
    }
    return !out.pcm.empty();
}

// 最小 RIFF/WAVE PCM 解析（wav/*.wav：se_knock3.wav、se_station_pass.wav）
bool wav_decode_pcm(const Bytes& d, OggPcm& out) {
    if (d.size() < 44 || std::memcmp(d.data(), "RIFF", 4) != 0 || std::memcmp(d.data() + 8, "WAVE", 4) != 0) return false;
    int channels = 0, bits = 0, sr = 0;
    size_t pos = 12, data_off = 0, data_len = 0;
    while (pos + 8 <= d.size()) {
        uint32_t sz = siglus::le32(d.data() + pos + 4);
        if (std::memcmp(d.data() + pos, "fmt ", 4) == 0 && pos + 24 <= d.size()) {
            uint16_t fmt = siglus::le16(d.data() + pos + 8);
            channels = siglus::le16(d.data() + pos + 10);
            sr = int(siglus::le32(d.data() + pos + 12));
            bits = siglus::le16(d.data() + pos + 22);
            if (fmt != 1) return false;
        } else if (std::memcmp(d.data() + pos, "data", 4) == 0) {
            data_off = pos + 8;
            data_len = std::min<size_t>(sz, d.size() - data_off);
            break;
        }
        pos += 8 + size_t(sz) + (sz & 1);
    }
    if (!channels || !sr || !data_off || !data_len) return false;
    out.sample_rate = sr;
    out.channels = channels;
    out.pcm.clear();
    if (bits == 16) {
        out.pcm.resize(data_len / 2);
        std::memcpy(out.pcm.data(), d.data() + data_off, data_len & ~1u);
    } else if (bits == 8) {
        out.pcm.resize(data_len);
        for (size_t i = 0; i < data_len; ++i) out.pcm[i] = int16_t((int(d[data_off + i]) - 128) << 8);
    } else return false;
    return !out.pcm.empty();
}
}  // namespace

struct SiglusEngine::Impl {
    GameSource source;
    std::shared_ptr<EvbVfs> evb;  // 最高优先级补丁资源：EVB 封装的汉化补丁 exe（只读）
    siglus::Key key = siglus::rewrite_key;
    siglus::Archive archive;
    std::vector<std::string> cfg;
    Scene current;
    // ---------- 外置辅助配置（R7-01 game_config 通道）：json 显式 > env 兜底 > 自动；游戏内设置优先 ----------
    vgemu::VgemuConfig game_cfg;
    int cfg_encoding_applied = 0;   // 外置编码实际解码成功的 8-bit 文本源次数（UTF-16LE 游戏内文本不受影响）
    int cfg_font_applied = 0;       // 外置字体实际注册次数（仅当游戏内/补丁未提供字体时）
    int cfg_font_ignored_game = 0;  // 外置字体因游戏内字体优先而被忽略次数

    // 画布尺寸：按 Gameexe SCREEN_SIZE 动态决定（Rewrite+ 1280x720；終のステラ/在月/SSR 1920x1080）
    int W = 1280, H = 720;
    int text_cols = 0, text_rows = 0;  // NOVEL_MODE 下的每页列/行数（MOJI_CNT）
    int profile = 0;  // 0 = Rewrite+ 旧 ABI（sys20_adv00 转发 + 合成标题）, 1 = 新 ABI（直接 stage 解释）
    int title_variant = 0;  // 0 rewrite, 1 stella, 2 tsuki/ssr

    SoftSurface canvas;
    SiglusFontRaster face_raster;       // face-aware 平台回调（CoreText 等；真实字体切换依赖它）
    SoftGlyphRaster fallback_raster;    // face-blind 回退（不参与字体区分）
    SoftGlyphRaster glyph_raster;       // 当前生效的光栅缓存

    struct Layer {
        std::shared_ptr<const G00Cut> cut;
        int x = 0, y = 0;
        int dw = 0, dh = 0;  // 非 0 时最近邻缩放贴图
        uint8_t opacity = 255;
        std::string name;    // 资源名（存读档恢复用）
        uint32_t cut_index = 0;
    };
    // 立绘/背景/CG 的差分部件合成（SSR/在月：BASE + FACE + FACE2）
    std::map<std::string, std::shared_ptr<const G00Cut>> composite_cache;
    int cg_parts_used = 0;
    int sprite_parts_used = 0;
    std::map<int, Layer> title_layers;
    std::map<int, Layer> story_layers;
    std::map<std::string, std::weak_ptr<const G00Cut>> image_cache;

    // 字体：真实 GDI 字形光栅（Windows 内置）或 iOS 注入的 face-aware CoreText 回调
    std::vector<std::string> faces = {"Microsoft YaHei", "SimHei", "SimSun", "KaiTi"};
    std::vector<std::string> loaded_priv_fonts;  // 补丁随附字体（dat/FONT_FILE.*，FR_PRIVATE 加载）
    size_t face_index = 0;
    std::string face = faces[0];
    bool used_raster_logged = false;

    // 音频：OGG 整曲解码，按 16ms/步 混音输出
    OggPcm bgm;
    size_t bgm_pos = 0;
    bool bgm_loop = true;
    std::string bgm_name;
    std::string bg_name, sprite_name;
    // 语音（koe/zNNNN.ovk → Ogg Vorbis）与 SE/PCM 通道（wav/*.ogg|*.wav|*.nwa）
    OggPcm koe_pcm;
    size_t koe_pos = 0;
    std::string koe_name;
    struct SfxCh { OggPcm pcm; size_t pos = 0; bool loop = false; std::string name; };
    std::vector<SfxCh> sfx;
    std::map<int, std::shared_ptr<Bytes>> ovk_cache;  // koe/zNNNN.ovk 内容缓存（FIFO，最多 5 个）
    std::vector<int> ovk_order;
    std::set<int> ovk_missing;
    int koe_events = 0, se_events = 0, pcm_events = 0, nwa_decodes = 0, ogg_sfx_decodes = 0, wav_decodes = 0;
    uint64_t koe_decoded_frames = 0, sfx_decoded_frames = 0;
    uint64_t mix_voice_samples = 0, mix_sfx_samples = 0;  // 实际混入输出的非 BGM 采样数（证据用）
    uint64_t mix_clipped = 0;                              // 混音后超出 int16 范围被限幅的采样数
    int32_t mix_voice_peak = 0, mix_sfx_peak = 0;
    std::set<std::string> koe_missing_logged;

    // VM
    size_t pc = 0;
    int line = 0;
    bool started = false, dead = false, title = true, dirty = true;
    bool auto_click = false, confirm = false;
    int pointer_x = -1, pointer_y = -1;
    int budget = 50000;
    std::string scene_name, error;
    int scene_index = -1;
    std::string log;
    std::string text, name, pending_text, date_title;
    int page_index = 0;
    std::vector<std::string> pages;

    // 显示参数（来自 Gameexe.chs）
    int msg_x = 240, msg_y = 440, msg_w = 1280, msg_h = 280, msg_size = 30;
    int name_x = 250, name_y = 498, name_size = 32, text_y = 560;
    std::shared_ptr<const G00Cut> frame_cut;

    // ---------- 逐字显示 / 自动模式 ----------
    bool tw_enabled = false;      // 新 ABI 游戏默认开启；Rewrite+ 旧路径保持瞬时显示
    size_t shown_cps = 0;         // 当前页已显示的码点数
    int type_speed = 2;           // 每帧推进码点数
    int auto_delay_frames = 42;   // 自动模式下每句停留帧数
    int auto_hold = 0;
    int frame_counter = 0;

    // ---------- 新 ABI（終のステラ/在月/SSR）stage 对象模型 ----------
    struct StageObj {
        std::string name;      // 资源名（g00）
        int patno = 0;
        bool created = false;
        bool visible = false;  // 是否参与绘制（DISP）
        int x = 0, y = 0;
        int order = 0, layer = 0;
        int alpha = 255;
        int scale_x = 1000, scale_y = 1000;
        int color_rate = 255;
        uint32_t cut = 0;
        std::string tag;       // "bg" / "chr" / "cg" / ""
    };
    std::map<int, StageObj> stages[3];  // 0=BACK, 1=FRONT, 2=NEXT
    std::string cg_name;
    std::vector<std::string> choices;
    int sel_result = -1;
    bool waiting_sel = false;
    // 选择支状态：COMMAND 76（SELBTN）返回所选序号；空指针/键盘确认选当前高亮项
    int sel_hover = 0;
    int sel_return_form = 10;
    int sel_auto_choice = 0;      // 自动模式下选择的分支（harness --select）
    int sel_auto_delay = 3;       // 自动模式停留帧数（让截图/状态可观测）
    int sel_wait_frames = 0;      // 自动模式停留帧数（让截图/状态可观测）
    int sel_events = 0;           // 累计出现的选择支次数
    bool sel_auto_seen = false;
    std::vector<std::pair<int, int>> sel_rect_xy;  // 每个选项左上角
    int sel_rect_w = 0, sel_rect_h = 0, sel_gap = 0;
    // 连续场景：场景调用栈（FARCALL 剧情场景）与顺序自动续接
    struct CallFrame {
        Scene scene;
        std::string name;
        size_t pc = 0;
        uint32_t line = 0;
    };
    std::vector<CallFrame> scene_stack;
    int scene_hops = 0;
    int scene_calls = 0;
    static constexpr int kMaxSceneHops = 2000;
    // 标题动画（仅新 ABI；Rewrite 旧路径保持静态画面）
    int title_frames = 0;
    int title_anim_total = 36;
    int title_anim_done_frames = 0;
    // ---------- 标题多按钮 / 菜单面板（在月/SSR：真实按钮素材 _mm00_start/continue/config/extra/quit） ----------
    struct TitleButton { std::string id; std::string asset; };
    std::vector<TitleButton> title_buttons;
    std::vector<std::array<int, 4>> title_btn_rect;  // 每个按钮 x,y,w,h
    int title_focus = 0;
    int title_panel = 0;        // 0=根菜单 1=CONFIG 2=EXTRA 3=CONTINUE
    std::string game_name;      // Gameexe GAMENAME（EVB 汉化 Gameexe.chs 给出中文名）
    bool quit_requested = false;
    // ---------- 过场/特效动画（mov/*.omv：OMV 1.1 头 → 自带 Theora 解码 → mode1 透明视频/mode2 普通） ----------
    std::unique_ptr<OmvTheoraDecoder> movie;
    OmvInfo movie_info;
    bool movie_has_alpha = false;
    bool movie_loop = false;
    bool movie_paused = false;
    int movie_hidden = 0;       // 透明视频：按原始 alpha 叠加（mode1）；非透明视频全屏覆盖
    Image movie_img;            // 当前视频帧（BGRA；mode1 时 has_alpha=true）
    std::string movie_name;
    int movie_tick = 0;
    int movie_frames_shown = 0;
    int movie_events = 0;
    Bytes movie_raw, movie_ogv;
    // ---------- OMV/全屏 滤镜（$$set_filter_color / $$create_movie_filter / $$delete_movie_filter_animation 等） ----------
    struct ColorFilter {
        bool active = false;          // 是否正在叠加
        int r = 0, g = 0, b = 0, a = 255;  // set_filter_color(r,g,b,a)
        int strength = 0;             // 当前叠加 alpha 0..255
        int fade_from = 0, fade_to = 0, fade_start = 0, fade_frames = 0;  // 线性渐变（create/delete 动画）
        int target = 0;               // set_filter_target 记录
        int created = 0, deleted = 0;
    } filter;
    int filter_events = 0;
    // 屏幕抖动（$screen_shake(x, amp, frames)）与闪光（$$flash_screen_color）
    int shake_frames = 0, shake_amp = 0;
    int flash_frames = 0, flash_r = 255, flash_g = 255, flash_b = 255;
    // ---------- 手机聊天浮层（_00_mess / _00effects_smh）+ 内联位图字形标记 `_mj_SE<size>_<page>(0,0,<cut>)|` ----------
    struct ChatMsg {
        std::string speaker;
        std::string body;     // 原始正文（多行以 \n 分隔）
        std::string markup;   // 内联标记串：每个字符 → `_mj_SE30_<page>(0,0,<cut>)|`
        int mode = 0, time_ms = 0, frame_added = 0;
        int cell = 30;        // 位图字形字号（30=手机聊天，75=SMH 大字，20=银色遥远）
        bool smh = false;
    };
    struct ChatFontPage { bool exists = false, patched = false; int w = 0, h = 0; uint32_t cuts = 0; std::string prefix; };
    struct ChatFont { std::string prefix; int cell = 0, pages = 0, cuts_per_page = 0; bool ready = false; };
    std::vector<ChatFont> chat_fonts;
    std::map<std::string, ChatFontPage> chat_pages;                 // 资源名（如 _mj_SE30_0011）→ 页信息
    std::map<std::string, std::shared_ptr<siglus::G00Page>> chat_page_dec;  // 已整页解压的图集（小 LRU）
    std::vector<std::string> chat_page_dec_order;
    std::map<std::string, std::shared_ptr<const G00Cut>> chat_glyph_cache;  // 已解码字形 cut
    std::set<std::string> chat_pages_drawn;                         // 实际解码并绘制过字形的页
    std::set<std::string> chat_g01_pages_drawn;                     // 其中属于补丁 .g01 覆盖页
    std::vector<ChatMsg> chat_msgs;
    bool chat_font_ready = false, chat_visible = false, chat_closed = true, chat_close_pending = false;
    int chat_farcalls = 0, chat_msgs_added = 0, chat_msgs_shown = 0, chat_mode32 = 0;
    int chat_pages_total = 0, chat_g01_pages_loaded = 0;
    uint64_t chat_glyphs_drawn = 0, chat_markers_parsed = 0;
    std::string chat_speaker, chat_body;  // 最近一条聊天气泡
    std::string chat_main_prefix, chat_smh_prefix;  // 探测到的字形页前缀（在月 SE30/SE75；银色遥远 SE20）
    bool smh_visible = false;
    int smh_msgs_added = 0;
    // wipe/转场覆盖层
    int wipe_frames = 0, wipe_total = 0;
    int wipe_white = 0;           // 0=黑 1=白
    std::string wipe_kind;
    int transition_events = 0;
    bool legacy_draw_only = false;
    bool new_abi = false;
    int new_warned = 0;
    // 新 ABI 下 argv/局部变量：当前只保留全局简单 int/str 变量（vars_int/vars_str 已有）
    // 新 ABI 选择支：等待选项按钮值
    int ignore_until_return = 0;

    struct Val {
        int form = 10;  // 10 int, 20 str, 0 placeholder/element, 99 元素链引用(FM_OBJECT 等)
        int64_t i = 0;
        std::string s;
        std::vector<int64_t> ref;  // form==99: 嵌套元素链（对应 ELM_POINT 区段）
    };
    std::vector<Val> st;
    std::vector<size_t> marks;
    std::map<uint64_t, int64_t> chain_vars_i;  // 新 ABI：按元素链哈希的标量变量（如 GLOBAL.CUR_CALL[..]）
    std::map<uint64_t, std::string> chain_vars_s;
    template <typename T>
    static uint64_t chain_key_of(const std::vector<T>& c) {
        uint64_t h = 1469598103934665603ULL;
        for (T vv : c) {
            int64_t v = int64_t(vv);
            h ^= uint64_t(uint32_t(int32_t(v))) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            h *= 1099511628211ULL;
        }
        return h;
    }
    std::vector<std::pair<size_t, std::string>> gosub_stack;  // 返回地址 + 场景名（保留接口）

    bool need(size_t n) const { return pc <= current.code.size() && n <= current.code.size() - pc; }
    int32_t take_u32() {
        if (!need(4)) { fail("truncated bytecode operand"); return 0; }
        int32_t v = int32_t(siglus::le32(current.code.data() + pc));
        pc += 4;
        return v;
    }
    void fail(const std::string& e) { if (error.empty()) error = e; dead = true; }
    void note(const char* fmt, ...) {
        char buf[1024];
        va_list ap; va_start(ap, fmt); std::vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
        log += buf; log += "\n";
        std::fprintf(stderr, "[siglus] %s\n", buf);
    }

    void pushi(int64_t v, int form = 10) { if (st.size() < 8192) st.push_back({form, v, {}}); }
    void pushs(std::string v) { if (st.size() < 8192) st.push_back({20, 0, std::move(v)}); }
    Val pop() {
        if (st.empty()) return {};
        Val v = std::move(st.back()); st.pop_back(); return v;
    }
    int64_t popi() { Val v = pop(); return v.form == 20 ? 0 : v.i; }
    std::string pops() { Val v = pop(); return v.form == 20 ? v.s : (v.s.empty() ? std::string() : v.s); }
    const std::string& str_at(uint32_t i) const {
        static const std::string empty;
        return i < current.strings.size() ? current.strings[i] : empty;
    }

    std::shared_ptr<const G00Cut> image(const std::string& n, uint32_t cut = 0, bool quiet = false) {
        std::string k = siglus::lower_ascii(n) + "#" + std::to_string(cut);
        auto it = image_cache.find(k);
        if (it != image_cache.end())
            if (auto p = it->second.lock()) return p;
        auto p = std::make_shared<G00Cut>();
        Bytes b;
        if (!read_resource(source, n, b) || !siglus::g00(std::move(b), cut, *p)) {
            if (!quiet) std::fprintf(stderr, "[siglus] G00 unavailable: %s cut=%u\n", n.c_str(), unsigned(cut));
            return {};
        }
        if (image_cache.size() > 256) image_cache.clear();
        image_cache[k] = p;
        return p;
    }
    bool set_layer(std::map<int, Layer>& layers, int id, const std::string& n, int x, int y, uint32_t cut = 0) {
        auto p = image(n, cut);
        if (!p) return false;
        layers[id] = {std::move(p), x, y, 0, 0, 255, n, cut};
        dirty = true;
        return true;
    }
    void erase_layer(std::map<int, Layer>& layers, int id) {
        if (layers.erase(id)) dirty = true;
    }

    // ---------- 字形光栅（Windows GDI，按字体族真实切换） ----------
#ifdef _WIN32
    HDC gdi_dc = nullptr;
    struct GdiCacheEntry { HFONT font = nullptr; int asc = 0; int w = 0; int h = 0; };
    std::map<std::string, GdiCacheEntry> gdi_fonts;
    std::map<std::string, std::string> gdi_real_face;

    const GdiCacheEntry* gdi_font(const std::string& f, int size) {
        std::string k = f + ":" + std::to_string(size);
        auto it = gdi_fonts.find(k);
        if (it != gdi_fonts.end()) return &it->second;
        if (!gdi_dc) gdi_dc = CreateCompatibleDC(nullptr);
        if (!gdi_dc || size <= 0 || size > 200) return nullptr;
        HFONT font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH,
                                 widen(f).c_str());
        if (!font) return nullptr;
        HGDIOBJ old = SelectObject(gdi_dc, font);
        wchar_t real[128] = L"";
        GetTextFaceW(gdi_dc, 128, real);
        char utf8[384] = {0};
        WideCharToMultiByte(CP_UTF8, 0, real, -1, utf8, sizeof(utf8) - 1, nullptr, nullptr);
        gdi_real_face[f] = utf8;
        TEXTMETRICW tm{};
        GetTextMetricsW(gdi_dc, &tm);
        SelectObject(gdi_dc, old);
        GdiCacheEntry e;
        e.font = font;
        e.asc = tm.tmAscent > 0 ? int(tm.tmAscent) : size;
        e.w = size + 4;
        e.h = std::max(size, int(tm.tmHeight)) + 6;
        auto ins = gdi_fonts.emplace(k, e);
        return &ins.first->second;
    }
#endif

    SoftGlyphRaster gdi_raster() {
#ifdef _WIN32
        struct State { HDC dc = nullptr; HBITMAP bmp = nullptr; void* bits = nullptr; int w = 0, h = 0; };
        auto state = std::make_shared<State>();
        return [this, state](uint32_t cp, int size, SoftGlyph& out) -> bool {
            if (cp == 0 || cp == '\n' || cp == '\r') return false;
            const GdiCacheEntry* fe = gdi_font(face, size);
            if (!fe) return false;
            if (!state->dc) state->dc = CreateCompatibleDC(nullptr);
            if (!state->dc) return false;
            if (state->w != fe->w || state->h != fe->h || !state->bmp) {
                if (state->bmp) { DeleteObject(state->bmp); state->bmp = nullptr; }
                BITMAPINFO bi{};
                bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bi.bmiHeader.biWidth = fe->w;
                bi.bmiHeader.biHeight = -fe->h;
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                bi.bmiHeader.biCompression = BI_RGB;
                state->bmp = CreateDIBSection(state->dc, &bi, DIB_RGB_COLORS, &state->bits, nullptr, 0);
                state->w = fe->w; state->h = fe->h;
            }
            if (!state->bmp || !state->bits) return false;
            HGDIOBJ oldbmp = SelectObject(state->dc, state->bmp);
            HGDIOBJ oldfont = SelectObject(state->dc, fe->font);
            RECT rc{0, 0, fe->w, fe->h};
            HBRUSH black = (HBRUSH)GetStockObject(BLACK_BRUSH);
            FillRect(state->dc, &rc, black);
            SetBkMode(state->dc, TRANSPARENT);
            SetTextColor(state->dc, RGB(255, 255, 255));
            wchar_t wc[2] = {(wchar_t)(cp & 0xFFFF), 0};
            TextOutW(state->dc, 2, 1, wc, 1);
            GdiFlush();
            out.width = fe->w; out.height = fe->h;
            out.alpha.assign(size_t(fe->w) * size_t(fe->h), 0);
            const uint8_t* px = (const uint8_t*)state->bits;
            for (int i = 0; i < fe->w * fe->h; ++i) out.alpha[size_t(i)] = px[size_t(i) * 4 + 1];
            SelectObject(state->dc, oldfont);
            SelectObject(state->dc, oldbmp);
            (void)cp;
            return true;
        };
#else
        return {};
#endif
    }

    SoftGlyphRaster active_glyph_raster() {
        if (!glyph_raster) {
            if (face_raster) {
                const std::string f = face;
                glyph_raster = [this, f](uint32_t cp, int size, SoftGlyph& g) {
                    return face_raster(f, cp, size, g);
                };
            } else if (fallback_raster) {
                glyph_raster = fallback_raster;
            } else {
#ifdef _WIN32
                glyph_raster = gdi_raster();
#else
                return {};
#endif
            }
        }
        return glyph_raster;
    }

    void draw_text(const std::string& s, int x, int y, int width, int height, int size, int lines) {
        if (s.empty()) return;
        SoftTextStyle style;
        style.size = size; style.r = 250; style.g = 250; style.b = 250; style.shadow = true;
        style.line_height = size + size / 6 + 2;
        auto raster = active_glyph_raster();
        if (!raster) {
            // 没有平台光栅回调时的可见诊断条（不影响正常桌面/iOS 路径）
            int cx = x, cy = y;
            for (uint32_t cp : utf8_codepoints(s)) {
                if (cp == '\n') { cx = x; cy += style.line_height; continue; }
                int cw = cp < 128 ? std::max(2, size / 2 - 2) : std::max(2, size - 3);
                canvas.fill_rect(cx, cy + size / 2, cw, 2, 235, 235, 235, 255);
                cx += cp < 128 ? std::max(1, size / 2) : size;
                if (cx + size > x + width) { cx = x; cy += style.line_height; }
            }
            (void)height; (void)lines;
            return;
        }
        int fit = std::max(1, height / style.line_height);
        if (lines > 0) fit = std::min(fit, lines);
        soft_draw_text(canvas, raster, s, x, y, width, style, fit);
    }

    // ---------- 音频 ----------
    void start_bgm(const std::string& n) {
        if (n.empty() || bgm_name == n) return;
        if (n.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos) return;
        Bytes b; OggPcm pcm;
        bool ok = false;
        if (read_resource(source, "bgm/" + n + ".ogg", b) && decode_ogg(b.data(), b.size(), pcm) && pcm.frames()) ok = true;
        if (!ok) {
            // .owp = XOR(0x39) 混淆的 Ogg/Vorbis（在月之彼岸邂逅 / 月彼 SSR 使用）
            Bytes w;
            if (read_resource(source, "bgm/" + n + ".owp", w)) {
                for (auto& c : w) c ^= 0x39;
                pcm = {};
                if (decode_ogg(w.data(), w.size(), pcm) && pcm.frames()) ok = true;
            }
        }
        if (!ok) {
            // .nwa = Siglus 自有压缩 PCM（银色遥远 bgm/*.nwa 全部为此格式；复用 wav/*.nwa 解码器）
            Bytes w;
            if (read_resource(source, "bgm/" + n + ".nwa", w)) {
                OggPcm p;
                if (nwa_decode_pcm(w, p) && p.frames()) { pcm = std::move(p); ok = true; ++nwa_decodes; }
            }
        }
        if (!ok) {
            note("BGM unavailable: %s", n.c_str());
            return;
        }
        bgm = std::move(pcm); bgm_pos = 0; bgm_name = n; bgm_loop = true;
        note("BGM play %s rate=%d channels=%d frames=%zu", n.c_str(), bgm.sample_rate, bgm.channels, bgm.frames());
    }
    void stop_bgm() {
        if (!bgm_name.empty()) note("BGM stop %s", bgm_name.c_str());
        bgm = {}; bgm_pos = 0; bgm_name.clear();
    }
    void stop_koe() {
        if (koe_pcm.frames()) note("koe stop [%s]", koe_name.c_str());
        koe_pcm = {}; koe_pos = 0; koe_name.clear();
    }
    // ---- OVK 语音包（koe/zNNNN.ovk：u32 n + n×16B 索引，项为完整 Ogg Vorbis 子流） ----
    std::shared_ptr<Bytes> load_ovk(int scene) {
        auto it = ovk_cache.find(scene);
        if (it != ovk_cache.end()) return it->second;
        if (ovk_missing.count(scene)) return nullptr;
        char nm[40];
        std::snprintf(nm, sizeof nm, "koe/z%04d.ovk", scene);
        auto b = std::make_shared<Bytes>();
        if (!read_resource(source, nm, *b) || b->size() < 4) {
            ovk_missing.insert(scene);
            ovk_cache[scene] = nullptr;
            return nullptr;
        }
        int n = int(int32_t(siglus::le32(b->data())));
        if (n < 0) n = 0;
        note("koe ovk load: %s (%zu bytes, %d entries)", nm, b->size(), n);
        ovk_cache[scene] = b;
        ovk_order.push_back(scene);
        while (ovk_order.size() > 5) {
            int old = ovk_order.front();
            ovk_order.erase(ovk_order.begin());
            if (old != scene) ovk_cache.erase(old);
        }
        return b;
    }
    bool play_voice(int id) {
        if (id <= 0) return false;
        int scene = id / 100000, entry = id % 100000;
        if (scene <= 0) return false;
        auto d = load_ovk(scene);
        if (!d) return false;
        int n = int(int32_t(siglus::le32(d->data())));
        if (n <= 0 || 4ull + 16ull * n > d->size()) return false;
        for (int k = 0; k < n; ++k) {
            const uint8_t* e = d->data() + 4 + 16 * k;
            uint32_t sz = siglus::le32(e), off = siglus::le32(e + 4), vid = siglus::le32(e + 8);
            if (int(vid) != entry) continue;
            if (uint64_t(off) + sz > d->size() || sz < 16) break;
            OggPcm pcm;
            if (!decode_ogg(d->data() + off, sz, pcm) || !pcm.frames()) {
                note("koe decode failed id=%d (z%04d[%u] %u bytes)", id, scene, vid, sz);
                return false;
            }
            koe_pcm = std::move(pcm); koe_pos = 0;
            char nm[40]; std::snprintf(nm, sizeof nm, "z%04d[%u]", scene, vid); koe_name = nm;
            ++koe_events; koe_decoded_frames += koe_pcm.frames();
            if (koe_events <= 6) note("koe play id=%d -> koe/z%04d.ovk[%d] %u bytes, %dch %dHz %zu frames", id, scene, entry, sz, koe_pcm.channels, koe_pcm.sample_rate, koe_pcm.frames());
            return true;
        }
        if (koe_missing_logged.insert(std::to_string(id)).second && koe_missing_logged.size() <= 10)
            note("koe id=%d not found in koe/z%04d.ovk", id, scene);
        return false;
    }
    // ---- SE / PCM（wav/<name>.ogg|.wav|.nwa） ----
    bool load_sfx_pcm(const std::string& file, OggPcm& pcm, std::string& kind) {
        Bytes raw;
        if (!read_resource(source, file, raw) || raw.empty()) return false;
        std::string lo = siglus::lower_ascii(file);
        if (lo.size() >= 4 && lo.compare(lo.size() - 4, 4, ".nwa") == 0) {
            if (nwa_decode_pcm(raw, pcm)) { ++nwa_decodes; kind = "nwa"; return true; }
            return false;
        }
        if (lo.size() >= 4 && lo.compare(lo.size() - 4, 4, ".wav") == 0) {
            if (wav_decode_pcm(raw, pcm)) { ++wav_decodes; kind = "wav"; return true; }
            if (decode_ogg(raw.data(), raw.size(), pcm) && pcm.frames()) { ++ogg_sfx_decodes; kind = "ogg"; return true; }
            return false;
        }
        if (decode_ogg(raw.data(), raw.size(), pcm) && pcm.frames()) { ++ogg_sfx_decodes; kind = "ogg"; return true; }
        return false;
    }
    bool play_se_file(const std::string& raw_name, bool loop_hint = false) {
        std::string nm = raw_name;
        if (nm.rfind("wav/", 0) == 0) nm = nm.substr(4);
        if (nm.empty() || nm.size() > 96) return false;
        for (char c : nm)
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.' || c == ' ')) return false;
        std::string lo = siglus::lower_ascii(nm);
        std::vector<std::string> cands;
        if (lo.size() >= 4 && (lo.compare(lo.size() - 4, 4, ".ogg") == 0 || lo.compare(lo.size() - 4, 4, ".wav") == 0 || lo.compare(lo.size() - 4, 4, ".nwa") == 0)) {
            cands.push_back("wav/" + nm);
        } else {
            cands.push_back("wav/" + nm + ".ogg");
            cands.push_back("wav/" + nm + ".wav");
            cands.push_back("wav/" + nm + ".nwa");
        }
        for (const auto& c : cands) {
            OggPcm pcm;
            std::string kind;
            if (!load_sfx_pcm(c, pcm, kind)) continue;
            SfxCh ch;
            ch.pcm = std::move(pcm); ch.loop = loop_hint; ch.name = nm; ch.pos = 0;
            if (sfx.size() >= 10) sfx.erase(sfx.begin());
            sfx_decoded_frames += ch.pcm.frames();
            int chn = ch.pcm.channels, rate = ch.pcm.sample_rate;
            size_t fr = ch.pcm.frames();
            sfx.push_back(std::move(ch));
            ++se_events;
            if (se_events <= 40) note("se play [%s] (%s, %dch %dHz %zu frames, loop=%d)", nm.c_str(), kind.c_str(), chn, rate, fr, loop_hint ? 1 : 0);
            return true;
        }
        if (se_events == 0) note("se unavailable: %s", nm.c_str());
        return false;
    }
    bool start_pcm(const std::string& name) {  // global pcm(43)/pcmch(44) 的指定资源播放 → 经 wav/ 资源进 PCM 通道
        ++pcm_events;
        bool ok = play_se_file(name, false);
        if (!ok && pcm_events <= 5) note("pcm resource unavailable: %s", name.c_str());
        return ok;
    }
    void stop_all_sfx() { sfx.clear(); }
    void mix(AudioChunk& audio) {
        audio = {};
        const bool has_bgm = bgm.frames() > 0;
        if (koe_pcm.frames() && koe_pos >= koe_pcm.pcm.size()) { koe_pcm = {}; koe_pos = 0; koe_name.clear(); }
        for (auto it = sfx.begin(); it != sfx.end();) {
            if (!it->pcm.frames() || (!it->loop && it->pos >= it->pcm.pcm.size())) it = sfx.erase(it);
            else ++it;
        }
        const bool has_koe = koe_pcm.frames() > 0 && koe_pos < koe_pcm.pcm.size();
        const bool has_sfx = !sfx.empty();
        if (!has_bgm && !has_koe && !has_sfx) return;
        if (!has_koe && !has_sfx) {
            // 仅 BGM：保持与旧版完全一致的原生采样率/声道直通
            audio.sample_rate = bgm.sample_rate; audio.channels = bgm.channels;
            const size_t want = size_t(std::max(1, (bgm.sample_rate * 16 + 500) / 1000)) * size_t(bgm.channels);
            while (audio.pcm.size() < want && bgm.frames()) {
                size_t n = std::min(want - audio.pcm.size(), bgm.pcm.size() - bgm_pos);
                audio.pcm.insert(audio.pcm.end(), bgm.pcm.begin() + bgm_pos, bgm.pcm.begin() + bgm_pos + n);
                bgm_pos += n;
                if (bgm_pos >= bgm.pcm.size()) {
                    if (bgm_loop) bgm_pos = 0;
                    else { bgm = {}; bgm_name.clear(); break; }
                }
            }
            return;
        }
        // 语音/SE 混音：44.1kHz 立体声（BGM + 当前语音 + 各路 SE 叠加后限幅）
        const int rate = 44100, chn = 2;
        const size_t frames = size_t((rate * 16 + 500) / 1000);
        std::vector<int32_t> acc(frames * chn, 0);
        auto add = [&](OggPcm& p, size_t& pos, bool loop, uint64_t* mixed, int32_t* peak, int gain256) -> void {
            if (!p.frames() || p.sample_rate <= 0 || p.channels <= 0) return;
            const size_t total = p.frames();
            size_t pf = pos / size_t(p.channels);
            const double step = double(p.sample_rate) / double(rate);
            for (size_t k = 0; k < frames; ++k) {
                double sf = double(pf) + double(k) * step;
                if (sf >= double(total)) {
                    if (!loop) break;
                    sf = std::fmod(sf, double(total));
                }
                size_t si = size_t(sf);
                int32_t l, r;
                if (p.channels == 1) l = r = p.pcm[si];
                else { l = p.pcm[si * 2]; r = p.pcm[si * 2 + 1]; }
                acc[k * 2] += (l * gain256) >> 8; acc[k * 2 + 1] += (r * gain256) >> 8;
                if (mixed) {
                    ++*mixed;
                    int32_t av = std::max(std::abs(l), std::abs(r));
                    if (av > *peak) *peak = av;
                }
            }
            size_t consumed = size_t(double(frames) * step);
            size_t npf = pf + consumed;
            if (loop) npf = total ? npf % total : 0;
            else if (npf > total) npf = total;
            pos = npf * size_t(p.channels);
        };
        // 混音余量：BGM 224/256、语音 232/256、SE 192/256，叠加后再限幅
        if (has_bgm) add(bgm, bgm_pos, bgm_loop, nullptr, nullptr, 224);
        if (has_koe) add(koe_pcm, koe_pos, false, &mix_voice_samples, &mix_voice_peak, 232);
        for (auto& s : sfx) add(s.pcm, s.pos, s.loop, &mix_sfx_samples, &mix_sfx_peak, 192);
        audio.sample_rate = rate; audio.channels = chn;
        audio.pcm.resize(frames * chn);
        for (size_t i = 0; i < frames * chn; ++i) {
            if (acc[i] > 32767 || acc[i] < -32768) ++mix_clipped;
            audio.pcm[i] = int16_t(std::clamp<int32_t>(acc[i], -32768, 32767));
        }
    }

    // ---------- 启动 ----------
    bool resource_exists(const std::string& n) {
        Bytes b;
        return read_resource(source, n, b);
    }

    // 查找并挂载 EVB 补丁覆盖层：扫描游戏根目录的 *.exe（只读打开），认 EVB\0 魔数且 VFS 含
    // Scene.chs/Gameexe.chs 的容器，包装 source 的 read_file/file_size 让 EVB 资源最高优先。
    void attach_evb_overlay() {
        evb.reset();
        evb_hit_list().clear();
        if (source.root.empty() || !source.read_file) return;
        std::vector<DirEntry> ents;
        if (!list_dir_utf8(source.root, ents)) return;
        struct Cand { std::string name; uint64_t size; };
        std::vector<Cand> cands;
        for (const auto& de : ents) {
            if (de.is_dir) continue;
            std::string lo = siglus::lower_ascii(de.name);
            if (lo.size() < 5 || lo.compare(lo.size() - 4, 4, ".exe") != 0) continue;
            if (lo == "siglusengine.exe") continue;  // 原版宿主 exe，不是补丁容器
            uint64_t sz = 0;
            if (!file_size_utf8(source.root + "/" + de.name, sz) || sz < 256 * 1024) continue;
            cands.push_back({de.name, sz});
        }
        std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.size > b.size; });
        for (const auto& c : cands) {
            auto v = std::make_shared<EvbVfs>();
            if (!v->open(source.root + "/" + c.name)) continue;
            if (!v->has("Scene.chs") && !v->has("Gameexe.chs") && !v->has("Scene.pck") && !v->has("Gameexe.dat")) continue;
            evb = v;
            note("EVB patch layer: %s (%zu entries, magic@0x%llx, read-only VFS)", v->exe_path.c_str(),
                 v->entries.size(), (unsigned long long)v->magic_off);
            break;
        }
        if (!evb) return;
        GameSource base = source;
        std::shared_ptr<EvbVfs> ev = evb;
        source.read_file = [base, ev](const std::string& rel, Bytes& out) -> bool {
            bool comp = false;
            if (ev->read(rel, out, &comp)) {
                auto it = ev->index.find(EvbVfs::norm_key(rel));
                const std::string& p = ev->entries[it->second].path;
                auto& hits = evb_hit_list();
                std::string tag = "EVB:" + p;
                if (std::find(hits.begin(), hits.end(), tag) == hits.end()) hits.push_back(tag);
                return true;
            }
            return base.read_file ? base.read_file(rel, out) : false;
        };
        source.file_size = [base, ev](const std::string& rel, uint64_t& size) -> bool {
            auto it = ev->index.find(EvbVfs::norm_key(rel));
            if (it != ev->index.end()) { size = ev->entries[it->second].original; return true; }
            return base.file_size ? base.file_size(rel, size) : false;
        };
    }
    bool load_game() {
        chs_hit_list().clear();
        attach_evb_overlay();
        Bytes pack;
        if (!source.read_file("Scene.chs", pack) && !source.read_file("Scene.pck", pack)) {
            error = "Scene.chs/Scene.pck not found";
            return false;
        }
        if (!archive.open(std::move(pack))) { error = "invalid Scene.chs/Scene.pck archive"; return false; }
        // 密钥选择：优先游戏目录 key.toml（如罚抄汉化）；否则用内置密钥表逐一校验归档/配置。
        bool have_key = siglus::read_key(source, key);
        if (!have_key) {
            for (const auto& cand : siglus::builtin_keys()) {
                if (archive.keyed() && !archive.probe_key(cand)) continue;
                std::string probe_cfg;
                if (!siglus::config(source, cand, probe_cfg)) continue;
                key = cand;
                have_key = true;
                break;
            }
        }
        if (!have_key) {
            error = archive.keyed() ? "no matching Siglus key (key.toml absent; builtin keys failed)"
                                    : "Gameexe.chs/Gameexe.dat missing or invalid";
            return false;
        }
        std::string config_text;
        bool have_cfg = siglus::config(source, key, config_text);
        // 外置编码（vgemu_config.json / VGEMU_TEXT_ENCODING）：仅当游戏内 Gameexe 不是可解 UTF-16LE 容器（8-bit 文本源）时启用；
        // 游戏内 UTF-16LE 永远优先，explicit 编码严格解码失败不回退。
        if (!have_cfg && game_cfg.text.has_encoding) {
            std::string strict_err;
            bool tried = false;
            for (const char* nm : {"Gameexe.chs", "Gameexe.dat"}) {
                Bytes raw;
                if (!source.read_file(nm, raw) || raw.empty()) continue;
                tried = true;
                std::string out, derr;
                vgemu::TextEncoding used = vgemu::TextEncoding::Unknown;
                if (vgemu::game_config_decode_text(game_cfg, raw.data(), raw.size(), out, &used, &derr)) {
                    config_text = out; have_cfg = true; ++cfg_encoding_applied;
                    note("[vgemu_config] external encoding %s decoded %s (%zu bytes)", vgemu::text_encoding_name(used), nm, raw.size());
                    break;
                }
                strict_err = std::string(nm) + ": " + derr;
                note("[vgemu_config] external encoding failed for %s: %s", nm, derr.c_str());
            }
            // 显式编码严格失败：不悄悄退回默认配置/自动检测，直接报错停止启动。
            if (tried && !have_cfg) {
                error = "vgemu_config: external encoding " + game_cfg.text.encoding_name + " failed (" + strict_err + ")";
                return false;
            }
        }
        cfg = parse_config(config_text);
        if (!have_cfg && cfg.empty()) note("Gameexe.chs/dat missing; using defaults");
        auto size = parse_pair(cfg_get(cfg, "SCREEN_SIZE", "1280,720"), 1280, 720);
        if (size.first < 320 || size.first > 3840 || size.second < 240 || size.second > 2160 ||
            (size.first & 1) || (size.second & 1)) {
            error = "unsupported Siglus canvas size " + std::to_string(size.first) + "x" + std::to_string(size.second);
            return false;
        }
        W = size.first; H = size.second;
        note("canvas %dx%d (SCREEN_SIZE)", W, H);
        auto win = parse_pair(cfg_get(cfg, "MWND.000.WINDOW_POS", "0,440"), 0, H * 440 / 720);
        auto dim = parse_pair(cfg_get(cfg, "MWND.000.WINDOW_SIZE", "1280,280"), W, H * 280 / 720);
        auto pos = parse_pair(cfg_get(cfg, "MWND.000.MESSAGE_POS", "240,120"), W * 240 / 1280, H * 120 / 720);
        msg_x = std::clamp(pos.first, 0, W - 1);
        msg_y = std::clamp(win.second, 0, H - 1);
        msg_w = std::clamp(dim.first, 1, W);
        msg_h = std::clamp(dim.second, 1, H - msg_y);
        msg_size = std::clamp(parse_int(cfg_get(cfg, "MWND.000.MOJI_SIZE", "30"), 30), 12, 120);
        text_y = msg_y + std::clamp(pos.second, 0, msg_h - 40);
        text_cols = text_rows = 0;
        bool novel = parse_int(cfg_get(cfg, "MWND.000.NOVEL_MODE", "0"), 0) != 0;
        if (novel && cfg_has(cfg, "MWND.000.MOJI_CNT")) {
            auto mc = parse_pair(cfg_get(cfg, "MWND.000.MOJI_CNT", "0,0"), 0, 0);
            text_cols = std::clamp(mc.first, 0, 200);
            text_rows = std::clamp(mc.second, 0, 100);
        }
        auto npos = parse_pair(cfg_get(cfg, "MWND.000.NAME_WINDOW_POS", ""), msg_x, 58);
        name_size = std::clamp(parse_int(cfg_get(cfg, "MWND.000.NAME_MOJI_SIZE", "32"), 32), 12, 120);
        if (cfg_has(cfg, "MWND.000.NAME_WINDOW_POS")) {
            name_x = std::clamp(npos.first, 0, W - 1);
            name_y = std::clamp(msg_y + npos.second, 0, H - 40);
        } else {
            // 無 NAME_WINDOW_POS（終のステラ NAME_DISP_MODE=2）：姓名贴近正文左上
            name_x = std::clamp(msg_x, 0, W - 1);
            name_y = std::clamp(text_y - name_size - 14, 0, H - 40);
        }
        std::string frame = cfg_get(cfg, "WAKU.000.WAKU_FILE", "");
        frame_cut.reset();
        if (!frame.empty()) frame_cut = image(frame, 0);

        // 标题画面：真实标题素材按各作品组合；不执行标题场景字节码的动画/菜单逻辑。
        title_layers.clear();
        if (resource_exists("mn_tt_bga_bg00")) {
            title_variant = 0;
            set_layer(title_layers, 0, "mn_tt_bga_bg00", 0, -480);
            set_layer(title_layers, 1, "mn_tt_klogo00", 581, 307);
            set_layer(title_layers, 2, "mn_tt_rlogo00", 425, 425);
            set_layer(title_layers, 3, "mn_tt_menu00", 405, 619, 0);
        } else if (resource_exists("ef_title_logo") && resource_exists("_tm_01start")) {
            title_variant = 1;  // 終のステラ：真实标题文字 logo + START 按钮（背景为纯色天空渐变替代）
            set_layer(title_layers, 1, "ef_title_logo", 0, 0);
            if (auto b = image("_tm_01start", 0)) {
                title_layers[2] = {b, (W - b->image.width) / 2, H - b->image.height - H / 7, 0, 0};
            }
        } else if (resource_exists("_mm_bg00") && resource_exists("_mm00_base")) {
            title_variant = 2;  // 在月之彼岸邂逅 / 月彼 SSR
            set_layer(title_layers, 0, "_mm_bg00", 0, 0);
            set_layer(title_layers, 1, "_mm00_base", 0, 0);
            // 真实标题按钮（各 357x96：cut0 常态 / cut1 高亮）：初めから / 続きから / 環境設定 / エクストラ / 終了
            title_buttons.clear();
            for (const auto& b : std::vector<std::pair<std::string, std::string>>{
                     {"start", "_mm00_start"}, {"continue", "_mm00_continue"}, {"config", "_mm00_config"},
                     {"extra", "_mm00_extra"}, {"quit", "_mm00_quit"}}) {
                if (resource_exists(b.second)) title_buttons.push_back({b.first, b.second});
            }
            layout_title_buttons();
        } else if (resource_exists("_MM_BASE") || resource_exists("_mm_LOGO")) {
            title_variant = 3;  // 银色遥远（Gin'iro, Haruka）：_MM_BASE + _mm_LOGO + _mm_01start.._mm_05exit
            set_layer(title_layers, 0, "_MM_BASE", 0, 0);
            set_layer(title_layers, 1, "_mm_LOGO", 0, 0);
            title_buttons.clear();
            for (const auto& b : std::vector<std::pair<std::string, std::string>>{
                     {"start", "_mm_01start"}, {"continue", "_mm_02continue"}, {"config", "_mm_03config"},
                     {"extra", "_mm_04extra"}, {"quit", "_mm_05exit"}}) {
                if (resource_exists(b.second)) title_buttons.push_back({b.first, b.second});
            }
            layout_title_buttons();
        } else {
            // 未知新作：仅保留标题提示文字
            title_variant = 1;
        }
        new_abi = title_variant != 0;
        profile = new_abi ? 1 : 0;
        tw_enabled = new_abi;
        game_name = cfg_get(cfg, "GAMENAME", "");
        if (!game_name.empty()) note("GAMENAME = %s", game_name.c_str());
        // 字体补丁：Gameexe.chs 的 FONT_FILE.* 指定随附字体（終のステラ汉化：dat/SourceHanSansCN-Medium.otf，
        // CONFIG.FONT.NAME="思源黑体 CN Medium"）。私有加载进本进程，不安装到系统；默认字体族采用补丁配置。
        if (new_abi) {
            for (int i = 0; i < 16; ++i) {
                std::string num = (i < 10 ? "00" : "0") + std::to_string(i);
                std::string fn = cfg_get(cfg, "FONT_FILE." + num + ".NAME", "");
                if (fn.empty()) continue;
                Bytes fb;
                if (!read_resource(source, "dat/" + fn, fb)) { note("font patch: dat/%s missing", fn.c_str()); continue; }
#ifdef _WIN32
                if (!source.root.empty()) {
                    std::string path = source.root + "/dat/" + fn;
                    uint64_t sz = 0;
                    if (file_size_utf8(path, sz)) {
                        int added = int(AddFontResourceExW(widen(path).c_str(), FR_PRIVATE, nullptr));
                        loaded_priv_fonts.push_back(fn);
                        note("font patch: dat/%s loaded (%d bytes, AddFontResourceEx=%d)", fn.c_str(), int(fb.size()), added);
                    }
                }
#else
                loaded_priv_fonts.push_back(fn);
                note("font patch: dat/%s present (%d bytes)", fn.c_str(), int(fb.size()));
#endif
            }
            std::string cf = cfg_get(cfg, "CONFIG.FONT.NAME", "");
            if (!cf.empty()) {
                if (std::find(faces.begin(), faces.end(), cf) == faces.end()) faces.insert(faces.begin(), cf);
                face = cf; face_index = 0;
                glyph_raster = nullptr;
                note("font patch: default face from Gameexe = %s", cf.c_str());
            }
        }
        // 外置辅助字体（vgemu_config.json text.font_file / VGEMU_FONT_FILE）：游戏内/补丁字体优先，仅缺失时兜底。
        if (game_cfg.text.has_font_file) {
            if (!loaded_priv_fonts.empty() || cfg_has(cfg, "CONFIG.FONT.NAME")) {
                ++cfg_font_ignored_game;
                note("[vgemu_config] font_file ignored: game-internal font takes priority (game fonts=%zu, CONFIG.FONT.NAME=%s)",
                     loaded_priv_fonts.size(), cfg_get(cfg, "CONFIG.FONT.NAME", "").c_str());
            } else {
                std::string fp, ferr;
                if (vgemu::game_config_resolve_font(game_cfg, source.root, fp, &ferr)) {
                    Bytes fb;
                    read_file_utf8(fp, fb);
                    const std::string fam = ttf_family_name(fb);
                    int added = 0;
#ifdef _WIN32
                    added = int(AddFontResourceExW(widen(fp).c_str(), FR_PRIVATE, nullptr));
#else
                    (void)added;
#endif
                    loaded_priv_fonts.push_back(fp);
                    if (!fam.empty()) {
                        if (std::find(faces.begin(), faces.end(), fam) == faces.end()) faces.insert(faces.begin(), fam);
                        face = fam; face_index = 0; glyph_raster = nullptr;
#ifdef _WIN32
                        gdi_font(face, 20);
#endif
                    }
                    ++cfg_font_applied;
                    note("[vgemu_config] font_file loaded: %s (family=%s bytes=%zu AddFontResourceEx=%d)", fp.c_str(), fam.c_str(), fb.size(), added);
                } else {
                    note("[vgemu_config] font_file ignored: %s", ferr.c_str());
                }
            }
        }
        ensure_scene_strings_not_needed();
        started = true; dead = false; title = true; dirty = true; pc = 0; st.clear(); marks.clear();
        return true;
    }
    void ensure_scene_strings_not_needed() {}

    static bool is_story_scene_name(const std::string& n) {
        if (n.empty()) return false;
        if (n[0] == '_' || n[0] == '$') return false;
        if (n.rfind("99999", 0) == 0 || n.rfind("00", 0) == 0) return false;
        if (n.find("_stella_") != std::string::npos) return true;
        unsigned char c = (unsigned char)n[0];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) return true;  // 在月/SSR：a共通… / bうぐいす… / c01… 等
        if (c >= '0' && c <= '9') return true;      // 月彼 SSR：01雨音スクールアフター_01 / 02… 等
        return false;
    }
    bool begin_scene(const std::string& n, bool keep_stack = false) {
        Scene s;
        if (!archive.scene(n, key, s)) {
            fail("scene not found/invalid: " + n);
            return false;
        }
        current = std::move(s);
        scene_name = n; pc = 0; line = 0; st.clear(); marks.clear(); gosub_stack.clear();
        if (!keep_stack) { scene_stack.clear(); scene_hops = 0; }
        story_layers.clear(); text.clear(); name.clear(); pending_text.clear(); pages.clear();
        date_title.clear(); page_index = 0; dirty = true; bg_name.clear(); sprite_name.clear(); wait_mode = false;
        chat_visible = false; chat_closed = true; chat_msgs.clear(); smh_visible = false;
        shown_cps = 0; auto_hold = 0; waiting_sel = false; choices.clear(); sel_result = -1;
        sel_hover = 0; sel_wait_frames = 0; sel_auto_seen = false;
        for (auto& stg : stages) stg.clear();
        cg_name.clear();
        scene_index = -1;
        for (size_t i = 0; i < archive.scene_count(); ++i)
            if (archive.name_at(i) == n) { scene_index = int(i); break; }
        note("scene -> %s (code=%zu strings=%zu labels=%zu)", n.c_str(), current.code.size(),
             current.strings.size(), current.labels.size());
        return true;
    }
    // 顶层场景自然结束：先返回 FARCALL 调用者；否则顺序进入下一个剧情场景（连续场景自动切换）。
    bool finish_scene() {
        if (!scene_stack.empty()) {
            CallFrame f = std::move(scene_stack.back());
            scene_stack.pop_back();
            current = std::move(f.scene);
            scene_name = f.name; pc = f.pc; line = int(f.line);
            gosub_stack.clear(); st.clear(); marks.clear();
            scene_index = -1;
            for (size_t i = 0; i < archive.scene_count(); ++i)
                if (archive.name_at(i) == f.name) { scene_index = int(i); break; }
            for (auto& stg : stages) stg.clear();
            waiting_sel = false; choices.clear(); sel_result = -1; wait_mode = false;
            dirty = true;
            ++scene_calls;
            note("scene return -> %s (pc=%zu)", scene_name.c_str(), pc);
            return true;
        }
        if (!new_abi) return false;
        int next = -1;
        for (size_t i = size_t(std::max(0, scene_index + 1)); i < archive.scene_count(); ++i) {
            const std::string& nm = archive.name_at(i);
            if (nm == scene_name) continue;
            if (is_story_scene_name(nm)) { next = int(i); break; }
        }
        if (next < 0) return false;
        if (scene_hops >= kMaxSceneHops) { note("scene chain hop limit reached (%d)", scene_hops); return false; }
        std::string nn = archive.name_at(size_t(next));
        if (!begin_scene(nn, true)) return false;
        ++scene_hops;
        note("auto next scene #%d -> %s", scene_hops, nn.c_str());
        return true;
    }

    // ---------- 场景解释器 ----------
    struct Arg {
        int form = 10;
        int64_t i = 0;
        std::string s;
        std::vector<Arg> list;
        std::vector<int64_t> ref;  // form==99: 嵌套元素链
    };
    struct Desc { int form = 10; std::vector<Desc> list; };
    std::vector<Desc> read_arg_descs(int depth = 0) {
        uint32_t count = uint32_t(take_u32());
        if (dead || count > 256 || depth > 8) { fail("bad arg descriptor list"); return {}; }
        std::vector<Desc> ds(count);
        for (uint32_t k = 0; k < count; ++k) {
            int f = take_u32();
            ds[k].form = f;
            if (f == -1) ds[k].list = read_arg_descs(depth + 1);
        }
        return ds;
    }
    std::vector<Arg> read_arg_list(int depth = 0) {
        auto ds = read_arg_descs(depth);
        if (dead) return {};
        const size_t count = ds.size();
        // 栈顶是最后一个实参；依次弹出后再反转得到源码顺序
        std::vector<Arg> tmp(count);
        for (size_t k = 0; k < count; ++k) {
            int f = ds[k].form;
            tmp[k].form = f;
            if (f == -1) {
                // 嵌套列表（命名参数等）：消耗其描述对应的一个栈槽（占位）
                Val v = pop();
                tmp[k].i = v.i; tmp[k].s = v.s;
            } else if (f == 20 || f == 23) {
                tmp[k].s = pops();
            } else if (f == 10 || f == 13 || f == 30) {
                tmp[k].i = int64_t(uint32_t(popi()));
            } else {
                // 非标量实参（OBJECT/MWND/STAGE 等元素引用）：从最近的 ELM_POINT 起取一段元素链。
                tmp[k].form = 99;
                if (!marks.empty()) {
                    size_t m = std::min(marks.back(), st.size());
                    marks.pop_back();
                    for (size_t q = m; q < st.size(); ++q) tmp[k].ref.push_back(st[q].form == 20 ? 0 : st[q].i);
                    st.resize(m);
                }
            }
        }
        std::vector<Arg> args(count);
        for (size_t k = 0; k < count; ++k) args[k] = std::move(tmp[count - 1 - k]);
        for (size_t k = 0; k < count; ++k) {
            const size_t src = count - 1 - k;
            if (!ds[src].list.empty()) {
                // 仅保存描述树，供调试/扩展；当前按占位值处理
                for (const auto& nd : ds[src].list) {
                    Arg a; a.form = nd.form; args[k].list.push_back(std::move(a));
                }
            }
        }
        return args;
    }

    void commit_message() {
        // 将 pending_text 分页（每页最多 3 行），按真实中文字体绘制
        pending_text = strip_simple_markup(pending_text);
        if (pending_text.empty()) { dirty = true; return; }
        int lh = msg_size + msg_size / 6 + 2;
        int ty = text_y;
        // 1280 宽保持旧排版（min(W-msg_x-24, 820)）；更宽画布按比例扩展；NOVEL_MODE 用 MOJI_CNT。
        int maxw = std::min(W - msg_x - 24, W * 820 / 1280);
        if (text_cols > 0) maxw = std::min(W - msg_x - 8, text_cols * msg_size + 4);
        int lines_per_page = text_rows > 0 ? text_rows : std::max(1, (H - ty - 12) / lh);
        auto lines = soft_wrap_text(pending_text, msg_size, maxw);
        pages.clear();
        for (size_t i = 0; i < lines.size(); i += size_t(lines_per_page)) {
            std::string pg;
            for (size_t j = i; j < lines.size() && j < i + size_t(lines_per_page); ++j) {
                if (!pg.empty()) pg += "\n";
                pg += lines[j];
            }
            pages.push_back(pg);
        }
        page_index = 0;
        text = pages.empty() ? pending_text : pages[0];
        shown_cps = tw_enabled ? 0 : utf8_count(text);
        auto_hold = 0;
        pending_text.clear();
        dirty = true;
    }
    // 原脚本可能内嵌 ruby/换行/等待控制符；当前仅保留可打印文本与中文标点。
    static std::string strip_simple_markup(const std::string& in) {
        std::string out;
        out.reserve(in.size());
        for (size_t i = 0; i < in.size(); ++i) {
            unsigned char c = (unsigned char)in[i];
            if (c == '\r') continue;
            out.push_back(char(c));
        }
        return out;
    }

    // 宿主对 sys20_adv00（剧本高级显示封装场景）的语义转发：
    //   (1, mode, name)                 背景；mode 0=直接，4/6=淡入黑，20=切换
    //   (17, ?, ?, name, max, max)      人物立绘（g00/<name>.g00 cut0）
    // 其他子命令/辅助场景按 no-op 处理并记录覆盖情况。
    void handle_adv(const std::vector<Arg>& a) {
        const int sub = a.size() > 1 ? int(a[1].i) : -1;
        if (sub == 1 && a.size() > 3) {
            const std::string& bg = a[3].s;
            bg_name = bg;
            if (bg.empty()) { erase_layer(story_layers, 0); return; }
            if (!set_layer(story_layers, 0, bg, 0, 0, 0)) note("BG missing: %s", bg.c_str());
            else note("BG -> %s", bg.c_str());
            return;
        }
        if (sub == 17 && a.size() > 4) {
            const std::string& ch = a[4].s;
            sprite_name = ch;
            if (ch.empty()) { erase_layer(story_layers, 1); return; }
            if (!set_layer(story_layers, 1, ch, 0, 0, 0)) note("CHR missing: %s", ch.c_str());
            else note("CHR -> %s", ch.c_str());
            return;
        }
        note("sys20_adv00: unhandled sub=%d argc=%zu (no-op)", sub, a.size());
    }

    // ---------- 新 ABI（終のステラ/在月/SSR）显示模型 ----------
    static std::string classify_asset(const std::string& n) {
        std::string lo = siglus::lower_ascii(n);
        if (lo.empty()) return "";
        if (lo.rfind("bg", 0) == 0) return "bg";
        if (lo.rfind("cg", 0) == 0 || lo.rfind("ev", 0) == 0) return "cg";
        if (lo.rfind("bu_", 0) == 0 || lo.rfind("chr", 0) == 0 || lo.rfind("ch_", 0) == 0 || lo.rfind("tati", 0) == 0)
            return "chr";
        return "";
    }
    void show_bg(const std::string& n) {
        if (n.empty()) { if (!bg_name.empty()) { bg_name.clear(); erase_layer(story_layers, 0); } return; }
        if (bg_name == n && story_layers.count(0)) return;
        bg_name = n;
        // 背景切回通常表示前一段 CG/演出结束：清掉上一张 CG 覆盖层，避免遮挡背景与立绘
        if (!cg_name.empty()) { cg_name.clear(); erase_layer(story_layers, 2); }
        if (!set_layer(story_layers, 0, n, 0, 0, 0)) { note("BG missing: %s", n.c_str()); erase_layer(story_layers, 0); }
        else note("BG -> %s", n.c_str());
    }
    // 立绘逻辑名 → 实际 g00 资源名。
    //  終のステラ: bu_<ch><set>0_<nn> → BS<set>_<CH>01_BASE01（立绘复合底图；F01_nn 为表情部件）
    //  在月/SSR  : bu_<ch><mm>_<nn> → BU_<CH><grp>_<NN>B 等
    std::string resolve_sprite_asset(const std::string& n) {
        std::string lo = siglus::lower_ascii(n);
        if (lo.rfind("bu_", 0) != 0 || lo.size() < 6) {
            if (auto p = image(n, 0, true)) return n;
            return "";
        }
        std::string rest = lo.substr(3);
        std::string ch = rest.substr(0, 2);
        std::string CH = upper_ascii(ch);
        size_t us = rest.find('_');
        std::string nn = us == std::string::npos ? rest.substr(2) : rest.substr(us + 1);
        std::string NN = upper_ascii(nn);
        std::vector<std::string> cands;
        std::vector<std::string> nns{NN};
        if (NN.size() > 2) nns.push_back(NN.substr(0, 2));
        if (NN.size() > 2 && NN[0] == '1') nns.push_back(NN.substr(1));
        if (rest.size() >= 3 && rest[2] >= '1' && rest[2] <= '3') {
            std::string st(1, rest[2]);
            for (const char* outfit : {"01", "02", "03"})
                cands.push_back("BS" + st + "_" + CH + outfit + "_BASE01");
            for (const auto& nnv : nns)
                cands.push_back("BS" + st + "_" + CH + "_F01_" + nnv);
        }
        auto add_bu = [&](const std::string& NNx) {
            for (const char* grp : {"10", "11", "20", "21", "30", "31", "40", "41", "50", "51", "52",
                                    "60", "61", "62", "70", "71", "12", "13", "22", "23"}) {
                cands.push_back("BU_" + CH + grp + "_" + NNx + "B");
                cands.push_back("BU_" + CH + grp + "_" + NNx);
            }
        };
        for (const auto& nnv : nns) add_bu(nnv);
        cands.push_back(upper_ascii(lo));
        for (const auto& c : cands) {
            if (auto p = image(c, 0, true)) return c;
        }
        return "";
    }
    void show_sprite(const std::string& n, int x = 0, int y = 0, int scale_x = 1000, int scale_y = 1000, int alpha = 255) {
        if (n.empty()) { sprite_name.clear(); erase_layer(story_layers, 1); return; }
        std::string old_sprite = sprite_name;
        sprite_name = n;
        // 显示立绘时若上一张 CG 仍覆盖，先撤掉 CG 层（演出回到人物对话）
        if (!cg_name.empty() && story_layers.count(2)) { cg_name.clear(); erase_layer(story_layers, 2); }
        std::string asset = new_abi ? resolve_sprite_asset(n) : std::string();
        if (new_abi) {
            if (asset.empty()) {
                // 表情差分资源缺失时，若仍是同一角色则保留当前立绘，避免画面闪烁消失
                bool same_char = old_sprite.size() >= 5 && n.size() >= 5 && siglus::lower_ascii(old_sprite.substr(0, 5)) == siglus::lower_ascii(n.substr(0, 5));
                if (!same_char || !story_layers.count(1)) { note("CHR missing: %s", n.c_str()); erase_layer(story_layers, 1); }
                return;
            }
            auto p = image(asset, 0, true);
            if (!p) { erase_layer(story_layers, 1); return; }
            int dw = p->image.width, dh = p->image.height;
            // 放大立绘（1709x2920 / 1500x1500 等）等比缩至画布约 92% 高度，再应用 STAGE 的 SCALE 系数。
            int px = 0, py = 0;
            bool centered = (x == 0 && y == 0);
            if (dh > H || dw > W) {
                double sc = std::min(double(H) * 0.92 / dh, double(W) * 0.96 / dw);
                dw = int(dw * sc); dh = int(dh * sc);
            }
            if (centered) { px = (W - dw) / 2; py = H - dh - H / 40; }
            else {
                // STAGE 以画布中心/底部为锚点：x 为水平中心偏移，y 为底部纵向偏移（脚本坐标系）。
                double sx = scale_x > 0 ? scale_x / 1000.0 : 1.0;
                double sy = scale_y > 0 ? scale_y / 1000.0 : 1.0;
                // 脚本 x,y 多为“中心点”坐标：将其换算成左上角
                int base_dw = dw, base_dh = dh;
                dw = int(dw * std::clamp(sx, 0.05, 8.0));
                dh = int(dh * std::clamp(sy, 0.05, 8.0));
                px = x - (dw - base_dw) / 2 - dw / 2;
                py = y - dh;
                if (px < -W * 2 || px > W * 2) px = (W - dw) / 2;
                if (py < -H * 2 || py > H * 2) py = H - dh;
                px = std::clamp(px, -W, W);
                py = std::clamp(py, -H, H);
            }
            story_layers[1] = {p, px, py, dw, dh, uint8_t(std::clamp(alpha, 0, 255)), asset, 0};
            dirty = true;
            note("CHR -> %s (asset=%s %dx%d @%d,%d s=%d,%d a=%d)", n.c_str(), asset.c_str(), dw, dh, px, py, scale_x, scale_y, alpha);
            return;
        }
        if (!set_layer(story_layers, 1, n, x, y, 0)) { note("CHR missing: %s", n.c_str()); erase_layer(story_layers, 1); }
        else { story_layers[1].x = x; story_layers[1].y = y; note("CHR -> %s @%d,%d", n.c_str(), x, y); }
    }
    // 把差分部件（同尺寸、带 alpha 的 BGRA）叠加到底图上。
    static void alpha_over_bgra(Image& dst, const Image& src) {
        if (src.width != dst.width || src.height != dst.height || dst.bgra.size() < size_t(dst.width) * dst.height * 4) return;
        const size_t n = size_t(dst.width) * size_t(dst.height);
        for (size_t i = 0; i < n; ++i) {
            const uint8_t* s = src.bgra.data() + i * 4;
            const int a = (src.has_alpha ? s[3] : 255);
            if (a <= 0) continue;
            if (a >= 255) { for (int c = 0; c < 3; ++c) dst.bgra[i * 4 + c] = s[c]; dst.bgra[i * 4 + 3] = 255; continue; }
            uint8_t* d = dst.bgra.data() + i * 4;
            for (int c = 0; c < 3; ++c) d[c] = uint8_t((s[c] * a + d[c] * (255 - a)) / 255);
            d[3] = 255;
        }
    }
    // 差分部件名：CG_<ID>_FACE / _FACE2；返回叠加在 base_asset 之上的部件列表。
    std::shared_ptr<const G00Cut> composite_cg(const std::string& logical, const std::string& base_asset,
                                               const std::vector<std::string>& parts, std::string& used) {
        std::string key = "cgc:" + siglus::lower_ascii(logical);
        auto it = composite_cache.find(key);
        if (it != composite_cache.end()) return it->second;
        auto base = image(base_asset, 0, true);
        if (!base) return {};
        G00Cut out = *base;
        out.image.has_alpha = true;
        if (out.image.bgra.size() != size_t(out.image.width) * size_t(out.image.height) * 4) return base;
        int applied = 0;
        for (const auto& pn : parts) {
            auto part = image(pn, 0, true);
            if (!part) continue;
            if (part->image.width != out.image.width || part->image.height != out.image.height) continue;
            alpha_over_bgra(out.image, part->image);
            ++applied;
            if (!used.empty()) used += "+";
            used += pn;
        }
        auto sp = std::make_shared<const G00Cut>(std::move(out));
        if (composite_cache.size() > 48) composite_cache.clear();
        composite_cache[key] = sp;
        cg_parts_used = applied;
        return sp;
    }
    void show_cg(const std::string& n) {
        if (n.empty()) { cg_name.clear(); erase_layer(story_layers, 2); return; }
        cg_name = n;
        auto p = image(n, 0, new_abi);
        std::string used = n;
        if (!p && new_abi) {
            // SSR/在月：CG 由 BASE + FACE + FACE2 等部件合成；逻辑名缺失时按同前缀找 BASE 底图并叠加差分。
            std::string lo = siglus::lower_ascii(n);
            std::vector<std::string> cands;      // (base, prefix)
            std::vector<std::string> prefixes;
            size_t pos = lo.rfind('_');
            while (pos != std::string::npos && pos > 2) {
                std::string pre_up = upper_ascii(lo.substr(0, pos));
                std::string pre_lo = lo.substr(0, pos);
                cands.push_back(pre_up + "_BASE___000");
                prefixes.push_back(pre_up);
                cands.push_back(pre_up + "_BASE");
                prefixes.push_back(pre_up);
                cands.push_back(pre_lo + "_base___000");
                prefixes.push_back(pre_up);
                if (pos == 0) break;
                pos = lo.rfind('_', pos - 1);
            }
            for (size_t ci = 0; ci < cands.size(); ++ci) {
                if (auto q = image(cands[ci], 0, true)) {
                    p = q; used = cands[ci];
                    // 只在找到 BASE 底图时才尝试叠加 FACE/FACE2 差分（避免把无关资源当差分）
                    if (cands[ci].find("BASE") != std::string::npos || cands[ci].find("base") != std::string::npos) {
                        const std::string& pre = prefixes[ci];
                        std::vector<std::string> parts;
                        for (const char* suf : {"_FACE", "_FACE2", "_EX"}) {
                            std::string pn = pre + suf;
                            Bytes prob;
                            if (read_resource(source, "g00/" + pn + ".g00", prob) ||
                                read_resource(source, "g00/" + upper_ascii(pn) + ".g00", prob) ||
                                read_resource(source, "g00/" + siglus::lower_ascii(pn) + ".g00", prob))
                                parts.push_back(pn);
                        }
                        if (!parts.empty()) {
                            std::string used_parts;
                            if (auto cp = composite_cg(n, used, parts, used_parts)) {
                                p = cp;
                                used += "[" + used_parts + "]";
                            }
                        }
                    }
                    break;
                }
            }
        }
        if (!p) { note("CG missing: %s", n.c_str()); erase_layer(story_layers, 2); return; }
        story_layers[2] = {p, 0, 0, 0, 0, 255, used, 0};
        dirty = true;
        note("CG -> %s (asset=%s)", n.c_str(), used.c_str());
    }
    void refresh_stage_obj(const StageObj& o) {
        if (o.name.empty()) return;
        if (o.tag == "bg") show_bg(o.name);
        else if (o.tag == "chr") {
            if (sprite_name != o.name || o.x != 0 || o.y != 0 || o.scale_x != 1000 || o.scale_y != 1000 || o.alpha != 255)
                show_sprite(o.name, o.x, o.y, o.scale_x, o.scale_y, o.alpha);
        }
        else if (o.tag == "cg") show_cg(o.name);
    }
    void unbind_stage_obj(const StageObj& o) {
        if (o.name.empty()) return;
        if (!movie_name.empty() && o.name == movie_name) { stop_movie(); return; }
        if (o.tag == "bg" && bg_name == o.name) show_bg("");
        else if (o.tag == "chr" && sprite_name == o.name) show_sprite("");
        else if (o.tag == "cg" && cg_name == o.name) show_cg("");
    }
    void handle_stage(const std::vector<int32_t>& elm, const std::vector<Arg>& a) {
        if (elm.empty()) return;
        int stage = -1, idx = -1, op = -100;
        if (elm[0] == 49) {  // GLOBAL.STAGE[-1][stage][OBJECT][-1][idx][op]
            if (elm.size() >= 6 && elm[1] == -1 && elm[3] == 2 && elm[4] == -1) {
                stage = elm[2]; idx = elm[5]; op = elm.size() > 6 ? elm[6] : -100;
            } else return;
        } else {
            stage = elm[0] == 37 ? 0 : elm[0] == 38 ? 1 : 2;  // BACK/FRONT/NEXT
            if (elm.size() == 3 && elm[1] == 2 && elm[2] == -1) return;  // 列表级操作（未用）
            if (elm.size() >= 4 && elm[1] == 2 && elm[2] == -1) {
                idx = elm[3]; op = elm.size() >= 5 ? elm[4] : -100;
            } else if (elm.size() >= 5 && elm[1] == -1 && elm[2] == stage && elm[3] == 2 && elm[4] == -1) {
                stage = elm[2]; idx = elm.size() > 5 ? elm[5] : -1; op = elm.size() > 6 ? elm[6] : -100;
            } else return;
        }
        if (stage < 0 || stage > 2 || idx < 0 || idx > 8192) return;
        auto& stg = stages[stage];
        if (op == 38 || op == 39 || op == 40 || op == 120 || op == 122 || op == 143 || op == 130 || op == 132 || op == 165 || op == 174) {
            StageObj o; o.created = true;
            const size_t argc = a.size();
            for (size_t k = 0; k < std::min<size_t>(argc, 2); ++k)
                if (a[k].form == 20 && !a[k].s.empty()) { o.name = a[k].s; break; }
            bool disp = false;
            if (argc >= 2) disp = a[1].form == 10 ? a[1].i != 0 : true;
            if (argc >= 4) { o.x = int(a[2].i); o.y = int(a[3].i); }
            if (argc >= 5) o.patno = int(a[4].i);
            o.visible = disp;
            o.tag = classify_asset(o.name);
            if (op == 120 || op == 122 || op == 143) {  // create_movie / create_movie_wait / create_movie_wait_key（单次播放）
                o.tag = "movie";
                if (!o.name.empty()) start_movie(o.name, false);
            }
            auto prev = stg.find(idx);
            if (prev != stg.end() && (prev->second.name != o.name || prev->second.tag != o.tag)) unbind_stage_obj(prev->second);
            stg[idx] = o;
            if (o.visible && !o.name.empty()) refresh_stage_obj(o);
            return;
        }
        auto it = stg.find(idx);
        if (op == 36) {  // FREE
            if (it != stg.end()) { unbind_stage_obj(it->second); stg.erase(it); }
            return;
        }
        if (op == 35 || op == 37) {  // INIT / INIT_PARAM
            if (it != stg.end()) { it->second.x = it->second.y = 0; it->second.scale_x = it->second.scale_y = 1000; it->second.alpha = 255; }
            return;
        }
        if (it == stg.end()) { StageObj o; o.created = true; stg[idx] = o; it = stg.find(idx); }
        StageObj& o = it->second;
        int val_i = 0; std::string val_s; bool has_s = false;
        if (!a.empty()) {
            if (a[0].form == 20) { val_s = a[0].s; has_s = true; } else val_i = int(a[0].i);
        }
        bool eve = (op == 51 || op == 64 || op == 67 || op == 68 || op == 72 || op == 77 || op == 69);
        if (eve && a.size() >= 2) {
            if (op == 72 && a[0].form != 20) val_i = int(a[0].i);  // TR_EVE: [tr, time, ...]
            else {
                for (size_t k = 1; k < a.size(); ++k) if (a[k].form == 10) { val_i = int(a[k].i); break; }
            }
        }
        switch (op) {
            case 0: {  // DISP
                bool nv = has_s ? !val_s.empty() : (val_i != 0);
                if (nv != o.visible) { o.visible = nv; if (nv) refresh_stage_obj(o); else unbind_stage_obj(o); }
                break;
            }
            case 1: o.patno = val_i; refresh_stage_obj(o); break;
            case 2: o.layer = val_i; break;
            case 3: case 51: o.x = val_i; refresh_stage_obj(o); break;
            case 4: case 64: o.y = val_i; refresh_stage_obj(o); break;
            case 12: case 67: o.scale_x = val_i; break;
            case 13: case 68: o.scale_y = val_i; break;
            case 23: case 72: o.alpha = std::clamp(val_i, 0, 255); refresh_stage_obj(o); break;
            case 55: o.order = val_i; break;
            case 120: case 121: case 122: case 143:
                // create_movie(120)/create_movie_loop(121)/create_movie_wait(122)/create_movie_wait_key(143)：
                // STAGE.BACK[-1][id][121]("ef_bath01",1,0,0) → 播放 mov/<name>.omv 过场/特效动画（121 循环）
                if (has_s && !val_s.empty()) { o.name = val_s; o.tag = "movie"; start_movie(val_s, op == 121); }
                break;
            case 171: stop_movie(); break;               // end_movie_loop
            case 125: movie_paused = true; break;         // pause_movie
            case 126: movie_paused = false; break;        // resume_movie
            case 172: break;                               // set_movie_auto_free (no-op)
            default: break;
        }
        if (op == 1 && has_s) { std::string t = classify_asset(val_s); if (!t.empty()) { o.name = val_s; o.tag = t; refresh_stage_obj(o); } }
    }
    void assign_stage_chain(const std::vector<int32_t>& chain, const Val& rhs) {
        Arg ar;
        if (rhs.form == 20) { ar.form = 20; ar.s = rhs.s; } else { ar.form = 10; ar.i = rhs.i; }
        std::vector<Arg> aa{ar};
        handle_stage(chain, aa);
    }
    // 过场 wipe：在 N 帧内由全屏黑/白淡出到新画面，并递增 transition 计数。
    void start_wipe(const std::string& wname, int dur_ms) {
        if (!new_abi) return;
        wipe_kind = wname;
        wipe_white = (wname.find("white") != std::string::npos || wname.find("flash") != std::string::npos) ? 1 : 0;
        int total = dur_ms > 0 ? dur_ms * 60 / 1000 : 12;
        wipe_total = std::clamp(total, 8, 40);
        wipe_frames = wipe_total;
        ++transition_events;
        dirty = true;
    }
    int choice_font_size() const {
        return std::clamp(parse_int(cfg_get(cfg, "SELBTN.000.MOJI_SIZE", "30"), 30), 16, 80);
    }
    void layout_choices() {
        if (choices.empty()) { sel_rect_xy.clear(); return; }
        int size = choice_font_size();
        int maxw = 0;
        for (const auto& c : choices) maxw = std::max(maxw, soft_text_width(c, size));
        sel_rect_w = std::clamp(maxw + 112, 360, std::max(360, int(W * 0.72)));
        sel_rect_h = size + 44;
        sel_gap = 20;
        int n = int(choices.size());
        int total = n * sel_rect_h + (n - 1) * sel_gap;
        int y0 = std::clamp((H - total) / 2 - H / 12, 24, std::max(24, H - total - 24));
        int x0 = (W - sel_rect_w) / 2;
        sel_rect_xy.clear();
        for (int i = 0; i < n; ++i) sel_rect_xy.push_back({x0, y0 + i * (sel_rect_h + sel_gap)});
    }
    // 选定分支：压入 SELBTN 返回值并恢复 VM 执行。
    void resolve_choice(int idx) {
        if (!waiting_sel || choices.empty()) return;
        int n = int(choices.size());
        idx = std::clamp(idx, 0, n - 1);
        sel_result = idx;
        sel_hover = idx;
        waiting_sel = false;
        note("choice resolved -> %d [%s] (return_form=%d)", idx, choices[size_t(idx)].c_str(), sel_return_form);
        pushi(idx, 10);
        dirty = true;
    }
    std::set<std::string> user_logged;
    void user_command(uint32_t idx, const std::vector<Arg>& a) {
        const std::string& name = archive.cmd_name(idx);
        if (name.empty()) {
            if (user_logged.insert("#" + std::to_string(idx)).second) note("user cmd #%u (unnamed) -> no-op", idx);
            return;
        }
        // 诊断追踪（VGEMU_SIGLUS_TRACE=1）：打印每个用户命令首次调用的实参（过滤器/长片/SMH 等参数形态核对）
        {
            static const bool trace_on = std::getenv("VGEMU_SIGLUS_TRACE") != nullptr;
            if (trace_on && user_logged.insert("trace:" + name).second) {
                std::string line = name + "(";
                for (size_t k = 0; k < a.size(); ++k) {
                    if (k) line += ",";
                    char nb[32];
                    if (a[k].form == 20 || a[k].form == 23) line += "\"" + a[k].s + "\"";
                    else { std::snprintf(nb, sizeof nb, "%lld", (long long)a[k].i); line += nb; }
                }
                line += ")";
                note("user cmd args: %s", line.c_str());
            }
        }
        // ---------- 滤镜 / 抖动 / 闪光（OMV 过场与正片合成参数） ----------
        {
            auto collect_ints = [&](std::vector<int>& out) {
                for (const auto& v : a) if (v.form != 20 && v.form != 23) out.push_back(int(v.i));
            };
            std::vector<int> iv; collect_ints(iv);
            if (name.find("filter") != std::string::npos) {
                if (name.find("delete_movie_filter_animation") != std::string::npos) {
                    // 实测调用 (0,380,1500,0)：结束滤镜动画（若当前激活，则按第二实参时长线性淡出到 0）
                    ++filter.deleted;
                    if (filter.active && filter.strength > 0) {
                        int ms = iv.size() >= 2 && iv[1] > 0 ? iv[1] : 300;
                        filter.fade_from = filter.strength; filter.fade_to = 0;
                        filter.fade_start = frame_counter; filter.fade_frames = std::max(1, ms * 60 / 1000);
                        note("filter: delete_movie_filter_animation args=%zu -> fade out %d->0 over %d frames", iv.size(), filter.strength, filter.fade_frames);
                    } else {
                        filter.active = false; filter.strength = 0;
                        note("filter: delete_movie_filter_animation args=%zu -> off", iv.size());
                    }
                    dirty = true; return;
                }
                if (name.find("set_filter_color") != std::string::npos) {
                    // 实测调用 (0,0,0,255)：r,g,b,a（0..255）
                    int vals[4] = {0, 0, 0, 255};
                    for (int k = 0; k < 4 && k < int(iv.size()); ++k) vals[k] = std::clamp(iv[k], 0, 255);
                    filter.r = vals[0]; filter.g = vals[1]; filter.b = vals[2]; filter.a = vals[3];
                    note("filter: set_filter_color r=%d g=%d b=%d a=%d (args=%zu)", filter.r, filter.g, filter.b, filter.a, iv.size());
                    return;
                }
                if (name.find("set_filter_target") != std::string::npos) {
                    if (!iv.empty()) filter.target = iv[0];
                    return;
                }
                if (name.find("create_movie_filter") != std::string::npos || name.find("create_filter_screen") != std::string::npos) {
                    // 实测调用 (0,150,0,0,1) / (0,380,0,0,1)：以 set_filter_color 的 RGBA 为滤色，从该色淡入画面
                    // （mode=0 → 当前叠加 alpha a 线性衰减到 0，时长 = 第二实参 ms；mode=1 → 反向淡入）。
                    filter.active = true; ++filter.created; ++filter_events;
                    int mode = iv.size() >= 1 ? iv[0] : 0;
                    int ms = iv.size() >= 2 && iv[1] > 0 ? iv[1] : 0;
                    if (name.find("create_filter_screen") != std::string::npos && iv.size() >= 4)
                        filter.a = std::clamp(iv[3], 0, 255);
                    filter.fade_from = (mode == 1) ? 0 : filter.a;
                    filter.fade_to = (mode == 1) ? filter.a : 0;
                    filter.strength = filter.fade_from;
                    filter.fade_start = frame_counter;
                    filter.fade_frames = ms > 0 ? std::max(1, ms * 60 / 1000) : 1;
                    note("filter: %s args=[%s] -> on color=(%d,%d,%d) a=%d mode=%d fade %d->%d over %d frames", name.c_str(),
                         [&] { std::string s; char b[16]; for (size_t k = 0; k < iv.size(); ++k) { std::snprintf(b, sizeof b, "%s%d", k ? "," : "", iv[k]); s += b; } return s; }().c_str(),
                         filter.r, filter.g, filter.b, filter.a, mode, filter.fade_from, filter.fade_to, filter.fade_frames);
                    dirty = true; return;
                }
            }
            if (name.find("screen_shake") != std::string::npos) {
                if (iv.size() >= 3) { shake_frames = std::clamp(iv[2], 1, 240); shake_amp = std::clamp(std::abs(iv[1]), 0, 64); }
                else if (iv.size() >= 2) { shake_frames = std::clamp(std::abs(iv[1]), 1, 240); shake_amp = std::clamp(std::abs(iv[0]), 0, 64); }
                if (shake_frames > 0) note("shake: %s args=%zu -> frames=%d amp=%d", name.c_str(), iv.size(), shake_frames, shake_amp);
                dirty = true; return;
            }
            if (name.find("flash_screen_color") != std::string::npos) {
                if (iv.size() >= 3) { flash_r = std::clamp(iv[0], 0, 255); flash_g = std::clamp(iv[1], 0, 255); flash_b = std::clamp(iv[2], 0, 255); }
                flash_frames = iv.size() >= 4 ? std::clamp(std::abs(iv[3]) * 60 / 1000, 1, 120) : 8;
                note("flash: %s args=%zu -> rgb=%d,%d,%d frames=%d", name.c_str(), iv.size(), flash_r, flash_g, flash_b, flash_frames);
                dirty = true; return;
            }
        }
        // wipe/转场：仅 $$wipe_exec（及带正整数时长的 wipe 命令）播放淡入过场；
        // $$wipe_effects_base / wipe_prm / wipe_copy 只是参数准备，不触发全屏遮罩。
        {
            bool is_exec = name.find("wipe_exec") != std::string::npos;
            bool is_other_wipe = name.find("wipe") != std::string::npos && name.find("wipe_prm") == std::string::npos &&
                                 name.find("wipe_copy") == std::string::npos && name.find("wipe_effects_base") == std::string::npos;
            int dur = 0;
            for (size_t i = a.size(); i-- > 0;) {
                if (a[i].form == 10) { dur = int(a[i].i); break; }
            }
            if (is_exec || (is_other_wipe && dur > 0)) {
                start_wipe(name, dur);
                if (user_logged.insert(name).second) note("wipe %s (%zu args dur=%d)", name.c_str(), a.size(), dur);
                return;
            }
            if (is_other_wipe || name.find("wipe_effects_base") != std::string::npos) return;  // 参数准备/空操作
        }
        // 背景 / CG / 立绘显示封装：按名参与实参中的资源名更新显示
        const bool is_bg_cmd = name.find("bg_object") != std::string::npos || name == "$$bg_disp" || name.find("_bg_") != std::string::npos;
        const bool is_cg_cmd = name.find("cg_object") != std::string::npos || name == "$$cg_disp" || name.find("_cg_") != std::string::npos;
        const bool is_chr_cmd = name.find("chr_object") != std::string::npos || name == "$$chr_disp";
        std::string asset;
        for (const auto& v : a) if (v.form == 20 && !v.s.empty() && !classify_asset(v.s).empty()) { asset = v.s; break; }
        if (!asset.empty() && (is_bg_cmd || is_cg_cmd || is_chr_cmd)) {
            std::string tag = classify_asset(asset);
            if (is_bg_cmd || tag == "bg") show_bg(asset);
            else if (is_cg_cmd || tag == "cg") show_cg(asset);
            else if (is_chr_cmd || tag == "chr") show_sprite(asset);
            return;
        }
        if (name == "$$exist_div_cgfile" || name == "$$check_div_cgfile") {
            // 返回值：假定 CG 分文件存在（走常规 CG 显示分支）
            return;
        }
        if (user_logged.insert(name).second) note("user cmd %s (%zu args) -> no-op", name.c_str(), a.size());
    }

    void command(const std::vector<int32_t>& elm, const std::vector<Arg>& a) {
        if (elm.empty() || dead) return;
        const int32_t root = elm[0];
        const int32_t op = elm.size() > 1 ? elm[1] : -1;
        auto as_i = [](const Arg& v) -> int64_t { return v.i; };
        auto as_s = [](const Arg& v) -> const std::string& { return v.s; };
        // 诊断追踪（环境变量 VGEMU_SIGLUS_TRACE=1）：打印过场/音频/辅助场景相关原生命令（找真实字节码调用形态用）
        {
            static const bool trace_on = std::getenv("VGEMU_SIGLUS_TRACE") != nullptr;
            static int trace_n = 0;
            if (trace_on && trace_n < 5000 &&
                (root == 5 || root == 18 || root == 42 || root == 43 || root == 44 || root == 45 || root == 82 || root == 74 || root == 48)) {
                ++trace_n;
                std::string line;
                char lb[64];
                for (size_t k = 0; k < elm.size(); ++k) { std::snprintf(lb, sizeof lb, "%s%d", k ? "." : "", int(elm[k])); line += lb; }
                line += "(";
                for (size_t k = 0; k < a.size(); ++k) {
                    if (k) line += ",";
                    if (a[k].form == 20 || a[k].form == 23) { line += "\"" + a[k].s + "\""; }
                    else { std::snprintf(lb, sizeof lb, "%lld", (long long)a[k].i); line += lb; }
                }
                line += ")";
                note("trace cmd pc=%zu scene=%s %s", pc, scene_name.c_str(), line.c_str());
            }
        }
        // SELBTN / 选择支：COMMAND 76(字符串选项..., 返回所选序号)。
        // 真实字节码：ELM_POINT 写回 GLOBAL[27][-1][90] ← COMMAND 76("行くなと言う","灯華の好きにさせる")
        if (root == 76 && new_abi) {
            choices.clear();
            for (const auto& v : a)
                if ((v.form == 20 || v.form == 23) && !v.s.empty()) choices.push_back(v.s);
            if (choices.empty()) return;
            waiting_sel = true; sel_hover = 0; sel_wait_frames = 0; sel_result = -1; sel_auto_seen = false;
            ++sel_events;
            std::string joined;
            for (size_t i = 0; i < choices.size(); ++i) { if (i) joined += " | "; joined += choices[i]; }
            note("choice #%d count=%zu: %s", sel_events, choices.size(), joined.c_str());
            dirty = true;
            return;
        }
        // 包级用户命令（0x7e000000 + inc_cmd 索引）：按名拦截显示封装，其余 no-op
        if (uint32_t(root) >= 0x7e000000u) {
            // 新 ABI 用户命令编码：0x7e000000 / 0x7f000000 保留高字节，低 24 位为 inc_cmd 索引
            user_command((uint32_t(root) - 0x7e000000u) & 0x00FFFFFFu, a);
            return;
        }
        switch (root) {
            case 4: {  // GLOBAL_JUMP(scene_name)
                if (!a.empty() && !a[0].s.empty()) {
                    if (begin_scene(a[0].s)) { title = false; }
                }
                return;
            }
            case 5: {  // GLOBAL_FARCALL
                if (a.empty() || a[0].s.empty()) return;
                const std::string dest = a[0].s;
                if (new_abi) {
                    if (dest == "_00bup" || dest == "_00bupSub") {
                        for (size_t i = 1; i < a.size(); ++i) {
                            if (a[i].form == 20 && !a[i].s.empty() && a[i].s.rfind("$", 0) != 0 && a[i].s[0] != '_') {
                                std::string low = siglus::lower_ascii(a[i].s);
                                if (low.find(".g00") != std::string::npos || low.find('.') != std::string::npos) continue;
                                if (low.rfind("bu_", 0) == 0 || low.rfind("chr", 0) == 0 || low.rfind("ch_", 0) == 0 || low.rfind("tati", 0) == 0) {
                                    show_sprite(a[i].s);
                                    break;
                                }
                            }
                        }
                        return;
                    }
                    if (dest == "_00grp" || dest == "_00bupSub") return;
                    if (dest == "_00bgv") {
                        // 实测调用：FARCALL _00bgv(1, "bgv_tk01") → 背景语音 wav/BGV_<PREFIX>01.nwa（NWA 解码）
                        std::string pref;
                        for (size_t k = 1; k < a.size(); ++k)
                            if (a[k].form == 20 && !a[k].s.empty()) { pref = a[k].s; break; }
                        if (!pref.empty()) {
                            std::string nm = upper_ascii(pref) + "01";  // pref 形如 "bgv_tk01" → BGV_TK0101(.nwa)
                            if (!play_se_file(nm, false)) play_se_file(upper_ascii(pref) + "01B", false);
                        }
                        return;
                    }
                    // 手机聊天浮层：_00_mess(mode, "", 0, text, time) 与 _00effects_smh（LINE 风格浮层 + 位图字形内联标记）
                    if (dest == "_00_mess") { handle_mess_farcall(a); return; }
                    if (dest == "_00effects_smh") { handle_smh_farcall(a, dest); return; }
                    if (archive.has(dest) && is_story_scene_name(dest) && scene_stack.size() < 12) {
                        CallFrame f{current, scene_name, pc, uint32_t(line)};
                        scene_stack.push_back(std::move(f));
                        if (begin_scene(dest, true)) { title = false; note("FARCALL scene -> %s (depth=%zu)", dest.c_str(), scene_stack.size()); return; }
                        scene_stack.pop_back();
                    }
                    if (ignored_farcalls++ < 30) note("FARCALL %s ignored (new ABI)", dest.c_str());
                    return;
                }
                if (dest == "sys20_adv00") handle_adv(a);
                else if (dest == "sys10_tt01" || dest == "sys10_tt00" || dest == "sys10_su00") {}
                else {
                    // 其余辅助场景（sys00_sys00/sys10_mm02/sys30_cl00/sys50_ef00_ev10/$ny_set_movie 等）不进入执行
                    ++ignored_farcalls;
                }
                return;
            }
            case 42: {  // BGM
                if (op == 0 && !a.empty()) start_bgm(as_s(a[0]));
                else if (op == 4) stop_bgm();
                else if (new_abi && a.size() >= 1 && a[0].form == 20 && op != 0 && op != 4) {
                    // 新 ABI 的其他子操作（淡出/音量等）：0=播放,4=停止之外保守忽略
                }
                return;
            }
            case 37: case 38: case 49: case 73: {  // BACK / FRONT / STAGE / NEXT
                if (new_abi) { handle_stage(elm, a); return; }
                if (root == 38) {  // FRONT / object create（Rewrite 旧 ABI：标题/局部场景用）
                    if (op == 2 && a.size() >= 5 && !a[0].s.empty()) {
                        int id = int(as_i(a[1]));
                        set_layer(story_layers, id, as_s(a[0]), int(as_i(a[2])), int(as_i(a[3])),
                                  uint32_t(std::max<int64_t>(0, as_i(a[4]))));
                    } else if (op == 3 && !a.empty()) {
                        erase_layer(story_layers, int(as_i(a[0])));
                    }
                }
                return;
            }
            case 18: {  // KOE：global.koe(voice_id)；voice_id = 场景×100000 + 条目 → koe/zNNNN.ovk[条目]（Ogg Vorbis）
                if (!a.empty() && a[0].form != 20 && a[0].i > 0) play_voice(int(a[0].i));
                return;
            }
            case 43: {  // PCM：global.pcm.play(name)[0] / stop[1]
                if (op == 0 && !a.empty() && a[0].form == 20) start_pcm(as_s(a[0]));
                else if (op == 1) stop_all_sfx();
                return;
            }
            case 44: {  // PCMCH：链形如 pcmch[-1][subop][x](...)；实测 subop=0/1/2 首参为 SE 资源名（"se_gakuen_door1" 等）
                int sub = (elm.size() >= 3 && elm[1] == -1) ? elm[2] : op;
                if ((sub == 0 || sub == 1 || sub == 2) && !a.empty() && a[0].form == 20 && !a[0].s.empty()) play_se_file(as_s(a[0]), sub == 2);
                else if (sub == 5 && a.empty()) stop_all_sfx();
                return;
            }
            case 45: {  // SE：se.play_by_file_name[5](str) / se.play[0] / stop[7]
                if ((op == 5 || op == 0) && !a.empty() && a[0].form == 20 && !a[0].s.empty()) play_se_file(as_s(a[0]), false);
                else if (op == 7) stop_all_sfx();
                return;
            }
            case 39:  // MATH / 表达式
            case 84:  // MSG_BLOCK
            case 6:   // DISP
            case 13:  // PP
            case 14:  // R
            case 115: // PAGE
                if (root == 13 || root == 14 || (new_abi && root == 115)) {
                    commit_message();
                    if (!text.empty()) { wait_mode = true; auto_hold = 0; }
                }
                return;
            case 10:  // CLOSE
            case 11:  // CLEAR
                if (new_abi) {
                    if (root == 11) { text.clear(); name.clear(); pending_text.clear(); pages.clear(); }
                    dirty = true;
                }
                return;
            case 54:  // TIMEWAIT
            case 55:  // TIMEWAIT_KEY
            case 58:  // OPEN_WAIT
            case 74:  // SET_TITLE
                if (root == 74 && !a.empty()) {
                    date_title = as_s(a[0]);
                    note("title/date: %s", date_title.c_str());
                }
                return;
            case 92:  // global getter/script state
            default: return;
        }
    }
    int ignored_farcalls = 0;

    void advance() {
        if (dead || wait_mode) return;
        int guard = budget;
        while (guard-- > 0 && !dead && !wait_mode && !waiting_sel) {
            if (!need(1)) { fail("pc past end of bytecode"); break; }
            const uint8_t op = current.code[pc++];
            switch (op) {
                case 0x00: continue;  // NOP
                case 0x01: line = take_u32(); continue;  // NL
                case 0x02: {  // PUSH form, value
                    int form = take_u32();
                    int32_t val = take_u32();
                    if (form == 20 || form == 23) pushs(str_at(uint32_t(val)));
                    else pushi(int64_t(uint32_t(val)), form);
                    continue;
                }
                case 0x03: {  // POP form
                    int form = take_u32();
                    if (form == 20 || form == 23) (void)pop(); else if (form != 0) (void)pop();
                    continue;
                }
                case 0x04: {  // COPY form (peek)
                    int form = take_u32();
                    if (!st.empty()) {
                        if (form == 20 || form == 23) pushs(st.back().s);
                        else pushi(st.back().i, form);
                    }
                    continue;
                }
                case 0x05:  // PROPERTY
                case 0x06:  // COPY_ELM
                case 0x07: {  // DEC_PROP
                    if (op == 0x05 || op == 0x06) {
                        if (op == 0x05) {
                            // 元素链求值：新 ABI 下读取按链哈希保存的局部/全局标量（如 CUR_CALL[..]），
                            // 旧 ABI（Rewrite+）保持占位 0 行为。
                            size_t m = marks.empty() ? 0 : std::min(marks.back(), st.size());
                            if (!marks.empty()) marks.pop_back();
                            if (new_abi) {
                                std::vector<int64_t> chain;
                                for (size_t q = m; q < st.size(); ++q) chain.push_back(int64_t(int32_t(st[q].i)));
                                uint64_t k = chain_key_of(chain);
                                int64_t val = 0;
                                auto it = chain_vars_i.find(k);
                                if (it != chain_vars_i.end()) val = it->second;
                                st.resize(m);
                                pushi(val, 10);
                            } else {
                                st.resize(m);
                                pushi(0, 0);
                            }
                        } else if (!marks.empty()) {
                            size_t m = marks.back();
                            if (new_abi) {
                                // 新 ABI COPY_ELM：复制链并为后续操作压入新的 ELM_POINT 标记（原链标记留给外层）。
                                size_t n0 = st.size();
                                marks.push_back(n0);
                                for (size_t i = m; i < n0; ++i) pushi(st[i].i, st[i].form);
                            } else {
                                for (size_t i = m; i < st.size(); ++i) pushi(st[i].i, st[i].form);
                            }
                        }
                    } else {
                        take_u32(); const int32_t id = take_u32();
                        pushi(vars_int.count(uint32_t(id)) ? vars_int[uint32_t(id)] : 0, 13);
                    }
                    continue;
                }
                case 0x08: {  // ELM_POINT
                    if (marks.size() < 512) marks.push_back(st.size());
                    continue;
                }
                case 0x09: continue;  // ARG (compiler metadata)
                case 0x10: {  // GOTO immediate label
                    int32_t lab = take_u32();
                    jump_label(lab);
                    if (dead || wait_mode) break;
                    continue;
                }
                case 0x11:
                case 0x12: {  // GOTO_TRUE / GOTO_FALSE
                    int32_t lab = take_u32();
                    bool cond = popi() != 0;
                    if ((op == 0x11 && cond) || (op == 0x12 && !cond)) jump_label(lab);
                    if (dead || wait_mode) break;
                    continue;
                }
                case 0x13:
                case 0x14: {  // GOSUB / GOSUBSTR (local)
                    int32_t lab = take_u32();
                    read_arg_list();
                    gosub_stack.emplace_back(pc, scene_name);
                    jump_label(lab);
                    if (dead || wait_mode) break;
                    continue;
                }
                case 0x15: {  // RETURN
                    read_arg_list();
                    if (gosub_stack.empty()) {
                        if (new_abi) {
                            // 新 ABI：顶层剧情场景自然结束 → 返回调用场景或顺序续接下一场景
                            note("scene end: %s (RETURN without gosub, pc=%zu/%zu)", scene_name.c_str(), pc, current.code.size());
                            if (finish_scene()) continue;
                            dead = true;
                            break;
                        }
                        fail("return without gosub");
                        break;
                    }
                    auto r = gosub_stack.back(); gosub_stack.pop_back();
                    if (r.second != scene_name) { fail("cross-scene gosub return not supported"); break; }
                    pc = r.first;
                    continue;
                }
                case 0x16: {  // EOF
                    if (new_abi && finish_scene()) continue;
                    dead = true;
                    if (error.empty() && !new_abi) error = "scene EOF: " + scene_name;
                    break;
                }
                case 0x20: {  // ASSIGN left_form right_form arg_list_id
                    int lform = take_u32(), rform = take_u32(); (void)take_u32();
                    Val rhs = pop();
                    if (!marks.empty()) {
                        size_t m = std::min(marks.back(), st.size());
                        marks.pop_back();
                        // left element chain (int codes) sits at [m, st.size())
                        std::vector<int32_t> chain;
                        if (new_abi)
                            for (size_t q = m; q < st.size(); ++q) chain.push_back(int32_t(st[q].i));
                        int32_t prop = st.size() - m >= 1 ? int32_t(st.back().i) : -1;
                        st.resize(m);
                        bool stage_target = new_abi && chain.size() >= 4 &&
                                            (chain[0] == 37 || chain[0] == 38 || chain[0] == 49 || chain[0] == 73);
                        if (stage_target) {
                            assign_stage_chain(chain, rhs);
                        } else if (new_abi) {
                            uint64_t k = chain_key_of(chain);
                            if (rform == 20 || rform == 23) chain_vars_s[k] = rhs.s;
                            else chain_vars_i[k] = rhs.i;
                            if (lform == 13 || lform == 23) {
                                if (rform == 20 || rform == 23) vars_str[uint32_t(prop)] = rhs.s;
                                else vars_int[uint32_t(prop)] = rhs.i;
                            }
                        } else if (lform == 13 || lform == 23) {
                            if (rform == 20 || rform == 23) { vars_str[uint32_t(prop)] = rhs.s; }
                            else { vars_int[uint32_t(prop)] = rhs.i; }
                        }
                    }
                    continue;
                }
                case 0x21: {  // OPERATE_1
                    int form = take_u32();
                    if (!need(1)) { fail("truncated unary op"); break; }
                    uint8_t opr = current.code[pc++];
                    Val v = pop();
                    if (form == 10) pushi(opr == 2 ? -v.i : (opr == 0x30 ? ~v.i : v.i), form);
                    else pushi(v.i, form);
                    continue;
                }
                case 0x22: {  // OPERATE_2
                    int lf = take_u32(), rf = take_u32();
                    if (!need(1)) { fail("truncated binary op"); break; }
                    uint8_t opr = current.code[pc++];
                    Val r = pop(), l = pop();
                    int64_t v = 0;
                    if (lf == 20 && rf == 20) {
                        if (opr == 0x01) pushs(l.s + r.s); else v = (l.s == r.s);
                    } else {
                        switch (opr) {
                            case 0x01: v = l.i + r.i; break;
                            case 0x02: v = l.i - r.i; break;
                            case 0x03: v = l.i * r.i; break;
                            case 0x04: v = r.i ? l.i / r.i : 0; break;
                            case 0x05: v = r.i ? l.i % r.i : 0; break;
                            case 0x10: v = l.i == r.i; break;
                            case 0x11: v = l.i != r.i; break;
                            case 0x12: v = l.i > r.i; break;
                            case 0x13: v = l.i >= r.i; break;
                            case 0x14: v = l.i < r.i; break;
                            case 0x15: v = l.i <= r.i; break;
                            case 0x20: v = l.i && r.i; break;
                            case 0x21: v = l.i || r.i; break;
                            case 0x31: v = l.i & r.i; break;
                            case 0x32: v = l.i | r.i; break;
                            case 0x33: v = l.i ^ r.i; break;
                            case 0x34: v = int64_t(uint32_t(l.i) << (uint32_t(r.i) & 31)); break;
                            case 0x35: v = int64_t(int32_t(l.i) >> (uint32_t(r.i) & 31)); break;
                            default: v = 0; break;
                        }
                        pushi(v, lf == 10 ? 10 : 0);
                    }
                    continue;
                }
                case 0x30: {  // COMMAND
                    const int32_t al_id = take_u32();
                    auto args = read_arg_list();
                    const int32_t named = take_u32();
                    if (dead || named < 0 || named > 256) { fail("bad named args count"); break; }
                    for (int32_t i = 0; i < named; ++i) (void)take_u32();
                    const int32_t ret_form = take_u32();
                    std::vector<int32_t> elm;
                    if (!marks.empty()) {
                        size_t m = std::min(marks.back(), st.size());
                        marks.pop_back();
                        for (size_t i = m; i < st.size(); ++i) elm.push_back(int32_t(st[i].i));
                        st.resize(m);
                    }
                    // 读标志（Rewrite+ 旧 ABI）：仅特定全局等待命令后紧跟 i32，且与 read_flag 行号表匹配
                    if (!dead && elm.size() == 1 &&
                        (elm[0] == 12 || elm[0] == 18 || elm[0] == 19 || elm[0] == 76 || elm[0] == 77 ||
                         elm[0] == 90 || elm[0] == 91 || elm[0] == 100 || elm[0] == 101 || elm[0] == 102 ||
                         elm[0] == 127) && need(4)) {
                        int32_t rfno = int32_t(siglus::le32(current.code.data() + pc));
                        if (rfno >= 0 && size_t(rfno) < current.flag_lines.size() &&
                            current.flag_lines[size_t(rfno)] == uint32_t(line))
                            pc += 4;
                    }
                    command(elm, args);
                    if (waiting_sel) { sel_return_form = ret_form; (void)al_id; continue; }  // 选择支暂停，选定后压入返回值
                    if (ret_form != 0) {
                        if (ret_form == 20 || ret_form == 23) pushs("");
                        else pushi(0, 10);
                    }
                    (void)al_id;
                    continue;
                }
                case 0x31: {  // TEXT read_flag
                    (void)take_u32();
                    pending_text += pops();
                    dirty = true;
                    continue;
                }
                case 0x32: {  // NAME
                    name = pops();
                    dirty = true;
                    continue;
                }
                case 0x33:  // SEL_BLOCK_START
                case 0x34:  // SEL_BLOCK_END
                    continue;
                default:
                    fail("unsupported Siglus opcode 0x" + std::to_string(op) + " at pc " + std::to_string(pc - 1));
                    break;
            }
            break;
        }
        if (guard <= 0 && !dead && !wait_mode) fail("instruction budget exceeded");
    }
    std::map<uint32_t, int64_t> vars_int;
    std::map<uint32_t, std::string> vars_str;
    bool wait_mode = false;

    void jump_label(int32_t lab) {
        if (lab < 0 || size_t(lab) >= current.labels.size()) { fail("label out of range"); return; }
        uint32_t off = current.labels[size_t(lab)];
        if (off > current.code.size()) { fail("label offset out of range"); return; }
        pc = off;
    }

    // ---------- 画面 ----------
    void draw() {
        if (!dirty) return;
        canvas.reset(W, H);
        canvas.clear(0, 0, 0, 255);
        if (title) {
            if (title_variant == 1) canvas.clear(170, 190, 212, 255);
            else canvas.clear(12, 26, 44, 255);
            // 新 ABI 标题动画：logo 由下向上滑入并缓动，START 按钮呼吸闪烁；Rewrite 旧路径保持静态。
            double tt = title_anim_total > 0 ? std::min(1.0, double(title_frames) / double(title_anim_total)) : 1.0;
            double ease = 1.0 - (1.0 - tt) * (1.0 - tt);
            for (const auto& kv : title_layers) {
                const Layer& l = kv.second;
                int dx = 0, dy = 0;
                uint8_t op = 255;
                if (title_variant == 1) {
                    if (kv.first == 1) dy = int((1.0 - ease) * 36.0);
                    else if (kv.first == 2) {
                        int phase = (title_frames / 9) & 1;
                        op = phase ? 210 : 255;
                        dy = int(std::max(0.0, (1.0 - ease) * 18.0));
                    }
                }
                if (op == 255) canvas.blit_bgra(l.cut->image, l.x + dx, l.y + dy);
                else canvas.blit_bgra(l.cut->image, l.x + dx, l.y + dy, op);
            }
            if (title_variant == 2 || title_variant == 3) {
                // 汉化补丁 Gameexe.chs 的 GAMENAME（中文）显示于标题上方
                if (!game_name.empty()) {
                    int tw = std::min(W - 80, 1100);
                    draw_text(game_name, (W - tw) / 2, 26, tw, 44, 32, 1);
                }
                // 标题多按钮：真实素材（cut0 常态 / cut1 高亮）
                for (size_t i = 0; i < title_buttons.size() && i < title_btn_rect.size(); ++i) {
                    const auto& r = title_btn_rect[i];
                    auto p = image(title_buttons[i].asset, 1, true);
                    if (!p) p = image(title_buttons[i].asset, 0, true);
                    if (!p) continue;
                    int dy = (int(i) == title_focus) ? -2 : 0;
                    canvas.blit_bgra(p->image, r[0], r[1] + dy, 255);
                }
                int tw = std::min(W - 40, 1000);
                draw_text("↑↓ ←→ 选择　·　Enter / 点击 确认　·　F9 切换字体", (W - tw) / 2, H - 40, tw, 34, 20, 1);
                if (title_panel != 0) {
                    // 菜单面板（CONFIG / EXTRA / CONTINUE）：半透明遮罩 + 文本
                    canvas.fill_rect(0, 0, W, H, 0, 0, 0, 186);
                    int pw = std::min(W - 240, 1040), ph = 380, px = (W - pw) / 2, py = (H - ph) / 2;
                    canvas.fill_rect(px - 4, py - 4, pw + 8, ph + 8, 236, 200, 120, 255);
                    canvas.fill_rect(px, py, pw, ph, 18, 28, 48, 246);
                    std::string pt = title_panel == 1 ? "環境設定  CONFIG" : title_panel == 2 ? "エクストラ  EXTRA" : "続きから  CONTINUE";
                    draw_text(pt, px + 40, py + 26, pw - 80, 52, 38, 1);
                    std::vector<std::string> lines;
                    if (title_panel == 1) {
                        lines.push_back("字体 FONT : " + face);
                        lines.push_back("画面 SCREEN : " + std::to_string(W) + " x " + std::to_string(H));
                        lines.push_back(std::string("BGM : ") + (bgm_name.empty() ? "-" : bgm_name));
                        lines.push_back("F9 / action 9 : 切换字体（外置设置以游戏内优先）");
                        lines.push_back("Esc / Enter : 返回标题");
                    } else if (title_panel == 2) {
                        lines.push_back("画廊 / 鉴赏 GALLERY：本引擎尚未实现（如实）");
                        lines.push_back("CG 鉴赏 / 音乐鉴赏 / 场景回想 未接入");
                        lines.push_back("Esc / Enter : 返回标题");
                    } else {
                        lines.push_back("未找到 VGSG1 存档（savedata/vgemu_slot0.sav）");
                        lines.push_back("进行游戏并保存后，可从标题「続きから」继续");
                        lines.push_back("Esc / Enter : 返回标题");
                    }
                    for (size_t i = 0; i < lines.size(); ++i)
                        draw_text(lines[i], px + 48, py + 100 + int(i) * 52, pw - 96, 48, 30, 1);
                }
            } else if (title_variant == 0) {
                draw_text("按 Enter / 点击开始故事　·　action 9 切换字体", 360, 688, 760, 36, 22, 1);
            } else {
                int tw = std::min(W - 40, 800);
                draw_text("按 Enter / 点击开始故事　·　action 9 切换字体", (W - tw) / 2, H - 54, tw, 36, 22, 1);
            }
            dirty = false;
            return;
        }
        int shx = 0, shy = 0;
        if (shake_frames > 0 && shake_amp > 0) {
            // 屏幕抖动：按帧交替偏移（确定性，不依赖随机数）
            int t = frame_counter;
            shx = ((t / 2) % 2 ? 1 : -1) * int(shake_amp * (shake_frames % 3 > 0 ? 1 : 0.6));
            shy = ((t / 3) % 2 ? 1 : -1) * int(shake_amp * 0.5);
        }
        for (const auto& kv : story_layers) {
            const Layer& l = kv.second;
            if (!l.cut || l.cut->image.width <= 0) continue;
            if (l.dw > 0 && l.dh > 0) canvas.blit_bgra_scaled(l.cut->image, l.x + shx, l.y + shy, l.dw, l.dh, l.opacity);
            else canvas.blit_bgra(l.cut->image, l.x + shx, l.y + shy, l.opacity);
        }
        // OMV 过场/特效动画全屏叠加（mov/*.omv → Ogg Theora 帧）
        if (movie && movie_img.width > 0 && !movie_img.bgra.empty())
            canvas.blit_bgra_scaled(movie_img, shx, shy, W, H, 255);
        // 滤镜（$$set_filter_color / $$create_movie_filter 等）：仅作用于正片区域（立绘/背景/CG/影片），不含文字与 UI
        apply_color_filter();
        if (!text.empty() || !name.empty()) {
            if (frame_cut && frame_cut->image.height > 0) {
                canvas.blit_bgra(frame_cut->image, 0, msg_y, 255);
            } else {
                canvas.fill_rect(0, msg_y, msg_w, msg_h, 8, 12, 24, 210);
                canvas.fill_rect(0, msg_y, msg_w, 2, 120, 140, 190, 255);
            }
            if (!name.empty())
                draw_text(name, name_x, name_y, std::min(560, std::max(64, W - name_x - 16)), name_size + 8, name_size, 1);
            std::string display = text;
            if (tw_enabled && !text.empty()) display = utf8_prefix(text, shown_cps);
            if (!display.empty()) {
                int tw = text_cols > 0 ? std::min(W - msg_x - 8, text_cols * msg_size + 4)
                                       : std::min(W - msg_x - 16, W * 820 / 1280);
                draw_text(display, msg_x, text_y, tw, std::max(1, H - text_y - 10), msg_size, 0);
            }
        }
        if (waiting_sel && !choices.empty()) {
            layout_choices();
            int fsz = choice_font_size();
            // 半透明遮罩使选择支突出
            canvas.fill_rect(0, 0, W, H, 0, 0, 0, 96);
            for (size_t i = 0; i < choices.size() && i < sel_rect_xy.size(); ++i) {
                int rx = sel_rect_xy[i].first, ry = sel_rect_xy[i].second;
                bool hot = (int(i) == sel_hover);
                canvas.fill_rect(rx - 4, ry - 4, sel_rect_w + 8, sel_rect_h + 8, 236, 200, 120, 255);
                canvas.fill_rect(rx, ry, sel_rect_w, sel_rect_h, hot ? 54 : 22, hot ? 74 : 34, hot ? 112 : 60, 248);
                int tx = rx + (sel_rect_w - soft_text_width(choices[i], fsz)) / 2;
                int ty = ry + (sel_rect_h - fsz) / 2 - 2;
                draw_text(choices[i], tx, ty, sel_rect_w, sel_rect_h, fsz, 1);
            }
        }
        // 手机聊天浮层（_00_mess / _00effects_smh）：位于正文之上、wipe 之下
        chat_draw();
        if (flash_frames > 0) {
            int a = std::clamp(flash_frames * 18, 0, 220);
            canvas.fill_rect(0, 0, W, H, uint8_t(flash_r), uint8_t(flash_g), uint8_t(flash_b), uint8_t(a));
        }
        if (wipe_frames > 0 && wipe_total > 0) {
            // wipe 过场：从全屏遮罩淡出（黑/白），让瞬时场景切换具有可见过渡。
            int alpha = std::clamp(int(255.0 * double(wipe_frames) / double(wipe_total)), 0, 255);
            int c = wipe_white ? 250 : 0;
            canvas.fill_rect(0, 0, W, H, c, c, c, uint8_t(alpha));
        }
        dirty = false;
    }

    void advance_or_page() {
        confirm = false;
        auto_hold = 0;
        if (page_index + 1 < int(pages.size())) {
            ++page_index;
            text = pages[size_t(page_index)];
            shown_cps = tw_enabled ? 0 : utf8_count(text);
            dirty = true;
            return;
        }
        pages.clear(); page_index = 0; text.clear(); name.clear(); pending_text.clear(); dirty = true;
        shown_cps = 0;
        wait_mode = false;
    }

    // ---------- 标题多按钮 / 菜单面板（在月/SSR） ----------
    void layout_title_buttons() {
        title_btn_rect.clear();
        if (title_buttons.empty()) return;
        if (title_variant == 3) {
            // 银色遥远：每个按钮素材自带尺寸（_mm_01start 129x81 / _mm_03config 133x103 等），居中横排。
            const int gap = 10;
            std::vector<std::pair<int, int>> dims;
            int total = 0, maxh = 0;
            for (const auto& b : title_buttons) {
                auto p = image(b.asset, 0, true);
                int w = p && p->image.width > 0 ? p->image.width : 129;
                int h = p && p->image.height > 0 ? p->image.height : 81;
                dims.push_back({w, h}); total += w; maxh = std::max(maxh, h);
            }
            total += gap * (int(title_buttons.size()) - 1);
            int x = std::max(0, (W - total) / 2);
            int y0 = std::clamp(H - maxh - H / 8, 96, std::max(96, H - maxh - 8));
            for (size_t i = 0; i < dims.size(); ++i) {
                title_btn_rect.push_back({x, y0 + (maxh - dims[i].second), dims[i].first, dims[i].second});
                x += dims[i].first + gap;
            }
            return;
        }
        const int bw = 357, bh = 96, gap = 12;
        int n = int(title_buttons.size());
        int total = n * bw + (n - 1) * gap;
        int x0 = std::max(0, (W - total) / 2);
        int y0 = std::clamp(H - bh - H / 12, 96, std::max(96, H - bh - 8));
        for (int i = 0; i < n; ++i) title_btn_rect.push_back({x0 + i * (bw + gap), y0, bw, bh});
    }
    std::string title_panel_name() const {
        switch (title_panel) { case 1: return "config"; case 2: return "extra"; case 3: return "continue"; default: return "root"; }
    }
    void activate_title_button(int idx) {
        if (idx < 0 || idx >= int(title_buttons.size())) return;
        const std::string id = title_buttons[size_t(idx)].id;
        title_focus = idx;
        note("title: activate button [%s]", id.c_str());
        if (id == "start") { begin_story_from_title(); return; }
        if (id == "quit") { quit_requested = true; note("title: quit requested"); return; }
        if (id == "config") { title_panel = 1; dirty = true; return; }
        if (id == "extra") { title_panel = 2; dirty = true; return; }
        if (id == "continue") {
            // 続きから：尝试读取本引擎自有存档 savedata/vgemu_slot0.sav（不触碰原生存档）
            std::string sp = source.root + "/savedata/vgemu_slot0.sav";
            title_panel = 3; dirty = true;
            if (load_state(sp)) { title_panel = 0; title = false; confirm = false; dirty = true; }
            else note("title: continue - no VGSG1 save at savedata/vgemu_slot0.sav");
            return;
        }
    }
    void title_input(int key) {
        if (title_panel != 0) {
            if (key == 0 || key == 1 || key == 13 || key == 32) { title_panel = 0; dirty = true; }
            return;
        }
        int n = int(title_buttons.size());
        if (n <= 0) { if (key == 0 || key == 13 || key == 32 || key == 1) confirm = true; return; }
        if (key == 2 || key == 4) { title_focus = (title_focus + n - 1) % n; dirty = true; return; }
        if (key == 3 || key == 5) { title_focus = (title_focus + 1) % n; dirty = true; return; }
        if (key == 0 || key == 13 || key == 32) {
            int pick = title_focus;
            for (size_t i = 0; i < title_btn_rect.size(); ++i) {
                const auto& r = title_btn_rect[i];
                if (pointer_x >= r[0] && pointer_x < r[0] + r[2] && pointer_y >= r[1] && pointer_y < r[1] + r[3]) { pick = int(i); break; }
            }
            activate_title_button(pick);
        }
    }
    // ---------- OMV 过场/特效动画（mov/*.omv） ----------
    bool start_movie(const std::string& n, bool loop = false) {
        stop_movie(false);
        if (n.empty() || n.size() > 64) return false;
        for (char c : n)
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
        Bytes raw, ogv;
        std::string info;
        if (!read_resource(source, "mov/" + n + ".omv", raw)) { note("movie missing: mov/%s.omv", n.c_str()); return false; }
        OmvInfo hi;
        if (!omv_prepare(raw, hi, ogv, info)) { note("movie: mov/%s.omv not a valid OMV container (%zu bytes)", n.c_str(), raw.size()); return false; }
        auto dec = std::make_unique<OmvTheoraDecoder>();
        std::string e;
        if (!dec->open(ogv, hi.serial, &e)) { note("movie: Theora open failed: %s (%s)", e.c_str(), info.c_str()); return false; }
        dec->decode_next();
        Image img;
        bool ha = false;
        if (!omv_frame_to_image(*dec, hi, img, &ha)) { note("movie: first frame convert failed (%s)", info.c_str()); return false; }
        movie_img = std::move(img);
        movie_has_alpha = ha;
        movie = std::move(dec);
        movie_info = hi;
        movie_loop = loop;
        movie_paused = false;
        movie_name = n; movie_tick = 0; movie_frames_shown = 1; ++movie_events;
        movie_raw.swap(raw); movie_ogv.swap(ogv);
        note("movie play [%s] (%s alpha=%s coded=%dx%d fmt=%d fps=%.1f loop=%d omv=%zu bytes)", n.c_str(), info.c_str(),
             movie_has_alpha ? "alpha" : "opaque", int(movie->info.frame_width), int(movie->info.frame_height),
             int(movie->info.pixel_fmt), movie->fps, movie_loop ? 1 : 0, movie_raw.size());
        dirty = true;
        return true;
    }
    void stop_movie(bool log_it = true) {
        if (!movie) return;
        if (log_it) note("movie stop [%s] frames=%d", movie_name.c_str(), movie_frames_shown);
        movie.reset(); movie_img = {}; movie_name.clear(); movie_raw.clear(); movie_ogv.clear(); movie_tick = 0;
        movie_loop = false; movie_paused = false; movie_has_alpha = false; movie_info = OmvInfo{};
        dirty = true;
    }
    void step_movie() {
        if (!movie || movie_paused) return;
        if (++movie_tick < 2) return;  // 30fps 视频对应 2 步/帧
        movie_tick = 0;
        for (int guard = 0; guard < 4; ++guard) {
            if (movie->decode_next()) {
                Image img;
                bool ha = false;
                if (omv_frame_to_image(*movie, movie_info, img, &ha)) {
                    movie_img = std::move(img); movie_has_alpha = ha;
                    ++movie_frames_shown; dirty = true;
                }
                return;
            }
            if (!movie_loop) {
                note("movie end [%s] frames=%d", movie_name.c_str(), movie_frames_shown);
                stop_movie(false);
                return;
            }
            movie->rewind();  // create_movie_loop(121)：循环播放直到 end_movie_loop(171)/DISP 0/FREE
        }
    }

    // ---------- 手机聊天浮层（_00_mess / _00effects_smh）与内联位图字形标记 ----------
    // 在月/SSR/银色遥远 的聊天消息正文由位图字形页 `_mj_SE<size>_<NNNN>`（g00/g01 图集，每页 cell×cell 网格）绘制：
    // 字符 Unicode 码点 cp → 页 = cp / cuts_per_page，cut = cp % cuts_per_page，内联标记形态
    // `_mj_SE30_<page>(0,0,<cut>)|`（与 _00_mess 字节码拼接的 `_mj_SE30_` + 编号 + `(0,0,` + ... + `)|` 一致）。
    // 汉化补丁以同名 .g01 覆盖其中 189 页（在月：SE30 25 页 + SE75 164 页），由 read_resource 的 .chs→.g01→.g00 优先级消费。
    static bool chat_font_spec(const std::string& prefix, int& pages, int& cell) {
        static const struct { const char* pre; int pages, cell; } table[] = {
            {"_mj_SE20_", 26, 20}, {"_mj_SE24_", 38, 24}, {"_mj_SE30_", 57, 30}, {"_mj_SE75_", 388, 75}};
        for (const auto& e : table)
            if (prefix == e.pre) { pages = e.pages; cell = e.cell; return true; }
        return false;
    }
    static bool ends_with(const std::string& s, const char* suf) {
        size_t n = std::strlen(suf);
        return s.size() >= n && s.compare(s.size() - n, n, suf) == 0;
    }
    void chat_init_fonts() {
        if (chat_font_ready) return;
        chat_font_ready = true;
        struct Found { std::string main_pref, smh_pref; };
        std::vector<std::string> order;
        auto add_pref = [&](const std::string& pre, bool main_scene) {
            if (pre.empty()) return;
            if (std::find(order.begin(), order.end(), pre) == order.end()) order.push_back(pre);
            if (main_scene && chat_main_prefix.empty()) chat_main_prefix = pre;
            if (!main_scene && chat_smh_prefix.empty()) chat_smh_prefix = pre;
        };
        for (const char* sn : {"_00_mess", "_00effects_smh"}) {
            Scene sc;
            if (!archive.scene(sn, key, sc)) continue;
            const bool is_main = std::string(sn) == "_00_mess";
            for (const auto& s : sc.strings) {
                size_t a = s.find("_mj_SE");
                if (a == std::string::npos) continue;
                size_t b = s.find('_', a + 6);
                if (b == std::string::npos) continue;
                add_pref(s.substr(a, b - a + 1), is_main);
            }
        }
        if (order.empty()) {  // 兜底：最常见的主字体
            order.push_back("_mj_SE30_");
            if (chat_main_prefix.empty()) chat_main_prefix = "_mj_SE30_";
        }
        for (const auto& pre : order) {
            int pages = 0, cell = 0;
            if (!chat_font_spec(pre, pages, cell)) continue;
            ChatFont f;
            f.prefix = pre; f.pages = pages; f.cell = cell; f.cuts_per_page = 0;
            for (int p = 0; p < pages; ++p) {
                char nm[64];
                std::snprintf(nm, sizeof nm, "%s%04d", pre.c_str(), p);
                std::string rel = std::string("g00/") + nm + ".g00";
                Bytes b; std::string chosen;
                if (!read_resource(source, rel, b, &chosen)) continue;
                ChatFontPage info; info.exists = true; info.prefix = pre;
                info.patched = ends_with(chosen, ".g01") || ends_with(chosen, ".chs");
                if (b.size() >= 9) { info.w = siglus::le16(b.data() + 1); info.h = siglus::le16(b.data() + 3); }
                if (b.size() >= 9 && b[0] == 2) info.cuts = siglus::le32(b.data() + 5);
                if (!f.cuts_per_page && info.cuts) f.cuts_per_page = int(info.cuts);
                if (info.patched) ++chat_g01_pages_loaded;
                ++chat_pages_total;
                chat_pages[nm] = info;
            }
            if (f.cuts_per_page > 0) {
                f.ready = true;
                chat_fonts.push_back(f);
            }
        }
        note("chat font: prefixes=%zu pages=%d g01_pages_loaded=%d main=[%s] smh=[%s]", chat_fonts.size(), chat_pages_total,
             chat_g01_pages_loaded, chat_main_prefix.c_str(), chat_smh_prefix.c_str());
    }
    std::shared_ptr<const G00Cut> chat_glyph(const std::string& name, uint32_t cut) {
        std::string k = name + "#" + std::to_string(cut);
        auto it = chat_glyph_cache.find(k);
        if (it != chat_glyph_cache.end()) return it->second;
        auto pd = chat_page_dec.find(name);
        if (pd == chat_page_dec.end()) {
            Bytes b; std::string chosen;
            if (!read_resource(source, "g00/" + name + ".g00", b, &chosen)) return {};
            auto pg = std::make_shared<siglus::G00Page>();
            if (!siglus::g00_open(std::move(b), *pg)) return {};
            chat_page_dec[name] = pg;
            chat_page_dec_order.push_back(name);
            while (chat_page_dec_order.size() > 6) {
                std::string old = chat_page_dec_order.front();
                chat_page_dec_order.erase(chat_page_dec_order.begin());
                if (old != name) chat_page_dec.erase(old);
            }
            pd = chat_page_dec.find(name);
        }
        auto cutp = std::make_shared<G00Cut>();
        if (!siglus::g00_cut(*pd->second, cut, *cutp)) return {};
        if (chat_glyph_cache.size() > 6144) chat_glyph_cache.clear();
        chat_glyph_cache[k] = cutp;
        chat_pages_drawn.insert(name);
        auto pit = chat_pages.find(name);
        if (pit != chat_pages.end() && pit->second.patched) chat_g01_pages_drawn.insert(name);
        return cutp;
    }
    std::string chat_build_markup(const std::string& text, const std::string& pref) {
        const ChatFont* f = nullptr;
        for (const auto& cf : chat_fonts) if (cf.prefix == pref && cf.ready) { f = &cf; break; }
        if (!f && !chat_fonts.empty()) f = &chat_fonts.front();
        if (!f) return text;
        std::string out;
        out.reserve(text.size() * 20);
        for (uint32_t cp : utf8_codepoints(text)) {
            if (cp == '\r') continue;
            if (cp == '\n') { out.push_back('\n'); continue; }
            uint32_t page = cp / uint32_t(f->cuts_per_page), cut = cp % uint32_t(f->cuts_per_page);
            if (cp == 0 || page >= uint32_t(f->pages)) { out.push_back('?'); continue; }
            char buf[80];
            std::snprintf(buf, sizeof buf, "%s%04u(0,0,%u)|", f->prefix.c_str(), unsigned(page), unsigned(cut));
            out += buf;
        }
        return out;
    }
    // 解析并绘制内联标记串：`<name>(<dx>,<dy>,<cut>)|` → 位图字形 cut；换行符换行。返回占用行数。
    int chat_draw_markup(const std::string& markup, int lx, int ly, double s, int px, int py, int cell, int max_cols) {
        int col = 0, line_no = 0;
        size_t i = 0;
        const int line_h = cell + std::max(2, cell / 10);
        while (i < markup.size()) {
            if (markup[i] == '\n') { ++line_no; col = 0; ++i; continue; }
            // 尝试匹配 name(dx,dy,cut)|
            size_t j = i;
            while (j < markup.size() && markup[j] != '(' && markup[j] != '\n' && j - i < 64 && markup[j] != ' ' && markup[j] != '|') ++j;
            bool parsed = false;
            if (j < markup.size() && markup[j] == '(' && j > i) {
                std::string name = markup.substr(i, j - i);
                int dx = 0, dy = 0, cut = -1; size_t k = j + 1; bool ok = true; int vals[3] = {0, 0, 0};
                for (int v = 0; v < 3 && ok; ++v) {
                    bool neg = false; if (k < markup.size() && markup[k] == '-') { neg = true; ++k; }
                    size_t d0 = k; int val = 0;
                    while (k < markup.size() && markup[k] >= '0' && markup[k] <= '9' && k - d0 < 6) val = val * 10 + (markup[k++] - '0');
                    if (k == d0) { ok = false; break; }
                    vals[v] = neg ? -val : val;
                    if (v < 2) { if (k >= markup.size() || markup[k] != ',') { ok = false; break; } ++k; }
                }
                if (ok && k + 1 < markup.size() && markup[k] == ')' && markup[k + 1] == '|') {
                    dx = vals[0]; dy = vals[1]; cut = vals[2]; k += 2;
                    std::string lo = siglus::lower_ascii(name);
                    bool glyph_like = lo.rfind("_mj_se", 0) == 0;
                    if (glyph_like) {
                        ++chat_markers_parsed;
                        auto g = chat_glyph(name, uint32_t(cut < 0 ? 0 : cut));
                        if (g && g->image.width > 0 && g->image.height > 0) {
                            int gx = px + int((lx + col * cell + dx) * s);
                            int gy = py + int((ly + line_no * line_h + dy) * s);
                            int dw = std::max(1, int(cell * s)), dh = std::max(1, int(cell * s));
                            if (g->image.width != cell || g->image.height != cell)
                                dw = std::max(1, int(g->image.width * s)), dh = std::max(1, int(g->image.height * s));
                            canvas.blit_bgra_scaled(g->image, gx, gy, dw, dh, 255);
                            ++chat_glyphs_drawn;
                        }
                        i = k; ++col;
                        if (max_cols > 0 && col >= max_cols) { ++line_no; col = 0; }
                        parsed = true;
                    }
                }
            }
            if (parsed) continue;
            // 普通字符（内联标记之外的残余文本）：按码点跳过
            ++i;
            while (i < markup.size() && (((unsigned char)markup[i]) & 0xC0) == 0x80) ++i;
            ++col;
        }
        return line_no + 1;
    }
    void chat_init() {
        chat_init_fonts();
    }
    void chat_clear() { chat_msgs.clear(); chat_visible = false; chat_closed = true; }
    void chat_add(int mode, const std::string& raw, int time_ms, bool smh = false) {
        chat_init();
        if (chat_closed) { chat_msgs.clear(); chat_closed = false; }
        ChatMsg m; m.mode = mode; m.time_ms = time_ms; m.frame_added = frame_counter;
        std::string t = raw;
        // 解析【说话人】前缀
        if (t.rfind("【", 0) == 0) {
            size_t e = t.find("】");
            if (e != std::string::npos && e > 3) { m.speaker = t.substr(3, e - 3); t = t.substr(e + 3); }
        }
        // 去掉包裹引号「」/『』
        auto strip_pair = [&](const char* open_s, const char* close_s) {
            size_t ol = std::strlen(open_s), cl = std::strlen(close_s);
            if (t.size() >= ol + cl && t.compare(0, ol, open_s) == 0 && t.compare(t.size() - cl, cl, close_s) == 0)
                t = t.substr(ol, t.size() - ol - cl);
        };
        strip_pair("「", "」"); strip_pair("『", "』");
        // 聊天控制码：NLI / ＃ｎ → 换行；去掉标记类控制符 #B00 等
        for (auto rep : {std::make_pair("NLI", "\n"), std::make_pair("＃ｎ", "\n")}) {
            size_t p = 0;
            while ((p = t.find(rep.first, p)) != std::string::npos) { t.replace(p, std::strlen(rep.first), rep.second); p += 1; }
        }
        while (!t.empty() && (t.back() == '\n' || t.back() == ' ')) t.pop_back();
        m.body = t;
        const std::string pref = (smh && !chat_smh_prefix.empty()) ? chat_smh_prefix : chat_main_prefix;
        m.cell = 30; m.smh = smh;
        for (const auto& cf : chat_fonts) if (cf.prefix == pref && cf.ready) { m.cell = cf.cell; break; }
        m.markup = chat_build_markup(t, pref);
        chat_msgs.push_back(m);
        while (chat_msgs.size() > 8) chat_msgs.erase(chat_msgs.begin());
        chat_visible = true; chat_closed = false; chat_close_pending = false;
        ++chat_msgs_added;
        if (smh) ++smh_msgs_added;
        chat_speaker = m.speaker; chat_body = m.body;
    }
    void handle_mess_farcall(const std::vector<Arg>& a) {
        ++chat_farcalls;
        const int mode = (a.size() > 1 && a[1].form != 20) ? int(a[1].i) : -1;
        if (mode == 32) {
            // 32 = 关闭本次聊天浮层：保留到本帧绘制完成后，下一步再隐藏（同一 advance 内 30→32 也能看到气泡）
            ++chat_mode32;
            if (chat_visible) chat_close_pending = true;
            dirty = true;
            return;
        }
        std::string text; int time_ms = 0;
        for (size_t k = 2; k < a.size(); ++k) {
            if (a[k].form == 20 || a[k].form == 23) {
                if (text.empty() && !a[k].s.empty()) text = a[k].s;
            } else if (!text.empty() && time_ms == 0) time_ms = int(a[k].i);
        }
        if (mode == 30 || mode == 40) {
            if (!text.empty()) chat_add(mode, text, time_ms);
            dirty = true;
            return;
        }
        if (user_logged.insert("_00_mess#" + std::to_string(mode)).second)
            note("_00_mess mode=%d args=%zu -> ignored", mode, a.size());
    }
    void handle_smh_farcall(const std::vector<Arg>& a, const std::string& dest) {
        ++chat_farcalls;
        // _00effects_smh(mode?, name/type, ...)：把含「/【 的字符串视为聊天消息，按 75px 位图字形绘制。
        int mode = (a.size() > 1 && a[1].form != 20) ? int(a[1].i) : 30;
        std::string text; int time_ms = 0;
        for (size_t k = 1; k < a.size(); ++k) {
            if ((a[k].form == 20 || a[k].form == 23) && a[k].s.size() > 1 &&
                (a[k].s.find("「") != std::string::npos || a[k].s.find("【") != std::string::npos || a[k].s.find("NLI") != std::string::npos)) {
                text = a[k].s; break;
            }
            if (a[k].form != 20 && a[k].form != 23 && a[k].i > 0 && time_ms == 0) time_ms = int(a[k].i);
        }
        if (mode == 32 || mode == 31) { if (chat_visible) chat_close_pending = true; dirty = true; return; }
        if (!text.empty()) { chat_add(mode, text, time_ms, true); dirty = true; return; }
        if (user_logged.insert("smh#" + std::to_string(mode)).second) note("%s mode=%d args=%zu -> no chat text", dest.c_str(), mode, a.size());
    }
    void chat_draw() {
        if (!chat_visible || chat_msgs.empty()) return;
        // 手机底板：_lm_base（537x1071）贴于画布右侧；资产/字号按 1080p 基准等比缩放。
        const double s = double(H) / 1080.0;
        const int pw = int(537 * s), ph = int(1071 * s);
        const int px = W - pw - int(14 * s), py = (H - ph) / 2;
        auto base = image("_lm_base", 0, true);
        if (base && base->image.width > 0) canvas.blit_bgra_scaled(base->image, px, py, pw, ph, 255);
        else canvas.fill_rect(px, py, pw, ph, 18, 26, 36, 220);
        // 手机状态栏/标题条：绿色 LINE 栏
        canvas.fill_rect(px, py, pw, int(40 * s), 44, 140, 64, 238);
        // 从最新消息向上排布气泡。普通消息（_mj_SE30_/SE20_）用素材气泡 _lm_talk1/_lm_talk2 440x300
        // （cut = 行数-1，0..6）；SMH 大字消息（_mj_SE75_，75px）用按行数动态尺寸的圆角气泡。
        // 正文一律由内联标记 `<name>(0,0,<cut>)|` 解析为图集 cut 并绘制（黑色覆盖度遮罩）。
        int cursor_bottom = 1071 - 56;  // 手机局部坐标，自下而上
        int shown = 0;
        auto draw_speaker = [&](const std::string& sp, int lx, int ly) {
            if (sp.empty()) return;
            SoftTextStyle st; st.size = std::max(10, int(18 * s)); st.r = st.g = st.b = 235; st.shadow = true;
            auto raster = active_glyph_raster();
            if (raster) soft_draw_text(canvas, raster, sp, px + int(lx * s), py + int(ly * s), int(300 * s), st, 1);
        };
        for (size_t idx = chat_msgs.size(); idx-- > 0 && shown < 5;) {
            const ChatMsg& m = chat_msgs[idx];
            const int mcell = std::max(12, m.cell);
            const bool big = mcell >= 48;  // SMH 大字（75px / 银色遥远不使用）
            const int text_w = big ? 330 : 300;
            const int max_cols = std::max(1, text_w / mcell);
            int lines = 1, col = 0;
            for (char c : m.markup) { if (c == '\n') { ++lines; col = 0; } else if (c == '|') { if (++col >= max_cols) { ++lines; col = 0; } } }
            const bool right = (m.speaker == "奏汰" || m.speaker == "奏汰（未来）" || m.speaker == "奏汰（過去）");
            if (!big) {
                if (lines > 6) lines = 6;
                const int bub_y = cursor_bottom - (46 + 30 * (lines - 1) + 12);
                const char* bub_asset = right ? "_lm_talk2" : "_lm_talk1";
                auto bub = image(bub_asset, uint32_t(std::clamp(lines - 1, 0, 6)), true);
                if (!bub) bub = image("_lm_talk1", uint32_t(std::clamp(lines - 1, 0, 6)), true);
                const int bx = right ? (537 - 440 - 2) : 18;
                if (bub && bub->image.width > 0)
                    canvas.blit_bgra_scaled(bub->image, px + int(bx * s), py + int(bub_y * s), int(440 * s), int(300 * s), 255);
                else
                    canvas.fill_rect(px + int((bx + 74) * s), py + int((bub_y + 14) * s), int(360 * s), int((40 + 30 * (lines - 1)) * s), 250, 250, 250, 250);
                const int tx = bx + 92, ty = bub_y + 18;
                if (!m.markup.empty()) chat_draw_markup(m.markup, tx, ty, s, px, py, mcell, max_cols);
                draw_speaker(m.speaker, bx + 84, bub_y + 1);
                cursor_bottom = bub_y - 16;
            } else {
                const int pad = 10;
                const int bw = std::min(440, text_w + 2 * pad);
                const int bh = lines * (mcell + std::max(2, mcell / 10)) + 2 * pad;
                const int bub_y = cursor_bottom - bh - 8;
                const int bub_x = right ? (537 - 12 - bw) : 86;
                const int br = right ? 160 : 250, bg = right ? 228 : 250, bb = right ? 120 : 250;
                canvas.fill_rect(px + int((bub_x - 3) * s), py + int((bub_y - 3) * s), int((bw + 6) * s), int((bh + 6) * s), 60, 110, 60, 160);
                canvas.fill_rect(px + int(bub_x * s), py + int(bub_y * s), int(bw * s), int(bh * s), uint8_t(br), uint8_t(bg), uint8_t(bb), 252);
                if (!m.markup.empty()) chat_draw_markup(m.markup, bub_x + pad, bub_y + pad, s, px, py, mcell, max_cols);
                draw_speaker(m.speaker, bub_x + 6, bub_y - 24);
                cursor_bottom = bub_y - 14;
            }
            ++shown;
            if (cursor_bottom < 60) break;
        }
    }
    void apply_color_filter() {
        if (!filter.active || filter.strength <= 0) return;
        // 滤色叠加：out = src*(255-a)/255 + color*a/255；仅作用于正片区域（立绘/背景/CG/影片），不含文字与 UI。
        const int a = std::clamp(filter.strength, 0, 255);
        if (a == 0) return;
        const int ia = 255 - a;
        const int cr = filter.r * a, cg = filter.g * a, cb = filter.b * a;
        const size_t n = canvas.rgba.size() / 4;
        for (size_t i = 0; i < n; ++i) {
            uint8_t* p = canvas.rgba.data() + i * 4;
            p[0] = uint8_t((int(p[0]) * ia + cr) / 255);
            p[1] = uint8_t((int(p[1]) * ia + cg) / 255);
            p[2] = uint8_t((int(p[2]) * ia + cb) / 255);
        }
    }

    void begin_story_from_title() {
        title = false; confirm = false; wait_mode = false;
        if (new_abi) {
            std::string target;
            if (archive.has("01_stella_01_1")) target = "01_stella_01_1";       // 終のステラ
            else if (archive.has("seen01001")) target = "seen01001";
            else {
                for (size_t i = 0; i < archive.scene_count(); ++i) {
                    const std::string& n = archive.name_at(i);
                    if (n.empty() || n[0] == '_' || n[0] == '$') continue;
                    target = n;
                    break;
                }
            }
            if (!target.empty()) begin_scene(target);
        } else {
            // 标题菜单 “Start” 经 seen01000 进入开场正文；本原型直接进入第一段剧情场景 seen01001。
            begin_scene("seen01001");
        }
        dirty = true;
    }

    // ---------- 运行时存读档（VGEmu 自有格式 VGSG1；写入独立私有存档，不触碰游戏原生存档） ----------
    size_t count_reads = 0;
    bool save_state(const std::string& path_in) {
        if (dead && title) return false;
        std::string path = path_in;
        if (path.empty()) path = source.root + "/savedata/vgemu_slot0.sav";
        size_t sl = path.find_last_of("/\\");
        if (sl != std::string::npos) ensure_dir_utf8(path.substr(0, sl));
        std::string b;
        auto u32 = [&](uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(char((v >> (8 * i)) & 255)); };
        auto i32 = [&](int v) { u32(uint32_t(v)); };
        auto i64 = [&](int64_t v) { u32(uint32_t(uint64_t(v))); u32(uint32_t(uint64_t(v) >> 32)); };
        auto str = [&](const std::string& s) { u32(uint32_t(s.size())); b.append(s); };
        b.append("VGSG1", 5);
        i32(W); i32(H); i32(profile); i32(title_variant);
        i32(title ? 1 : 0); i32(dead ? 1 : 0); i32(wait_mode ? 1 : 0);
        i32(waiting_sel ? 1 : 0); i32(sel_hover); i32(sel_result); i32(sel_return_form); i32(sel_auto_choice);
        str(scene_name); i32(int(pc)); i32(line);
        i32(page_index); i32(int(shown_cps)); i32(auto_hold);
        str(bg_name); str(sprite_name); str(cg_name); str(bgm_name); str(date_title); str(face);
        str(text); str(name); str(pending_text);
        u32(uint32_t(pages.size()));
        for (const auto& p : pages) str(p);
        u32(uint32_t(vars_int.size()));
        for (const auto& kv : vars_int) { u32(kv.first); i64(kv.second); }
        u32(uint32_t(vars_str.size()));
        for (const auto& kv : vars_str) { u32(kv.first); str(kv.second); }
        u32(uint32_t(chain_vars_i.size()));
        for (const auto& kv : chain_vars_i) { i64(int64_t(kv.first)); i64(kv.second); }
        u32(uint32_t(chain_vars_s.size()));
        for (const auto& kv : chain_vars_s) { i64(int64_t(kv.first)); str(kv.second); }
        u32(uint32_t(gosub_stack.size()));
        for (const auto& g : gosub_stack) { u32(uint32_t(g.first)); str(g.second); }
        u32(uint32_t(scene_stack.size()));
        for (const auto& f : scene_stack) { str(f.name); u32(uint32_t(f.pc)); u32(f.line); }
        // VM 求值栈与标记
        u32(uint32_t(st.size()));
        for (const auto& v : st) { i32(v.form); i64(v.i); str(v.s); }
        u32(uint32_t(marks.size()));
        for (auto m : marks) u32(uint32_t(m));
        // STAGE 对象
        for (int s = 0; s < 3; ++s) {
            u32(uint32_t(stages[s].size()));
            for (const auto& kv : stages[s]) {
                const StageObj& o = kv.second;
                i32(kv.first); str(o.name); i32(o.patno); i32(o.created ? 1 : 0); i32(o.visible ? 1 : 0);
                i32(o.x); i32(o.y); i32(o.order); i32(o.layer); i32(o.alpha); i32(o.scale_x); i32(o.scale_y);
                u32(o.cut); str(o.tag);
            }
        }
        // 可见图层（按资源名恢复）
        u32(uint32_t(story_layers.size()));
        for (const auto& kv : story_layers) {
            const Layer& l = kv.second;
            i32(kv.first); str(l.name); u32(l.cut_index); i32(l.x); i32(l.y); i32(l.dw); i32(l.dh); i32(int(l.opacity));
        }
        u32(uint32_t(choices.size()));
        for (const auto& c : choices) str(c);
        if (!write_file_utf8(path, b.data(), b.size())) { note("save_state FAILED: %s", path.c_str()); return false; }
        note("state saved -> %s (%zu bytes scene=%s pc=%zu)", path.c_str(), b.size(), scene_name.c_str(), pc);
        return true;
    }
    bool load_state(const std::string& path_in) {
        std::string path = path_in;
        if (path.empty()) path = source.root + "/savedata/vgemu_slot0.sav";
        Bytes raw;
        if (!read_file_utf8(path, raw)) { note("load_state missing: %s", path.c_str()); return false; }
        std::string b(raw.begin(), raw.end());
        size_t off = 0;
        auto need = [&](size_t n) { return off + n <= b.size(); };
        auto u32r = [&]() -> uint32_t { if (!need(4)) { off = b.size(); return 0; } uint32_t v = uint8_t(b[off]) | (uint32_t(uint8_t(b[off + 1])) << 8) | (uint32_t(uint8_t(b[off + 2])) << 16) | (uint32_t(uint8_t(b[off + 3])) << 24); off += 4; return v; };
        auto i32r = [&]() -> int { return int(u32r()); };
        auto i64r = [&]() -> int64_t { uint64_t lo = u32r(); uint64_t hi = u32r(); return int64_t(lo | (hi << 32)); };
        auto strr = [&]() -> std::string { uint32_t n = u32r(); if (off + n > b.size()) { off = b.size(); return {}; } std::string s = b.substr(off, n); off += n; return s; };
        if (b.size() < 5 || b.compare(0, 5, "VGSG1") != 0) { note("load_state bad magic: %s", path.c_str()); return false; }
        off = 5;
        W = i32r(); H = i32r(); profile = i32r(); title_variant = i32r();
        auto i18 = [](int v) { return v ? 1 : 0; };
        title = i18(i32r()); bool dead_s = i18(i32r()); wait_mode = i18(i32r());
        waiting_sel = i18(i32r()); sel_hover = i32r(); sel_result = i32r(); sel_return_form = i32r(); sel_auto_choice = i32r();
        scene_name = strr(); pc = size_t(uint32_t(i32r())); line = i32r();
        page_index = i32r(); shown_cps = size_t(uint32_t(i32r())); auto_hold = i32r();
        bg_name = strr(); sprite_name = strr(); cg_name = strr(); std::string bgm_saved = strr(); date_title = strr(); face = strr();
        text = strr(); std::string name_s = strr(); pending_text = strr();
        pages.clear();
        uint32_t np = u32r(); for (uint32_t i = 0; i < np && need(4); ++i) pages.push_back(strr());
        vars_int.clear(); uint32_t ni = u32r(); for (uint32_t i = 0; i < ni && need(8); ++i) { uint32_t k = u32r(); vars_int[k] = i64r(); }
        vars_str.clear(); uint32_t ns = u32r(); for (uint32_t i = 0; i < ns && need(4); ++i) { uint32_t k = u32r(); vars_str[k] = strr(); }
        chain_vars_i.clear(); uint32_t nc = u32r(); for (uint32_t i = 0; i < nc && need(16); ++i) { int64_t k = i64r(); chain_vars_i[uint64_t(k)] = i64r(); }
        chain_vars_s.clear(); uint32_t ncs = u32r(); for (uint32_t i = 0; i < ncs && need(12); ++i) { int64_t k = i64r(); chain_vars_s[uint64_t(k)] = strr(); }
        gosub_stack.clear(); uint32_t ng = u32r(); for (uint32_t i = 0; i < ng && need(8); ++i) { size_t p = u32r(); std::string sn = strr(); gosub_stack.emplace_back(p, sn); }
        std::vector<CallFrame> nstack; uint32_t nf = u32r();
        for (uint32_t i = 0; i < nf && need(8); ++i) { std::string sn = strr(); size_t p = u32r(); uint32_t ln = uint32_t(u32r()); Scene sc; if (archive.scene(sn, key, sc)) nstack.push_back({std::move(sc), sn, p, ln}); }
        scene_stack = std::move(nstack);
        st.clear(); uint32_t nst = u32r();
        for (uint32_t i = 0; i < nst && need(16); ++i) { Val v; v.form = i32r(); v.i = i64r(); v.s = strr(); st.push_back(std::move(v)); }
        marks.clear(); uint32_t nm = u32r(); for (uint32_t i = 0; i < nm && need(4); ++i) marks.push_back(size_t(uint32_t(u32r())));
        for (int s = 0; s < 3; ++s) {
            stages[s].clear(); uint32_t no = u32r();
            for (uint32_t i = 0; i < no && need(16); ++i) {
                int idx = i32r(); StageObj o; o.name = strr(); o.patno = i32r(); o.created = i32r() != 0; o.visible = i32r() != 0;
                o.x = i32r(); o.y = i32r(); o.order = i32r(); o.layer = i32r(); o.alpha = i32r(); o.scale_x = i32r(); o.scale_y = i32r();
                o.cut = u32r(); o.tag = strr(); stages[s][idx] = std::move(o);
            }
        }
        story_layers.clear();
        uint32_t nl = u32r();
        for (uint32_t i = 0; i < nl && need(24); ++i) {
            int id = i32r(); std::string lname = strr(); uint32_t cut = u32r(); int x = i32r(), y = i32r(), dw = i32r(), dh = i32r(), op = i32r();
            if (!lname.empty()) {
                auto p = image(lname, cut, true);
                if (p) story_layers[id] = {p, x, y, dw, dh, uint8_t(std::clamp(op, 0, 255)), lname, cut};
            }
        }
        choices.clear(); uint32_t nch = u32r(); for (uint32_t i = 0; i < nch && need(4); ++i) choices.push_back(strr());
        // 恢复当前场景字节码（code/strings/labels 不入档，由归档重建）
        if (!scene_name.empty()) {
            Scene sc;
            if (!archive.scene(scene_name, key, sc)) { note("load_state scene missing: %s", scene_name.c_str()); return false; }
            current = std::move(sc);
        }
        scene_index = -1;
        for (size_t i = 0; i < archive.scene_count(); ++i) if (archive.name_at(i) == scene_name) { scene_index = int(i); break; }
        name = name_s;
        dead = dead_s;
        // 音频：按存档中的 BGM 名重新开始
        bgm = {}; bgm_pos = 0; bgm_name.clear();
        if (!bgm_saved.empty()) start_bgm(bgm_saved);
        // 字体可能已变化：同步缓存
        glyph_raster = nullptr;
        #ifdef _WIN32
        if (!face.empty()) gdi_font(face, 20);
        #endif
        confirm = false; sel_wait_frames = 0; dirty = true; new_warned = 0;
        note("state loaded <- %s (off=%zu/%zu scene=%s pc=%zu text=%s)", path.c_str(), off, b.size(), scene_name.c_str(), pc,
             siglus::lower_ascii(text.substr(0, 24)).c_str());
        return true;
    }

    void cycle_font_impl() {
        std::string old = face;
        face_index = (face_index + 1) % faces.size();
        face = faces[face_index];
        glyph_raster = nullptr;  // face-aware 回调闭包捕获新 face；GDI 路径按新 face 选字体
        dirty = true;
#ifdef _WIN32
        gdi_font(face, 20);
        note("font switch %s -> %s (GDI face=%s)", old.c_str(), face.c_str(), gdi_real_face[face].c_str());
#else
        note("font switch %s -> %s (CoreText face-aware)", old.c_str(), face.c_str());
#endif
    }
};

SiglusEngine::SiglusEngine() : p_(std::make_unique<Impl>()) {}
SiglusEngine::~SiglusEngine() = default;

int SiglusEngine::probe(const GameSource& src) const {
    if (!src.file_size) return 0;
    uint64_t scene = 0, gameexe = 0, head = 0;
    // Scene.chs（汉化改包）或 Scene.pck（原版）>= 1MB；Gameexe.chs / Gameexe.dat >= 1KB。
    bool has_scene = (src.file_size("Scene.chs", scene) && scene >= 1024 * 1024) ||
                     (src.file_size("Scene.pck", scene) && scene >= 1024 * 1024);
    if (!has_scene) return 0;
    bool has_cfg = (src.file_size("Gameexe.chs", gameexe) && gameexe >= 1024) ||
                   (src.file_size("Gameexe.dat", gameexe) && gameexe >= 1024);
    if (!has_cfg) return 0;
    if (!src.file_size("g00/BG001.g00", head) && !src.file_size("g00/bg001.g00", head)) {
        // 不强依赖某一个 G00；有 Scene + Gameexe 即可识别
    }
    return (scene > 10 * 1024 * 1024 ? 96 : 88) + (head ? 2 : 0);
}

bool SiglusEngine::start(const GameSource& src, std::string* err) {
    p_->source = src;
    p_->error.clear();
    p_->dead = false;
    p_->started = false;
    p_->wait_mode = false;
    p_->confirm = false;
    // 外置辅助配置（R7-01 game_config）：每实例实时读取 vgemu_config.json + env（json 显式 > env 兜底 > 自动）；
    // 非法配置按 Aether 范式报告诊断并停止启动；游戏内/补丁自带字体与 UTF-16LE 文本始终优先。
    if (!vgemu::load_vgemu_config(src.root, p_->game_cfg)) {
        p_->error = "vgemu_config: " + p_->game_cfg.error;
        if (err) *err = p_->error;
        return false;
    }
    for (const auto& n : p_->game_cfg.notes) p_->note("[vgemu_config] %s", n.c_str());
    if (p_->game_cfg.present || p_->game_cfg.text.has_encoding || p_->game_cfg.text.has_font_file)
        p_->note("[vgemu_config] active: json=%d encoding=%s(%s) font=%s(%s)", p_->game_cfg.present ? 1 : 0,
                 p_->game_cfg.text.encoding_name.empty() ? "auto" : p_->game_cfg.text.encoding_name.c_str(),
                 p_->game_cfg.text.encoding_source.c_str(),
                 p_->game_cfg.text.has_font_file ? p_->game_cfg.text.font_file.c_str() : "none", p_->game_cfg.text.font_source.c_str());
    if (!p_->load_game()) {
        if (err) *err = p_->error.empty() ? "failed to start Siglus engine" : p_->error;
        return false;
    }
    return true;
}

bool SiglusEngine::step(Frame& frame, AudioChunk& audio) {
    if (!p_->started) return false;
    ++p_->frame_counter;
    if (p_->chat_close_pending) {
        p_->chat_close_pending = false;
        p_->chat_visible = false; p_->chat_closed = true; p_->dirty = true;
    }
    if (p_->shake_frames > 0) { --p_->shake_frames; p_->dirty = true; }
    if (p_->flash_frames > 0) { --p_->flash_frames; p_->dirty = true; }
    if (p_->filter.active && p_->filter.fade_frames > 0) {
        int el = p_->frame_counter - p_->filter.fade_start;
        if (el >= p_->filter.fade_frames) {
            p_->filter.strength = p_->filter.fade_to;
            p_->filter.fade_frames = 0;
            if (p_->filter.strength <= 0) p_->filter.active = false;
        } else {
            p_->filter.strength = p_->filter.fade_from + (p_->filter.fade_to - p_->filter.fade_from) * el / p_->filter.fade_frames;
        }
        p_->dirty = true;
    }
    if (p_->title) {
        if (p_->confirm) p_->begin_story_from_title();
        if (p_->title) {
            ++p_->title_frames;
            if (p_->title_variant != 0) p_->dirty = true;  // 标题动画/按钮呼吸需要逐帧重绘
            p_->step_movie();
            p_->draw();
            p_->canvas.to_frame(frame);
            p_->mix(audio);
            return true;
        }
    }
    if (p_->wipe_frames > 0) { --p_->wipe_frames; p_->dirty = true; }
    if (p_->dead && p_->wait_mode == false && p_->text.empty()) {
        // 场景结束（EOF）：仍可返回最后一帧，不再推进
    }
    // 逐字显示：每帧推进 type_speed 个码点（仅新 ABI 游戏默认开启）
    if (p_->tw_enabled && !p_->text.empty()) {
        size_t total = utf8_count(p_->text);
        if (p_->shown_cps < total) {
            size_t ns = std::min(total, p_->shown_cps + size_t(std::max(1, p_->type_speed)));
            if (ns != p_->shown_cps) { p_->shown_cps = ns; p_->dirty = true; }
        }
    }
    for (int spin = 0; spin < 8; ++spin) {
        if (p_->waiting_sel) {
            ++p_->sel_wait_frames;
            if (p_->auto_click && p_->sel_wait_frames >= p_->sel_auto_delay) p_->resolve_choice(p_->sel_auto_choice);
            if (p_->waiting_sel) break;
            continue;  // 选定后同帧继续执行 VM
        }
        if (p_->wait_mode) {
            bool typing = p_->tw_enabled && !p_->text.empty() && p_->shown_cps < utf8_count(p_->text);
            if (typing) {
                if (p_->confirm) {  // 第一次确认：立即显示整句
                    p_->shown_cps = utf8_count(p_->text);
                    p_->confirm = false;
                    p_->auto_hold = 0;
                    p_->dirty = true;
                }
                break;
            }
            if (p_->tw_enabled) {
                if (p_->auto_click) {
                    if (p_->auto_hold <= 0) p_->auto_hold = p_->auto_delay_frames;
                    --p_->auto_hold;
                    if (p_->auto_hold > 0) break;
                    p_->advance_or_page();
                    if (p_->wait_mode) break;
                    continue;
                }
                if (p_->confirm) {
                    p_->advance_or_page();
                    if (p_->wait_mode) break;
                    continue;
                }
                break;
            }
            if (p_->confirm || p_->auto_click) {
                p_->advance_or_page();
                if (p_->wait_mode) break;  // 停留在下一页
                continue;
            }
            break;
        }
        if (p_->dead) break;
        p_->advance();
        if (p_->wait_mode || p_->dead) break;
    }
    if (!p_->error.empty() && p_->dead && p_->text.empty()) {
        // 记录新 ABI 未覆盖问题（不重复刷屏）
        if (p_->new_warned == 0) { p_->new_warned = 1; p_->note("stopped: %s (scene=%s pc=%zu)", p_->error.c_str(), p_->scene_name.c_str(), p_->pc); }
    }
    p_->step_movie();  // OMV 过场/特效动画推进（30fps：每 2 步一帧）
    p_->draw();
    p_->canvas.to_frame(frame);
    p_->mix(audio);
    return true;
}

void SiglusEngine::input(int key, bool down) {
    if (!down) return;
    if (key == 9) { p_->cycle_font_impl(); return; }
    // 在月/SSR 标题：真实多按钮导航（↑↓←→ 移动焦点，Enter/点击 激活，Esc 关闭面板）
    if (p_->title && (p_->title_variant == 2 || p_->title_variant == 3) && !p_->title_buttons.empty()) { p_->title_input(key); return; }
    if (key == 8) { p_->auto_click = true; return; }
    if (p_->waiting_sel) {
        // 选择支：确认键选当前高亮项；若指针落在某选项矩形内则按点击位置选择。
        if (key == 0 || key == 13 || key == 32) {
            p_->layout_choices();
            int pick = p_->sel_hover;
            for (size_t i = 0; i < p_->sel_rect_xy.size(); ++i) {
                int rx = p_->sel_rect_xy[i].first, ry = p_->sel_rect_xy[i].second;
                if (p_->pointer_x >= rx && p_->pointer_x < rx + p_->sel_rect_w &&
                    p_->pointer_y >= ry && p_->pointer_y < ry + p_->sel_rect_h) { pick = int(i); break; }
            }
            p_->resolve_choice(pick);
        }
        return;
    }
    if (key == 0 || key == 13 || key == 32 || key == 1) { p_->confirm = true; return; }
}

void SiglusEngine::set_pointer(int x, int y) {
    p_->pointer_x = x;
    p_->pointer_y = y;
    if (p_->title && (p_->title_variant == 2 || p_->title_variant == 3) && p_->title_panel == 0) {
        for (size_t i = 0; i < p_->title_btn_rect.size(); ++i) {
            const auto& r = p_->title_btn_rect[i];
            if (x >= r[0] && x < r[0] + r[2] && y >= r[1] && y < r[1] + r[3] && p_->title_focus != int(i)) {
                p_->title_focus = int(i); p_->dirty = true;
            }
        }
    }
}

std::string SiglusEngine::last_error() const { return p_->error; }
void SiglusEngine::set_font_raster(SiglusFontRaster r) {
    p_->face_raster = std::move(r);
    p_->glyph_raster = nullptr;
    p_->dirty = true;
}
void SiglusEngine::set_glyph_raster(SoftGlyphRaster r) {
    p_->fallback_raster = std::move(r);
    p_->glyph_raster = p_->fallback_raster;
    p_->dirty = true;
}
void SiglusEngine::set_font_face(const std::string& f) {
    if (f.empty() || p_->face == f) return;
    std::string old = p_->face;
    p_->face = f;
    p_->glyph_raster = nullptr;
    p_->dirty = true;
    p_->note("font switch %s -> %s (set_font_face)", old.c_str(), f.c_str());
}
void SiglusEngine::cycle_font() { p_->cycle_font_impl(); }
void SiglusEngine::set_auto_click(bool enabled) {
    p_->auto_click = enabled;
    if (!enabled) p_->confirm = false;
}
bool SiglusEngine::exited() const { return p_->dead || p_->quit_requested; }
std::vector<std::string> SiglusEngine::title_button_ids() const {
    std::vector<std::string> r;
    if (p_->title_variant == 2 || p_->title_variant == 3)
        for (const auto& b : p_->title_buttons) r.push_back(b.id);
    return r;
}
bool SiglusEngine::title_button_center(const std::string& id, int& x, int& y) const {
    for (size_t i = 0; i < p_->title_buttons.size() && i < p_->title_btn_rect.size(); ++i) {
        if (p_->title_buttons[i].id != id) continue;
        const auto& r = p_->title_btn_rect[i];
        x = r[0] + r[2] / 2; y = r[1] + r[3] / 2;
        return true;
    }
    return false;
}
std::string SiglusEngine::title_panel() const { return p_->title_panel_name(); }
bool SiglusEngine::play_movie(const std::string& name) { return p_->start_movie(name); }
int SiglusEngine::movie_event_count() const { return p_->movie_events; }
std::string SiglusEngine::current_movie() const { return p_->movie_name; }
int SiglusEngine::movie_frames_shown() const { return p_->movie_frames_shown; }
uint64_t SiglusEngine::mix_clipped_samples() const { return p_->mix_clipped; }
bool SiglusEngine::start_scene_direct(const std::string& name) {
    if (!p_->started) return false;
    p_->title = false; p_->confirm = false; p_->wait_mode = false;
    std::string nm = name;
    if (nm.size() > 1 && nm[0] == 35) { size_t ix = size_t(std::atoi(nm.c_str() + 1)); nm = p_->archive.name_at(ix); }
    if (!p_->begin_scene(nm)) return false;
    p_->dirty = true;
    return true;
}
bool SiglusEngine::play_sfx_by_name(const std::string& name) { return p_->play_se_file(name, false); }
int SiglusEngine::chat_message_count() const { return int(p_->chat_msgs.size()); }
int SiglusEngine::chat_message_events() const { return p_->chat_msgs_added; }
int SiglusEngine::chat_farcall_count() const { return p_->chat_farcalls; }
int SiglusEngine::chat_font_pages() const { return p_->chat_pages_total; }
int SiglusEngine::chat_font_g01_pages_loaded() const { return p_->chat_g01_pages_loaded; }
int SiglusEngine::chat_font_pages_drawn() const { return int(p_->chat_pages_drawn.size()); }
int SiglusEngine::chat_font_g01_pages_drawn() const { return int(p_->chat_g01_pages_drawn.size()); }
uint64_t SiglusEngine::chat_glyphs_drawn() const { return p_->chat_glyphs_drawn; }
uint64_t SiglusEngine::chat_markers_parsed() const { return p_->chat_markers_parsed; }
bool SiglusEngine::chat_visible() const { return p_->chat_visible; }
std::string SiglusEngine::chat_last_text() const {
    if (p_->chat_speaker.empty()) return p_->chat_body;
    return "【" + p_->chat_speaker + "】" + p_->chat_body;
}
bool SiglusEngine::filter_active() const { return p_->filter.active; }
int SiglusEngine::filter_strength() const { return p_->filter.strength; }
int SiglusEngine::filter_event_count() const { return p_->filter_events; }
std::string SiglusEngine::config_diagnostics() const {
    const auto& c = p_->game_cfg;
    char buf[512];
    std::snprintf(buf, sizeof buf,
                  "present=%d encoding=%s source=%s has_encoding=%d font=%s source=%s has_font_file=%d applied_encoding=%d applied_font=%d ignored_font_game=%d",
                  c.present ? 1 : 0, c.text.encoding_name.empty() ? "auto" : c.text.encoding_name.c_str(),
                  c.text.encoding_source.c_str(), c.text.has_encoding ? 1 : 0,
                  c.text.font_file.empty() ? "none" : c.text.font_file.c_str(), c.text.font_source.c_str(),
                  c.text.has_font_file ? 1 : 0, p_->cfg_encoding_applied, p_->cfg_font_applied, p_->cfg_font_ignored_game);
    std::string s = buf;
    for (const auto& n : c.notes) { s += " | "; s += n; }
    return s;
}
int SiglusEngine::koe_event_count() const { return p_->koe_events; }
int SiglusEngine::se_event_count() const { return p_->se_events; }
int SiglusEngine::pcm_event_count() const { return p_->pcm_events; }
int SiglusEngine::nwa_decode_count() const { return p_->nwa_decodes; }
uint64_t SiglusEngine::koe_decoded_frames() const { return p_->koe_decoded_frames; }
uint64_t SiglusEngine::mix_voice_samples() const { return p_->mix_voice_samples; }
int32_t SiglusEngine::mix_voice_peak() const { return p_->mix_voice_peak; }
uint64_t SiglusEngine::mix_sfx_samples() const { return p_->mix_sfx_samples; }
int32_t SiglusEngine::mix_sfx_peak() const { return p_->mix_sfx_peak; }
std::string SiglusEngine::current_voice() const { return p_->koe_name; }
std::vector<std::string> SiglusEngine::g00_patch_selftest() {
    std::vector<std::string> r;
    if (!p_->evb) return r;
    for (const auto& e : p_->evb->entries) {
        const std::string& path = e.path;
        if (path.rfind("g00/", 0) != 0 || path.size() < 8) continue;
        std::string lo = siglus::lower_ascii(path);
        std::string ext = lo.substr(lo.size() - 4);
        if (ext != ".g01" && ext != ".chs" && ext != ".g00") continue;
        std::string stem = path.substr(4, path.size() - 8);  // 去掉 "g00/" 与扩展名
        Bytes b;
        G00Cut cut;
        // 走引擎真实查找路径：请求 g00/<stem>.g00 → read_resource 依次尝试 .chs / .g01 / .g00（EVB 优先）
        bool ok = read_resource(p_->source, "g00/" + stem + ".g00", b) && siglus::g00(std::move(b), 0, cut);
        r.push_back(std::string(ok ? "OK\t" : "FAIL\t") + path + "\t" +
                    (ok ? std::to_string(cut.image.width) + "x" + std::to_string(cut.image.height) : std::string("-")));
    }
    return r;
}
bool SiglusEngine::showing_title() const { return p_->title; }
std::string SiglusEngine::current_scene_name() const { return p_->scene_name; }
std::string SiglusEngine::current_text() const {
    if (p_->tw_enabled && !p_->text.empty()) return utf8_prefix(p_->text, p_->shown_cps);
    return p_->text;
}
std::string SiglusEngine::current_full_text() const { return p_->text; }
std::string SiglusEngine::current_speaker() const { return p_->name; }
std::string SiglusEngine::current_font_face() const { return p_->face; }
std::string SiglusEngine::current_bgm() const { return p_->bgm_name; }
std::string SiglusEngine::current_background() const { return p_->bg_name; }
std::string SiglusEngine::current_sprite() const { return p_->sprite_name; }
std::string SiglusEngine::current_cg() const { return p_->cg_name; }
int SiglusEngine::canvas_width() const { return p_->W; }
int SiglusEngine::canvas_height() const { return p_->H; }
bool SiglusEngine::text_waiting() const { return p_->wait_mode; }
bool SiglusEngine::text_typing() const {
    return p_->tw_enabled && !p_->text.empty() && p_->shown_cps < utf8_count(p_->text);
}
bool SiglusEngine::in_choices() const { return p_->waiting_sel; }
int SiglusEngine::choice_count() const { return int(p_->choices.size()); }
std::vector<std::string> SiglusEngine::choices() const { return p_->choices; }
void SiglusEngine::set_typewriter(bool enabled) { p_->tw_enabled = enabled; p_->dirty = true; }
bool SiglusEngine::typewriter_enabled() const { return p_->tw_enabled; }
bool SiglusEngine::save_state(const std::string& path) { return p_->save_state(path); }
bool SiglusEngine::load_state(const std::string& path) { return p_->load_state(path); }
void SiglusEngine::set_auto_choice(int index) { p_->sel_auto_choice = std::max(0, index); }
int SiglusEngine::transition_count() const { return p_->transition_events; }
int SiglusEngine::choice_event_count() const { return p_->sel_events; }
int SiglusEngine::scene_hop_count() const { return p_->scene_hops + p_->scene_calls; }
void SiglusEngine::redraw(Frame& frame) {
    if (!p_->started) return;
    p_->dirty = true;
    p_->draw();
    p_->canvas.to_frame(frame);
}
std::vector<std::string> SiglusEngine::patch_overlay_files() const {
    std::vector<std::string> r = chs_hit_list();
    for (const auto& s : evb_hit_list()) r.push_back(s);
    return r;
}
std::vector<std::string> SiglusEngine::patch_font_files() const { return p_->loaded_priv_fonts; }
std::string SiglusEngine::patch_evb_container() const { return p_->evb ? p_->evb->exe_path : std::string(); }
std::vector<std::string> SiglusEngine::patch_evb_manifest() const {
    std::vector<std::string> r;
    if (!p_->evb) return r;
    for (const auto& e : p_->evb->entries)
        r.push_back(std::string(e.read_hit ? "READ" : "UNUSED") + "\t" + e.path + "\t" + std::to_string(e.original) + "\t" + std::to_string(e.offset));
    return r;
}
REGISTER_ENGINE(SiglusEngine, "siglus", "SiglusEngine")

}  // namespace vgemu
