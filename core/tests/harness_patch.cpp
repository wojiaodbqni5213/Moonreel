// Overlay VFS / EVB / ChihanaPack / per-game config inspection + coverage CLI and deterministic self-test.
// Usage:
//   harness_patch --self-test
//   harness_patch [--dir NAME PRIORITY PATH] [--xp3 NAME PRIORITY FILE] [--pfs NAME PRIORITY FILE]
//                 [--evb NAME PRIORITY FILE] [--chs NAME PRIORITY [--chs-view VIEW] FILE]
//                 [--read VIRTUAL_PATH]... [--read-all-winners] [--report OUT.json] [--text-report OUT.txt]
//   harness_patch --evb-list FILE [--encoding-audit]
//   harness_patch --evb FILE                      (probe: EVB_MARKER=present/not-found; EVB_STATUS=parsed/.../not-evb)
//   harness_patch --probe FILE                    (classify .chs/exe: evb / chihanapack-synthetic / bgi-arc20 / ...)
//   harness_patch --config GAME_ROOT              (diagnose vgemu_config.json)
//   harness_patch --decode-file FILE [--config GAME_ROOT]   (strict text decode using per-game config / auto)
//   harness_patch --wiring-audit [--src-dir CORE_DIR]       (R7-01 static self-check: which engines consume game_config)
// Env: VGEMU_SELFTEST_ROOT overrides the self-test scratch dir (default G:/VGEmuTmp/build_patch_7/selftest).
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <map>
#include <set>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "vgemu/chihanapack.h"
#include "vgemu/evb.h"
#include "vgemu/fsutil.h"
#include "vgemu/game_config.h"
#include "vgemu/overlay.h"
#include "vgemu/pfs.h"
#include "vgemu/xp3.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace {

std::string arg_utf8(const wchar_t* w) {
#ifdef _WIN32
    if (!w) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), n, nullptr, nullptr);
    out.pop_back();
    return out;
#else
    (void)w;
    return {};
#endif
}

bool parse_int(const std::string& s, int& out) {
    char* end = nullptr;
    long v = std::strtol(s.c_str(), &end, 10);
    if (!end || *end || v < -2147483647L || v > 2147483647L) return false;
    out = (int)v;
    return true;
}

void put_le32(std::vector<uint8_t>& b, size_t off, uint32_t v) {
    for (int i = 0; i < 4; ++i) b[off + (size_t)i] = (uint8_t)((v >> (8 * i)) & 0xFF);
}

bool register_xp3(vgemu::OverlaySource& overlay, const std::string& name, int priority,
                  const std::string& path, std::string& err, const std::string& prefix = std::string()) {
    auto archive = std::make_shared<vgemu::Xp3Archive>();
    if (!archive->open(path, &err)) return false;
    std::vector<vgemu::OverlayEntry> entries;
    entries.reserve(archive->entries().size());
    for (size_t i = 0; i < archive->entries().size(); ++i) {
        const auto& source = archive->entries()[i];
        vgemu::OverlayEntry entry;
        entry.path = prefix.empty() ? source.name : prefix + source.name;
        entry.size = source.size;
        bool bad_name = source.name.empty() || source.name.size() > 2048;
        for (unsigned char c : source.name) if (c < 0x20 || c == 0x7F) bad_name = true;
        if (bad_name) {
            entry.path = "__audit_unaddressable__/record_" + std::to_string(i);
            entry.unavailable_reason = "XP3 index record has an implausible or control-character name";
        } else {
            entry.read = [archive, i](std::vector<uint8_t>& out) { return archive->read(i, out); };
        }
        entries.push_back(std::move(entry));
    }
    return overlay.add_entries(name, priority, std::move(entries), &err);
}

bool register_pfs(vgemu::OverlaySource& overlay, const std::string& name, int priority,
                  const std::string& path, std::string& err) {
    auto archive = std::make_shared<vgemu::PfsArchive>();
    if (!archive->open(path, &err)) return false;
    std::vector<vgemu::OverlayEntry> entries;
    entries.reserve(archive->entries().size());
    for (const auto& source : archive->entries()) {
        vgemu::OverlayEntry entry;
        entry.path = source.name;
        entry.size = source.size;
        std::string member = source.name;
        entry.read = [archive, member](std::vector<uint8_t>& out) { return archive->read(member, out); };
        entries.push_back(std::move(entry));
    }
    return overlay.add_entries(name, priority, std::move(entries), &err);
}

bool register_evb(vgemu::OverlaySource& overlay, const std::string& name, int priority,
                  const std::string& path, std::string& err) {
    auto archive = vgemu::evb_open_shared(path, &err);
    if (!archive) return false;
    std::string info_note;
    if (archive->size() == 0) {
        info_note = " (EVB tree has no file entries: " + archive->info().tree_note + ")";
    }
    if (!vgemu::evb_mount(archive, overlay, name, priority, &err)) return false;
    if (!info_note.empty()) std::cerr << "NOTE: EVB layer " << name << info_note << "\n";
    return true;
}

bool register_chs(vgemu::OverlaySource& overlay, const std::string& name, int priority,
                  const std::string& view, const std::string& path, std::string& err) {
    auto archive = vgemu::chihanapack_open_shared(path, &err);
    if (!archive) return false;
    return vgemu::chihanapack_mount(archive, overlay, name, priority, view, &err);
}

bool detect_evb(const std::string& path, bool& found) {
    found = false;
    uint64_t magic_off = 0;
    if (vgemu::evb_find_magic(path, magic_off, nullptr)) { found = true; return true; }
    // 也尝试从外层 XP3 的 .chs 条目中扫描 EVB 魔数（兼容旧行为）
    vgemu::Xp3Archive xp3;
    std::string err;
    if (!xp3.open(path, &err)) return true;
    for (size_t i = 0; i < xp3.entries().size(); ++i) {
        const auto& entry = xp3.entries()[i];
        std::string low = entry.name;
        std::transform(low.begin(), low.end(), low.begin(), [](unsigned char c) { return (char)std::tolower(c); });
        if (low.size() < 4 || low.substr(low.size() - 4) != ".chs") continue;
        std::vector<uint8_t> bytes;
        if (!xp3.read(i, bytes, &err)) continue;
        for (size_t j = 0; j + 4 <= bytes.size(); ++j) {
            if (bytes[j] == 'E' && bytes[j + 1] == 'V' && bytes[j + 2] == 'B' && bytes[j + 3] == 0) { found = true; return true; }
        }
    }
    return true;
}

// ---------- 合成 EVB 外部包（自测用）：1 个 %DEFAULT FOLDER% 目录含 1 个未压缩文件 + 1 个 aPLib 分块压缩文件 ----------
std::vector<uint8_t> build_synthetic_evb(const std::string& raw_name, const std::string& raw_data,
                                         const std::string& comp_name, const std::string& comp_orig,
                                         const std::vector<uint8_t>& comp_aplib_chunk) {
    auto append_header = [](std::vector<uint8_t>& t, uint32_t objects) {
        size_t base = t.size();
        t.resize(base + 16, 0);
        put_le32(t, base, 0);            // size
        put_le32(t, base + 12, objects);  // objects_count
    };
    auto append_name_type = [](std::vector<uint8_t>& t, const std::string& name, uint8_t type) {
        for (unsigned char c : name) { t.push_back(c); t.push_back(0); }  // ASCII 名称以 UTF-16LE 存储
        t.push_back(0); t.push_back(0);
        t.push_back(type);
    };
    auto append_file_record = [](std::vector<uint8_t>& t, uint32_t orig, uint32_t stored) {
        size_t base = t.size();
        t.resize(base + 53, 0);
        put_le32(t, base + 2, orig);
        put_le32(t, base + 49, stored);
    };
    // 压缩文件存储：[u32 block_size][u32 pad][chunk_len, orig_len, 0][chunk bytes]
    std::vector<uint8_t> comp_payload(20, 0);
    put_le32(comp_payload, 0, 20);                      // block_size
    put_le32(comp_payload, 8, (uint32_t)comp_aplib_chunk.size());
    put_le32(comp_payload, 12, (uint32_t)comp_orig.size());
    put_le32(comp_payload, 16, 0);
    comp_payload.insert(comp_payload.end(), comp_aplib_chunk.begin(), comp_aplib_chunk.end());

    std::vector<uint8_t> tree;
    append_header(tree, 2);                          // %DEFAULT FOLDER% 有两个子节点
    append_name_type(tree, "%DEFAULT FOLDER%", 3);
    tree.resize(tree.size() + 25, 0);                // folder 元数据跳过 25 字节
    append_header(tree, 0);                          // 文件 1：未压缩
    append_name_type(tree, raw_name, 2);
    append_file_record(tree, (uint32_t)raw_data.size(), (uint32_t)raw_data.size());
    append_header(tree, 0);                          // 文件 2：aPLib 分块压缩
    append_name_type(tree, comp_name, 2);
    append_file_record(tree, (uint32_t)comp_orig.size(), (uint32_t)comp_payload.size());

    uint64_t data_start = 79 + tree.size();
    uint32_t main_size = (uint32_t)(data_start - 68);
    std::vector<uint8_t> out((size_t)data_start, 0);
    out[0] = 'E'; out[1] = 'V'; out[2] = 'B'; out[3] = 0;
    put_le32(out, 4, 0x40);
    put_le32(out, 64, main_size);
    put_le32(out, 64 + 12, 1);                       // main objects_count = 1
    for (size_t i = 0; i < tree.size(); ++i) out[79 + i] = tree[i];  // tree[0] == 0 覆盖 main 末字节
    out.insert(out.end(), raw_data.begin(), raw_data.end());
    out.insert(out.end(), comp_payload.begin(), comp_payload.end());
    return out;
}

int set_process_env(const char* name, const char* value) {
#ifdef _WIN32
    return _putenv_s(name, value ? value : "");
#else
    if (!value || !*value) return unsetenv(name);
    return setenv(name, value, 1);
#endif
}

std::vector<std::string> split_names(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == ',') { if (!cur.empty()) out.push_back(cur); cur.clear(); }
        else cur.push_back(c);
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

std::string join_names(const std::vector<std::string>& v) {
    std::string out;
    for (size_t i = 0; i < v.size(); ++i) { if (i) out.push_back(','); out += v[i]; }
    return out;
}

// ---------- R7-01: 引擎接线自检（只读静态扫描引擎/桥接源码，不修改引擎；供 --wiring-audit 与 --self-test 45）----------
std::string strip_line_comment(const std::string& line) {
    // 仅去掉 // 之后的内容；对调用计数保守（注释里的 API 名不计入已接）
    size_t p = line.find("//");
    return p == std::string::npos ? line : line.substr(0, p);
}

struct WiringScan {
    std::string id;
    std::string files_seen;
    bool exists = false;
    size_t lines = 0;
    int cfg_calls = 0;     // 代码区 load_vgemu_config / game_config_* API 调用数（注释、#include 不计）
    int env_refs = 0;      // 代码区 VGEMU_TEXT_ENCODING / VGEMU_FONT_FILE 直接引用
    int start_line = 0;    // 首个 start()/startGame 行号（文件内）
    bool consumed = false; // cfg_calls > 0
};

WiringScan scan_wiring_files(const std::string& id, const std::vector<std::string>& paths) {
    static const char* kApis[] = {"load_vgemu_config", "apply_game_config_env", "game_config_env_from_process",
                                  "game_config_preferred_encoding", "game_config_decode_text", "game_config_resolve_font"};
    WiringScan r;
    r.id = id;
    for (const auto& path : paths) {
        std::vector<uint8_t> bytes;
        if (!vgemu::read_file_utf8(path, bytes)) continue;
        r.exists = true;
        if (!r.files_seen.empty()) r.files_seen += ",";
        r.files_seen += path;
        std::string text((const char*)bytes.data(), bytes.size());
        std::istringstream in(text);
        std::string line;
        size_t lineno = 0;
        while (std::getline(in, line)) {
            ++lineno;
            ++r.lines;
            std::string code = strip_line_comment(line);
            if (code.find("VGEMU_TEXT_ENCODING") != std::string::npos || code.find("VGEMU_FONT_FILE") != std::string::npos) ++r.env_refs;
            size_t nb = code.find_first_not_of(" \t");
            const bool is_include = nb != std::string::npos && code[nb] == '#';
            if (!is_include) {
                for (const char* api : kApis) {
                    size_t pos = 0;
                    while ((pos = code.find(api, pos)) != std::string::npos) { ++r.cfg_calls; pos += std::strlen(api); }
                }
            }
            if (r.start_line == 0 &&
                (code.find("::start(") != std::string::npos || code.find("start_impl(") != std::string::npos ||
                 code.find("eng->start(") != std::string::npos || code.find("_holder->start(") != std::string::npos)) {
                r.start_line = (int)lineno;
            }
        }
    }
    r.consumed = r.cfg_calls > 0;
    return r;
}

std::string locate_core_dir() {
    auto norm = [](std::string s) {
        for (char& c : s) if (c == '\\') c = '/';
        return s;
    };
    std::vector<std::string> cands;
    if (const char* d = std::getenv("VGEMU_CORE_DIR")) { if (*d) cands.push_back(norm(d)); }
    {
        std::error_code ec;
        std::filesystem::path self = std::filesystem::absolute(std::filesystem::u8path(__FILE__), ec);
        if (!ec) {
            std::filesystem::path here = self.parent_path();
            cands.push_back(norm((here / "..").lexically_normal().u8string()));
            cands.push_back(norm((here / "../..").lexically_normal().u8string()));
        }
    }
    cands.push_back(".");
    cands.push_back("..");
    cands.push_back("G:/VGEmu/core");
    for (const auto& c : cands) {
        if (vgemu::path_exists_utf8(c + "/src/advhd_engine.cpp")) {
            std::string r = norm(c);
            while (r.size() > 1 && r.back() == '/') r.pop_back();
            return r;
        }
    }
    return std::string();
}

std::vector<WiringScan> scan_all_wiring(const std::string& core_dir) {
    struct Def { const char* id; std::vector<const char*> files; };
    const std::vector<Def> defs = {
        {"advhd", {"src/advhd_engine.cpp"}},
        {"pac", {"src/pac_engine.cpp"}},
        {"bgi", {"src/bgi_engine.cpp"}},
        {"krkrz", {"src/krkrz_engine.cpp"}},
        {"sys4", {"src/sys4_engine.cpp"}},
        {"sys35", {"src/sys35_engine.cpp"}},
        {"siglus", {"src/siglus_engine.cpp", "src/siglus_format.cpp"}},
        {"cs2", {"src/cs2_engine.cpp", "src/cs2_format.cpp"}},
        {"generic", {"src/generic_engine.cpp"}},
        {"artemis", {"src/artemis_engine.cpp"}},
        {"tyrano", {"src/tyrano_engine.cpp"}},
        {"ons", {"src/ons_engine.cpp"}},
        {"krkr", {"src/krkr_engine.cpp", "src/tjs2.cpp"}},
        {"cmvs", {"src/cmvs_engine.cpp", "src/ps2a_vm.cpp"}},
        {"vgplayer", {"tools/player_win32.cpp"}},
        {"ios_corebridge", {"../ios/Moonreel/CoreBridge.mm"}},  // R11-21: R10 起 iOS 源码在 ios/Moonreel/（原 ios/VGEmu/ 已不存在）
    };
    std::vector<WiringScan> out;
    for (const auto& d : defs) {
        std::vector<std::string> paths;
        for (const char* f : d.files) paths.push_back(core_dir + "/" + f);
        out.push_back(scan_wiring_files(d.id, paths));
    }
    return out;
}

void print_wiring_report(const std::vector<WiringScan>& scans, std::ostream& os) {
    size_t consumed = 0;
    for (const auto& s : scans) {
        if (s.consumed) ++consumed;
        os << "WIRING component=" << s.id << " state=" << (s.consumed ? "consumed" : "unwired")
           << " cfg_calls=" << s.cfg_calls << " env_refs=" << s.env_refs
           << " start_line=" << s.start_line << " exists=" << (s.exists ? 1 : 0)
           << " lines=" << s.lines << " files=" << s.files_seen << "\n";
    }
    os << "WIRING_TOTAL components=" << scans.size() << " consumed=" << consumed << " unwired=" << (scans.size() - consumed) << "\n";
}

int self_test() {
    using namespace vgemu;
    // 自测须与外部环境隔离：先清空外置辅助 env（R6-01），再用显式注入/临时 setenv 验证
    set_process_env("VGEMU_TEXT_ENCODING", "");
    set_process_env("VGEMU_FONT_FILE", "");
    const char* selftest_root_env = std::getenv("VGEMU_SELFTEST_ROOT");
    const std::string root = (selftest_root_env && *selftest_root_env) ? std::string(selftest_root_env)
                                                                       : std::string("G:/VGEmuTmp/build_patch_7/selftest");
    const std::string base = root + "/base";
    const std::string patch = root + "/patch";
    const std::string private_root = root + "/private";
    std::error_code ec;
    std::filesystem::remove_all(std::filesystem::u8path(root), ec);
    if (!ensure_dir_utf8(base) || !ensure_dir_utf8(patch)) return 2;
    const std::string original = "original";
    const std::string patched = "patched";
    if (!write_file_utf8(base + "/test.txt", original.data(), original.size()) ||
        !write_file_utf8(patch + "/test.txt", patched.data(), patched.size())) return 3;

    OverlaySource overlay;
    std::string err;
    if (!overlay.add_directory("base", base, 0, &err) || !overlay.add_directory("patch", patch, 10, &err) ||
        !overlay.set_private_overlay("private", private_root, 100, &err)) {
        std::cerr << err << "\n"; return 4;
    }
    std::vector<uint8_t> bytes;
    OverlayReadProvenance prov;
    if (!overlay.read_file("TEST.TXT", bytes, &prov, &err) ||
        std::string(bytes.begin(), bytes.end()) != patched || prov.layer != "patch") { std::cerr << "read priority failed: " << err << "\n"; return 5; }
    const std::string private_text = "private";
    if (!overlay.write_file("test.txt", private_text.data(), private_text.size(), &err) ||
        !overlay.read_file("test.txt", bytes, &prov, &err) || prov.layer != "private" ||
        std::string(bytes.begin(), bytes.end()) != private_text) return 6;
    if (!overlay.whiteout("test.txt", &err) || overlay.read_file("test.txt", bytes, nullptr, &err)) return 7;

    const uint8_t utf8[] = {0xE4,0xB8,0xAD,0xE6,0x96,0x87};
    const uint8_t utf16[] = {0xFF,0xFE,0x2D,0x4E,0x87,0x65};
    TextEncoding enc = TextEncoding::Unknown;
    if (detect_text_encoding(utf8, sizeof(utf8)) != TextEncoding::Utf8 ||
        decode_text_to_utf8(utf16, sizeof(utf16), &enc) != "中文" || enc != TextEncoding::Utf16LE) return 8;

    const std::string json = overlay.audit_json();
    if (json.find("\\\"layers\\\"") != std::string::npos) return 9;

    // ---- 10: aPLib 官方自测向量 ----
    const uint8_t ap[] = {'T',0x00,'h','e',' ','q','u','i','c','k',0xEC,'b',0x0E,'r','o','w','n',0xCE,'f',0xAE,'x',0x80,
                          'j','u','m','p','s',0xED,0xE4,'v','e','u','r','`','t','?','l','a','z','y',0xEA,'d',0xFE,'g',0xC0,0x00};
    std::vector<uint8_t> plain;
    if (!aplib_decompress(ap, sizeof(ap), plain, 64, &err) ||
        std::string(plain.begin(), plain.end()) != "The quick brown fox jumps over the lazy dog") {
        std::cerr << "aplib vector failed: " << err << "\n"; return 10;
    }

    // ---- 11..19: 严格编码 ----
    const uint8_t gbk_cn[] = {0xD6, 0xD0, 0xCE, 0xC4};          // "中文" GBK
    const uint8_t cp932_ai[] = {0x82, 0xA0, 0x82, 0xA2, 0x82, 0xA4};  // "あいう" CP932
    const uint8_t big5_cn[] = {0xA4, 0xA4};                      // "中" Big5
    const uint8_t utf16_nobom[] = {0x2D, 0x4E, 0x87, 0x65};      // "中文" UTF-16LE 无 BOM
    const uint8_t bad_utf8[] = {0xC3, 0x28};
    const uint8_t odd_utf16[] = {0xFF, 0xFE, 0x2D};
    const uint8_t lone_surrogate[] = {0x00, 0xD8, 0x41, 0x00};
    TextEncoding te = TextEncoding::Unknown;
    if (!text_encoding_from_name("GBK", te) || te != TextEncoding::Gbk ||
        !text_encoding_from_name("shift_jis", te) || te != TextEncoding::Cp932 ||
        !text_encoding_from_name("auto", te) || te != TextEncoding::Unknown ||
        text_encoding_from_name("bogus-encoding", te)) { std::cerr << "encoding name parse failed\n"; return 11; }
    std::string s;
    if (!decode_text_strict(gbk_cn, sizeof(gbk_cn), TextEncoding::Gbk, s, &err) || s != "中文" ||
        !decode_text_strict(cp932_ai, sizeof(cp932_ai), TextEncoding::Cp932, s, &err) || s != "あいう" ||
        !decode_text_strict(big5_cn, sizeof(big5_cn), TextEncoding::Big5, s, &err) || s != "中" ||
        !decode_text_strict(utf16_nobom, sizeof(utf16_nobom), TextEncoding::Utf16LE, s, &err) || s != "中文" ||
        !decode_text_strict(utf8, sizeof(utf8), TextEncoding::Utf8, s, &err) || s != "中文") { std::cerr << "strict decode basic failed: " << err << "\n"; return 12; }
    if (decode_text_strict(gbk_cn, sizeof(gbk_cn), TextEncoding::Utf8, s, &err) ||
        decode_text_strict(bad_utf8, sizeof(bad_utf8), TextEncoding::Utf8, s, &err) ||
        decode_text_strict(odd_utf16, sizeof(odd_utf16), TextEncoding::Utf16LE, s, &err) ||
        decode_text_strict(lone_surrogate, sizeof(lone_surrogate), TextEncoding::Utf16LE, s, &err) ||
        decode_text_strict(gbk_cn, sizeof(gbk_cn), TextEncoding::Unknown, s, &err)) { std::cerr << "strict decode must reject invalid input\n"; return 13; }
    if (detect_text_encoding_strict(cp932_ai, sizeof(cp932_ai)) != TextEncoding::Cp932 ||
        detect_text_encoding_strict(gbk_cn, sizeof(gbk_cn)) != TextEncoding::Gbk ||
        detect_text_encoding_strict(utf8, sizeof(utf8)) != TextEncoding::Utf8 ||
        detect_text_encoding_strict(utf16, sizeof(utf16)) != TextEncoding::Utf16LE) { std::cerr << "strict detect failed\n"; return 14; }
    {
        const uint8_t undecodable[] = {0xFF, 0xFF};
        if (detect_text_encoding_strict(undecodable, sizeof(undecodable)) != TextEncoding::Unknown) { std::cerr << "strict detect must return Unknown for undecodable bytes\n"; return 14; }
        // 注意：{0xC3,0x28} 虽非法 UTF-8，但严格意义上是合法的 CP932 半角假名+括号，检测为 CP932 属正确行为；
        // 严格 UTF-8 解码（显式选 UTF-8）必须拒绝它（上方已测）。
    }
    // 用户偏好优先：显式 GBK 首选解 GBK 字节成功；显式 UTF-8 首选解 GBK 字节必须严格失败且不回退
    if (!decode_text_auto_strict(gbk_cn, sizeof(gbk_cn), TextEncoding::Gbk, s, &enc, &err) || s != "中文" || enc != TextEncoding::Gbk ||
        decode_text_auto_strict(gbk_cn, sizeof(gbk_cn), TextEncoding::Utf8, s, &enc, &err)) { std::cerr << "preferred encoding precedence failed\n"; return 15; }
    if (!decode_text_auto_strict(gbk_cn, sizeof(gbk_cn), TextEncoding::Unknown, s, &enc, &err) || s != "中文" || enc != TextEncoding::Gbk) { std::cerr << "auto strict decode failed: " << err << "\n"; return 16; }
    {
        const uint8_t bom_utf8[] = {0xEF, 0xBB, 0xBF, 0xE4, 0xB8, 0xAD};
        if (!decode_text_auto_strict(bom_utf8, sizeof(bom_utf8), TextEncoding::Unknown, s, &enc, &err) || s != "中" || enc != TextEncoding::Utf8) { std::cerr << "BOM decode failed\n"; return 17; }
        const uint8_t gb18030_4b[] = {0x81, 0x30, 0x81, 0x30};  // U+0080 的 GB18030 四字节形式
        if (!decode_text_strict(gb18030_4b, sizeof(gb18030_4b), TextEncoding::Gb18030, s, &err) || s != "\xC2\x80") { std::cerr << "GB18030 strict decode failed: " << err << "\n"; return 18; }
    }

    // ---- 19..24: per-game vgemu_config.json ----
    const std::string cfg_root = root + "/game";
    if (!ensure_dir_utf8(cfg_root) || !ensure_dir_utf8(cfg_root + "/fonts")) return 19;
    {
        VgemuConfig cfg;
        if (!load_vgemu_config(cfg_root, cfg) || cfg.present) { std::cerr << "missing config should be default\n"; return 19; }
        const uint8_t font_hdr[] = {'O','T','T','O', 0, 1, 0, 0, 0, 0, 0, 0};
        if (!write_file_utf8(cfg_root + "/fonts/test.otf", font_hdr, sizeof(font_hdr))) return 20;
        const std::string json_txt = "{\"text\":{\"encoding\":\"gbk\",\"font_file\":\"fonts\\\\test.otf\"},\"other\":123}";
        if (!write_file_utf8(cfg_root + "/vgemu_config.json", json_txt.data(), json_txt.size())) return 20;
        if (!load_vgemu_config(cfg_root, cfg) || !cfg.present || !cfg.valid || cfg.text.encoding != TextEncoding::Gbk ||
            cfg.text.encoding_name != "GBK" || !cfg.text.has_encoding || cfg.text.font_file != "fonts/test.otf" || !cfg.text.has_font_file) {
            std::cerr << "config load failed: " << cfg.error << "\n"; return 20;
        }
        if (game_config_decode_text(cfg, gbk_cn, sizeof(gbk_cn), s, &enc, &err) != true || s != "中文" || enc != TextEncoding::Gbk) { std::cerr << "config decode failed\n"; return 21; }
        // 用户 GBK 配置优先于自动检测：自动检测会判为 CP932 的半角假名字节，在用户选 GBK 时必须按 GBK 解码
        if (!game_config_decode_text(cfg, cp932_ai, sizeof(cp932_ai), s, &enc, &err) || enc != TextEncoding::Gbk) {
            std::cerr << "user encoding must take precedence over auto-detection: " << err << "\n"; return 21;
        }
        // 用户显式 UTF-8 解 GBK 字节：必须严格失败，不回退到自动检测
        VgemuConfig cfg8;
        if (!parse_vgemu_config_json("{\"text\":{\"encoding\":\"UTF-8\"}}", cfg_root, cfg8) || cfg8.text.encoding != TextEncoding::Utf8) { std::cerr << "utf8 cfg failed\n"; return 21; }
        if (game_config_decode_text(cfg8, gbk_cn, sizeof(gbk_cn), s, &enc, &err) || err.empty()) { std::cerr << "user encoding mismatch must fail strictly\n"; return 21; }
        std::string fpath;
        if (!game_config_resolve_font(cfg, cfg_root, fpath, &err) || fpath != cfg_root + "/fonts/test.otf") { std::cerr << "font resolve failed: " << err << "\n"; return 22; }
        // 非法配置：未知编码 / 绝对路径 / 越界 '..' / 缺字体 / 非字体魔数 / JSON 语法错误
        const char* bad_cfgs[] = {
            "{\"text\":{\"encoding\":\"wat\"}}",
            "{\"text\":{\"font_file\":\"/abs.ttf\"}}",
            "{\"text\":{\"font_file\":\"../escape.ttf\"}}",
            "{\"text\":{\"font_file\":\"fonts/missing.ttf\"}}",
            "{\"text\":{\"font_file\":\"vgemu_config.json\"}}",
            "{\"text\":{\"encoding\":\"GBK\"",
            "{\"text\":{\"encoding\":42}}",
            "[1,2,3]",
        };
        for (const char* bad : bad_cfgs) {
            VgemuConfig bc;
            if (parse_vgemu_config_json(bad, cfg_root, bc)) { std::cerr << "bad config accepted: " << bad << "\n"; return 23; }
            if (bc.error.empty()) { std::cerr << "bad config without diagnostic\n"; return 23; }
        }
        VgemuConfig empty_cfg;
        if (!parse_vgemu_config_json("{}", cfg_root, empty_cfg) || !empty_cfg.valid || empty_cfg.text.has_encoding || empty_cfg.text.has_font_file) { std::cerr << "empty config should inherit\n"; return 24; }
        VgemuConfig bom_cfg;
        const std::string bom_json = "\xEF\xBB\xBF" "{\"text\":{\"encoding\":\"UTF-8\"}}";
        if (!parse_vgemu_config_json(bom_json, cfg_root, bom_cfg) || bom_cfg.text.encoding != TextEncoding::Utf8) { std::cerr << "BOM json failed\n"; return 24; }
    }

    // ---- 25..29: 合成 EVB 容器（未压缩 + aPLib 分块压缩）→ EvbArchive → OverlaySource ----
    {
        const std::string raw_name = "hello.txt", raw_data = "hello evb";
        const std::string comp_name = "compressed.txt";
        const std::string comp_orig = "The quick brown fox jumps over the lazy dog";
        std::vector<uint8_t> chunk(ap, ap + sizeof(ap));
        std::vector<uint8_t> evb = build_synthetic_evb(raw_name, raw_data, comp_name, comp_orig, chunk);
        const std::string evb_path = root + "/synthetic_evb.chs";
        if (!write_file_utf8(evb_path, evb.data(), evb.size())) return 25;
        auto archive = evb_open_shared(evb_path, &err);
        if (!archive || archive->size() != 2 || archive->info().magic_offset != 0 || archive->info().tree_truncated) {
            std::cerr << "synthetic EVB open failed: " << err << "\n"; return 25;
        }
        std::vector<uint8_t> out;
        if (!archive->read_by_name("hello.txt", out, &err) || std::string(out.begin(), out.end()) != raw_data) { std::cerr << "evb raw read failed: " << err << "\n"; return 26; }
        if (!archive->read_by_name("COMPRESSED.TXT", out, &err) || std::string(out.begin(), out.end()) != comp_orig) { std::cerr << "evb compressed read failed: " << err << "\n"; return 27; }
        if (archive->find("no-such-file") != -1) return 27;
        OverlaySource evbo;
        if (!evbo.add_directory("base", base, 0, &err) || !evb_mount(archive, evbo, "evb_patch", 200, &err)) { std::cerr << "evb mount failed: " << err << "\n"; return 28; }
        if (!evbo.read_file("compressed.txt", out, &prov, &err) || prov.layer != "evb_patch" || prov.priority != 200 ||
            std::string(out.begin(), out.end()) != comp_orig) { std::cerr << "evb overlay read failed: " << err << "\n"; return 28; }
        if (!evbo.read_file("test.txt", out, &prov, &err) || prov.layer != "base") return 29;
        // 截断的 EVB 文件必须失败而不是崩溃/误读
        EvbArchive bad;
        const std::string bad_path = root + "/synthetic_evb_truncated.chs";
        if (!write_file_utf8(bad_path, evb.data(), 90)) return 29;
        if (bad.open(bad_path, &err)) {
            bool any_fail = false;
            std::vector<uint8_t> b2;
            for (size_t i = 0; i < bad.size(); ++i) if (!bad.read(i, b2, nullptr)) any_fail = true;
            if (!any_fail && bad.size() > 0) { std::cerr << "truncated EVB unexpectedly readable\n"; return 29; }
        }
    }

    // ---- 30..34: 合成 CHSPACK2（ChihanaPacker 合成约定）+ 视图过滤 + probe ----
    {
        std::vector<ChihanaPackBuildEntry> items(3);
        items[0].name = "data/script.ks"; items[0].view = ""; items[0].data.assign(gbk_cn, gbk_cn + sizeof(gbk_cn));
        items[1].name = "data/cg01.tlg"; items[1].view = "ImagesOptional"; items[1].data = {1, 2, 3, 4};
        items[2].name = "savedata/global.dat"; items[2].view = "AllCGSave"; items[2].data = {9, 9};
        std::vector<uint8_t> pkg;
        if (!chihanapack_build_synthetic(items, pkg, &err)) { std::cerr << "chs build failed: " << err << "\n"; return 30; }
        const std::string chs_path = root + "/synthetic_chihanapack.chs";
        if (!write_file_utf8(chs_path, pkg.data(), pkg.size())) return 30;
        if (chihanapack_probe(chs_path) != "chihanapack-synthetic") { std::cerr << "chs probe failed: " << chihanapack_probe(chs_path) << "\n"; return 30; }
        auto car = chihanapack_open_shared(chs_path, &err);
        if (!car || car->size() != 3 || car->info().producer != "ChihanaPackerVer2.0") { std::cerr << "chs open failed: " << err << "\n"; return 31; }
        if (car->entries_in_view("").size() != 1 || car->views().size() != 3) { std::cerr << "chs views failed\n"; return 31; }
        OverlaySource co;
        if (!chihanapack_mount(car, co, "chs_patch", 200, "", &err)) { std::cerr << "chs mount failed: " << err << "\n"; return 32; }
        std::vector<uint8_t> out;
        if (!co.read_file("data/script.ks", out, &prov, &err) || prov.layer != "chs_patch" || out.size() != 4) { std::cerr << "chs overlay read failed: " << err << "\n"; return 32; }
        if (co.read_file("data/cg01.tlg", out, &prov, &err)) { std::cerr << "optional ImagesOptional view must not be mounted by default\n"; return 33; }
        if (car->entries_in_view("ImagesOptional").size() != 1 || car->entries_in_view("AllCGSave").size() != 1) return 33;
        // 头部出现 ChihanaPacker 字样但非 CHSPACK2 → probe 明确为未识别布局，open 必须拒绝（不猜测）
        std::string fake = "ChihanaPackerVer2.0\x00\x00\x00\x00" + std::string(100, '\0');
        const std::string fake_path = root + "/fake_chihanapacker.chs";
        if (!write_file_utf8(fake_path, fake.data(), fake.size())) return 34;
        if (chihanapack_probe(fake_path) != "chihanapacker-unrecognized-layout") { std::cerr << "fake probe=" << chihanapack_probe(fake_path) << "\n"; return 34; }
        ChihanaPackArchive cfa;
        if (cfa.open(fake_path, &err)) { std::cerr << "unrecognized ChihanaPacker layout must not open\n"; return 34; }
    }

    // ---- 35..40: R6-01 外置辅助 env 通道（VGEMU_TEXT_ENCODING / VGEMU_FONT_FILE，最低优先级）----
    {
        const std::string env_none = root + "/env_none";
        const std::string env_empty = root + "/env_empty";
        const std::string env_cfg = root + "/env_cfg";
        if (!ensure_dir_utf8(env_none) || !ensure_dir_utf8(env_empty) || !ensure_dir_utf8(env_cfg) || !ensure_dir_utf8(env_cfg + "/fonts")) return 35;
        if (!ensure_dir_utf8(env_none + "/fonts")) return 35;
        const uint8_t font_hdr2[] = {'O', 'T', 'T', 'O', 0, 1, 0, 0};
        if (!write_file_utf8(env_cfg + "/fonts/envdemo.otf", font_hdr2, sizeof(font_hdr2))) return 35;
        if (!write_file_utf8(env_none + "/fonts/envdemo.otf", font_hdr2, sizeof(font_hdr2))) return 35;
        const std::string empty_json = "{}";
        if (!write_file_utf8(env_empty + "/vgemu_config.json", empty_json.data(), empty_json.size())) return 35;
        const std::string cfg_json = "{\"text\":{\"encoding\":\"GBK\",\"font_file\":\"fonts/envdemo.otf\"}}";
        if (!write_file_utf8(env_cfg + "/vgemu_config.json", cfg_json.data(), cfg_json.size())) return 35;

        // 35: 无 json + 显式 env → 生效；编码/字体来源=env；解码 GBK、字体解析成功
        VgemuConfig c;
        GameConfigEnv e;
        e.text_encoding = "gbk";
        e.font_file = "fonts/envdemo.otf";
        if (!load_vgemu_config(env_none, c, &e) || c.present || !c.valid) return 35;
        if (!c.text.has_encoding || c.text.encoding != TextEncoding::Gbk || c.text.encoding_name != "GBK" || c.text.encoding_source != "env") { std::cerr << "env encoding not applied\n"; return 35; }
        if (!c.text.has_font_file || c.text.font_source != "env" || c.text.font_path != env_none + "/fonts/envdemo.otf") { std::cerr << "env font not applied: path=" << c.text.font_path << "\n"; return 35; }
        if (!game_config_decode_text(c, gbk_cn, sizeof(gbk_cn), s, &enc, &err) || s != "中文" || enc != TextEncoding::Gbk) { std::cerr << "env GBK decode failed: " << err << "\n"; return 35; }
        std::string fpath2;
        if (!game_config_resolve_font(c, env_none, fpath2, &err) || fpath2 != env_none + "/fonts/envdemo.otf") { std::cerr << "env font resolve failed: " << err << "\n"; return 35; }
        if (c.notes.empty()) return 35;

        // 36: 无 env → 仍为自动；json 显式字段优先于 env（env 被忽略并记 note）
        VgemuConfig c0;
        GameConfigEnv e0;
        if (!load_vgemu_config(env_none, c0, &e0) || c0.text.has_encoding || c0.text.encoding_source != "auto" || c0.text.has_font_file || c0.text.font_source != "none") { std::cerr << "no env should leave auto\n"; return 36; }
        VgemuConfig cc;
        GameConfigEnv ec;
        ec.text_encoding = "CP932";
        ec.font_file = env_cfg + "/fonts/envdemo.otf";
        if (!load_vgemu_config(env_cfg, cc, &ec) || !cc.present || !cc.valid) return 36;
        if (cc.text.encoding != TextEncoding::Gbk || cc.text.encoding_source != "config" || cc.text.font_source != "config" || cc.text.font_path != env_cfg + "/fonts/envdemo.otf") { std::cerr << "json must take precedence over env\n"; return 36; }
        bool saw_enc_note = false, saw_font_note = false;
        for (const auto& n : cc.notes) {
            if (n.find("VGEMU_TEXT_ENCODING") != std::string::npos && n.find("takes precedence") != std::string::npos) saw_enc_note = true;
            if (n.find("VGEMU_FONT_FILE") != std::string::npos && n.find("takes precedence") != std::string::npos) saw_font_note = true;
        }
        if (!saw_enc_note || !saw_font_note) { std::cerr << "expected precedence notes missing\n"; return 36; }

        // 37: json 存在但未显式设置字段（{}）→ env 兜底生效（含绝对路径字体）
        VgemuConfig ce;
        GameConfigEnv e2;
        e2.text_encoding = "GB18030";
        e2.font_file = env_cfg + "/fonts/envdemo.otf";
        if (!load_vgemu_config(env_empty, ce, &e2) || !ce.present || !ce.text.has_encoding || ce.text.encoding != TextEncoding::Gb18030 || ce.text.encoding_source != "env") { std::cerr << "env fallback with empty json failed\n"; return 37; }
        if (!ce.text.has_font_file || ce.text.font_source != "env" || ce.text.font_path != env_cfg + "/fonts/envdemo.otf") { std::cerr << "absolute env font failed: " << ce.text.font_path << "\n"; return 37; }

        // 38: 无效 env 值被忽略 + 记日志；自动检测仍工作（自定义 log sink 可接管）
        VgemuConfig cb;
        GameConfigEnv eb;
        eb.text_encoding = "wat";
        eb.font_file = "fonts/missing.otf";
        game_config_set_log_sink([](const std::string&) {});
        bool okb = load_vgemu_config(env_none, cb, &eb);
        game_config_set_log_sink(nullptr);
        if (!okb || !cb.valid || cb.text.has_encoding || cb.text.encoding_source != "auto" || cb.text.has_font_file || cb.text.font_source != "none") { std::cerr << "invalid env must be ignored\n"; return 38; }
        int ignored_notes = 0;
        for (const auto& n : cb.notes) if (n.find("ignored") != std::string::npos) ++ignored_notes;
        if (ignored_notes < 2) { std::cerr << "invalid env notes missing\n"; return 38; }
        if (!game_config_decode_text(cb, gbk_cn, sizeof(gbk_cn), s, &enc, &err) || s != "中文" || enc != TextEncoding::Gbk) { std::cerr << "auto must still work after invalid env\n"; return 38; }
        // 非法字体 env：非字体文件 / 越界相对路径 / 不存在绝对路径 / 缺失相对路径 → 忽略（json {} 无优先字段，确保 env 真正被尝试）
        const char* bad_fonts[] = {"vgemu_config.json", "../escape.otf", "/abs/nonexistent.otf", "fonts/nope.otf"};
        for (const char* bf : bad_fonts) {
            VgemuConfig bf_cfg;
            GameConfigEnv bf_env;
            bf_env.font_file = bf;
            if (!load_vgemu_config(env_empty, bf_cfg, &bf_env) || bf_cfg.text.has_font_file || bf_cfg.text.font_source != "none") { std::cerr << "bad env font accepted: " << bf << "\n"; return 39; }
        }
        // 空/"auto" env 编码与空白字体 → 静默忽略（无 note）
        VgemuConfig ca;
        GameConfigEnv ea;
        ea.text_encoding = "auto";
        ea.font_file = "  ";
        if (!load_vgemu_config(env_none, ca, &ea) || ca.text.has_encoding || ca.text.encoding_source != "auto" || ca.text.has_font_file || !ca.notes.empty()) { std::cerr << "auto/empty env should be ignored silently\n"; return 39; }

        // 40: 进程环境通道（env==nullptr → 实时 getenv）：setenv → 生效；json 优先；unsetenv → 恢复 auto
        set_process_env("VGEMU_TEXT_ENCODING", "CP932");
        set_process_env("VGEMU_FONT_FILE", "fonts/envdemo.otf");
        {
            VgemuConfig cp;
            if (!load_vgemu_config(env_none, cp) || cp.text.encoding != TextEncoding::Cp932 || cp.text.encoding_source != "env" || cp.text.font_path != env_none + "/fonts/envdemo.otf") { std::cerr << "process env channel failed\n"; return 40; }
            VgemuConfig cpf;
            if (!load_vgemu_config(env_cfg, cpf) || cpf.text.encoding != TextEncoding::Gbk || cpf.text.encoding_source != "config") { std::cerr << "json must beat process env\n"; return 40; }
        }
        set_process_env("VGEMU_TEXT_ENCODING", "");
        set_process_env("VGEMU_FONT_FILE", "");
        {
            VgemuConfig cr;
            if (!load_vgemu_config(env_none, cr) || cr.text.has_encoding || cr.text.encoding_source != "auto" || cr.text.has_font_file) { std::cerr << "unsetenv did not restore auto\n"; return 40; }
        }
    }

    // ---- 41/42: 确定性模糊自检：合成 CHSPACK2 与合成 EVB 的变异体不得崩溃/越界（不宣称真实 ChihanaPacker 格式）----
    size_t fuzz_chs_opened = 0, fuzz_chs_rejected = 0, fuzz_chs_reads = 0;
    size_t fuzz_evb_opened = 0, fuzz_evb_rejected = 0, fuzz_evb_reads = 0;
    {
        std::vector<ChihanaPackBuildEntry> items(3);
        items[0].name = "data/scenario/sample.ks"; items[0].view = ""; items[0].data.assign(64, 0x41);
        items[1].name = "data/系统/中文名.tjs"; items[1].view = "AlwaysLoad"; items[1].data.assign(gbk_cn, gbk_cn + sizeof(gbk_cn));
        items[2].name = "data/cg01.tlg"; items[2].view = "ImagesOptional"; items[2].data = {1, 2, 3, 4};
        std::vector<uint8_t> base;
        if (!chihanapack_build_synthetic(items, base, &err) || base.size() < 64) return 41;
        const std::string fuzz_path = root + "/fuzz_chs.chs";
        uint32_t rng = 0x12345678u;
        auto next = [&rng]() { rng = rng * 1664525u + 1013904223u; return rng; };
        for (int iter = 0; iter < 300; ++iter) {
            std::vector<uint8_t> m = base;
            int mode = iter % 5;
            if (mode == 0 && !m.empty()) m[next() % m.size()] ^= (uint8_t)(1u << (next() % 8));
            else if (mode == 1) m.resize(next() % (m.size() + 1));
            else if (mode == 2 && m.size() > 64) m[64 + (next() % (m.size() - 64))] = (uint8_t)next();
            else if (mode == 3) m[8 + (next() % 52)] = (uint8_t)next();  // 头字段
            else if (m.size() > 40) m[32 + (next() % 8)] = (uint8_t)next();  // data_offset 附近
            if (!write_file_utf8(fuzz_path, m.data(), m.size())) return 41;
            ChihanaPackArchive f;
            std::string fe;
            if (f.open(fuzz_path, &fe)) {
                ++fuzz_chs_opened;
                std::vector<uint8_t> out;
                for (size_t i = 0; i < f.size(); ++i) if (f.read(i, out, nullptr)) ++fuzz_chs_reads;
            } else {
                ++fuzz_chs_rejected;
            }
        }
        if (fuzz_chs_opened + fuzz_chs_rejected != 300) return 41;

        // 合成 EVB 变异（截断/翻转/改字段）同样不得崩溃
        const std::vector<uint8_t> evb_base = build_synthetic_evb("hello.txt", "hello evb", "compressed.txt",
            "The quick brown fox jumps over the lazy dog", std::vector<uint8_t>(ap, ap + sizeof(ap)));
        const std::string evb_fuzz_path = root + "/fuzz_evb.chs";
        rng = 0x9E3779B9u;
        for (int iter = 0; iter < 300; ++iter) {
            std::vector<uint8_t> m = evb_base;
            int mode = iter % 5;
            if (mode == 0 && !m.empty()) m[next() % m.size()] ^= (uint8_t)(1u << (next() % 8));
            else if (mode == 1) m.resize(next() % (m.size() + 1));
            else if (mode == 2 && m.size() > 79) m[79 + (next() % (m.size() - 79))] = (uint8_t)next();
            else if (mode == 3) m[64 + (next() % 16)] = (uint8_t)next();
            else if (m.size() > 40) m[4 + (next() % 12)] = (uint8_t)next();
            if (!write_file_utf8(evb_fuzz_path, m.data(), m.size())) return 42;
            EvbArchive f;
            std::string fe;
            if (f.open(evb_fuzz_path, &fe)) {
                ++fuzz_evb_opened;
                std::vector<uint8_t> out;
                for (size_t i = 0; i < f.size(); ++i) if (f.read(i, out, nullptr)) ++fuzz_evb_reads;
            } else {
                ++fuzz_evb_rejected;
            }
        }
        if (fuzz_evb_opened + fuzz_evb_rejected != 300) return 42;
    }
    std::cout << "FUZZ_CHS iterations=300 opened=" << fuzz_chs_opened << " rejected=" << fuzz_chs_rejected
              << " reads_ok=" << fuzz_chs_reads << " (synthetic CHSPACK2; real ChihanaPacker format NOT verified)\n";
    std::cout << "FUZZ_EVB iterations=300 opened=" << fuzz_evb_opened << " rejected=" << fuzz_evb_rejected
              << " reads_ok=" << fuzz_evb_reads << " (synthetic EVB)\n";

    // ---- 43: R7-01 env 通道快照 + apply_game_config_env 幂等（同一 env 重复合并不产生误导 note）----
    {
        const std::string env_none = root + "/env_none";
        const std::string env_cfg = root + "/env_cfg";
        VgemuConfig c;
        GameConfigEnv e;
        e.text_encoding = "GBK";
        e.font_file = "fonts/envdemo.otf";
        if (!load_vgemu_config(env_none, c, &e) || c.text.encoding_source != "env" || c.text.font_source != "env") { std::cerr << "env baseline for idempotence failed\n"; return 43; }
        const size_t notes_before = c.notes.size();
        const TextEncoding enc_before = c.text.encoding;
        const std::string font_before = c.text.font_path;
        apply_game_config_env(c, env_none, e);  // 重复合并：应幂等（编码/字体/notes 均不变）
        if (c.text.encoding != enc_before || c.text.font_path != font_before || c.notes.size() != notes_before) {
            std::cerr << "apply_game_config_env not idempotent: notes " << notes_before << " -> " << c.notes.size() << "\n";
            return 43;
        }
        // 进程 env 快照 → 显式传给 load；快照优先级与进程 env 相同（json 仍优先）
        set_process_env("VGEMU_TEXT_ENCODING", "BIG5");
        GameConfigEnv snap = game_config_env_from_process();
        set_process_env("VGEMU_TEXT_ENCODING", "");
        if (snap.text_encoding != "BIG5") { std::cerr << "env snapshot did not capture VGEMU_TEXT_ENCODING\n"; return 43; }
        VgemuConfig cs;
        if (!load_vgemu_config(env_none, cs, &snap) || cs.text.encoding != TextEncoding::Big5 || cs.text.encoding_source != "env") { std::cerr << "env snapshot not applied\n"; return 43; }
        VgemuConfig cj;
        if (!load_vgemu_config(env_cfg, cj, &snap) || cj.text.encoding != TextEncoding::Gbk || cj.text.encoding_source != "config") { std::cerr << "json must beat env snapshot\n"; return 43; }
    }

    // ---- 44: 模拟引擎消费接线（game-first：游戏内显式设置优先；否则 config json > env > 自动检测；严格失败不回退）----
    {
        const std::string env_none = root + "/env_none";
        const std::string env_cfg = root + "/env_cfg";
        auto engine_decode = [](const VgemuConfig& cfg, const uint8_t* p, size_t n, bool game_explicit,
                                std::string& out, std::string* derr) -> bool {
            if (game_explicit) { out = "GAME"; return true; }  // 游戏内显式设置优先，不被外置辅助覆盖
            if (cfg.valid && cfg.text.has_encoding) return game_config_decode_text(cfg, p, n, out, nullptr, derr);
            return decode_text_auto_strict(p, n, TextEncoding::Unknown, out, nullptr, derr);
        };
        GameConfigEnv e;
        e.text_encoding = "GBK";
        e.font_file = "fonts/envdemo.otf";
        VgemuConfig cfg_env;
        if (!load_vgemu_config(env_none, cfg_env, &e)) return 44;
        std::string out, derr;
        if (!engine_decode(cfg_env, gbk_cn, sizeof(gbk_cn), false, out, &derr) || out != "中文") { std::cerr << "engine wiring env decode failed: " << derr << "\n"; return 44; }
        if (!engine_decode(cfg_env, gbk_cn, sizeof(gbk_cn), true, out, &derr) || out != "GAME") { std::cerr << "game-internal setting must win over env\n"; return 44; }
        const uint8_t invalid_gbk[] = {0xFF, 0xFF};  // 非合法 GBK：显式 env 编码严格失败，不回退自动检测
        if (engine_decode(cfg_env, invalid_gbk, sizeof(invalid_gbk), false, out, &derr)) { std::cerr << "explicit env encoding must fail strictly on mismatch\n"; return 44; }
        VgemuConfig cfg_both;
        if (!load_vgemu_config(env_cfg, cfg_both, &e) || cfg_both.text.encoding_source != "config") return 44;
        if (!engine_decode(cfg_both, gbk_cn, sizeof(gbk_cn), false, out, &derr) || out != "中文") { std::cerr << "engine wiring json>env decode failed\n"; return 44; }
        std::string fpath;
        if (!game_config_resolve_font(cfg_env, env_none, fpath, &derr) || fpath != env_none + "/fonts/envdemo.otf") { std::cerr << "engine font wiring failed: " << derr << "\n"; return 44; }
        VgemuConfig cfg_auto;
        GameConfigEnv e_empty;
        if (!load_vgemu_config(env_none, cfg_auto, &e_empty) || cfg_auto.text.has_encoding) return 44;
        if (!engine_decode(cfg_auto, gbk_cn, sizeof(gbk_cn), false, out, &derr) || out != "中文") { std::cerr << "engine auto fallback decode failed\n"; return 44; }
    }

    // ---- 45: 引擎接线自检（只读静态扫描）：分类器夹具（已接/未接/仅注释+#include）+ 真实 16 组件扫描 ----
    {
        const std::string fix_dir = root + "/wiring_fixture";
        if (!ensure_dir_utf8(fix_dir)) return 45;
        const std::string wired_src =
            "bool E::start(const GameSource& s, std::string* e) {\n"
            "    if (!load_vgemu_config(s.root, cfg_)) return false;\n"
            "    std::string out; game_config_decode_text(cfg_, p, n, out, nullptr, nullptr);\n"
            "    return true;\n}\n";
        const std::string unwired_src =
            "#include \"vgemu/game_config.h\"\n"
            "// load_vgemu_config(game_root, cfg) 仅注释，不算已接\n"
            "bool U::start(const GameSource& s, std::string* e) { return true; }\n";
        if (!write_file_utf8(fix_dir + "/wired.cpp", wired_src.data(), wired_src.size()) ||
            !write_file_utf8(fix_dir + "/unwired.cpp", unwired_src.data(), unwired_src.size())) return 45;
        WiringScan sw = scan_wiring_files("fixture_wired", {fix_dir + "/wired.cpp"});
        WiringScan su = scan_wiring_files("fixture_unwired", {fix_dir + "/unwired.cpp"});
        if (!sw.consumed || sw.cfg_calls != 2 || sw.start_line != 1) { std::cerr << "wiring classifier missed wired fixture (calls=" << sw.cfg_calls << " start=" << sw.start_line << ")\n"; return 45; }
        if (su.consumed || su.cfg_calls != 0) { std::cerr << "wiring classifier false-positive on comments/include (calls=" << su.cfg_calls << ")\n"; return 45; }
        const std::string core_dir = locate_core_dir();
        if (core_dir.empty()) { std::cerr << "cannot locate core dir for wiring audit\n"; return 45; }
        std::vector<WiringScan> scans = scan_all_wiring(core_dir);
        if (scans.size() != 16) { std::cerr << "wiring audit component count=" << scans.size() << "\n"; return 45; }
        for (const auto& s : scans) if (!s.exists || s.lines == 0) { std::cerr << "wiring audit missing source for " << s.id << "\n"; return 45; }
        print_wiring_report(scans, std::cout);
    }

    std::cout << "SELF_TEST=PASS\n" << overlay.audit_text();
    return 0;
}

int evb_list(const std::string& path, bool encoding_audit, bool verify) {
    vgemu::EvbArchive arc;
    std::string err;
    if (!arc.open(path, &err)) { std::cerr << "EVB_OPEN_FAIL " << err << "\n"; return 1; }
    const auto& inf = arc.info();
    std::cout << "EVB_OPEN_OK path=" << path << " entries=" << arc.size() << " magic_offset=" << inf.magic_offset
              << " file_size=" << inf.file_size << " data_start=" << inf.data_start << " data_end=" << inf.data_end
              << " table_end=" << inf.table_end << " folders=" << inf.folder_count << " top_objects=" << inf.top_objects
              << " truncated=" << (inf.tree_truncated ? 1 : 0) << "\n";
    if (!inf.tree_note.empty()) std::cout << "EVB_NOTE " << inf.tree_note << "\n";
    size_t compressed = 0;
    uint64_t sum_stored = 0, sum_orig = 0;
    std::map<std::string, std::pair<size_t, uint64_t>> by_dir;
    for (const auto& e : arc.entries()) {
        if (e.compressed) ++compressed;
        sum_stored += e.stored_size; sum_orig += e.original_size;
        std::string d = e.name.find('/') == std::string::npos ? "." : e.name.substr(0, e.name.rfind('/'));
        by_dir[d].first += 1; by_dir[d].second += e.original_size;
        std::cout << "EVB_ENTRY " << e.name << " orig=" << e.original_size << " stored=" << e.stored_size
                  << " offset=" << e.data_offset << (e.compressed ? " compressed" : "") << "\n";
    }
    std::cout << "EVB_SUMMARY entries=" << arc.size() << " compressed=" << compressed << " sum_original=" << sum_orig
              << " sum_stored=" << sum_stored << "\n";
    for (const auto& kv : by_dir)
        std::cout << "EVB_DIR " << kv.first << " entries=" << kv.second.first << " bytes=" << kv.second.second << "\n";
    if (verify) {
        size_t ok = 0, fail = 0; uint64_t bytes = 0;
        std::vector<uint8_t> buf;
        for (size_t i = 0; i < arc.size(); ++i) {
            if (arc.read(i, buf, &err) && buf.size() == arc.entries()[i].original_size) { ++ok; bytes += buf.size(); }
            else { ++fail; std::cout << "EVB_READ_FAIL " << arc.entries()[i].name << " reason=" << err << "\n"; }
        }
        std::cout << "EVB_READ_ALL entries=" << arc.size() << " ok=" << ok << " fail=" << fail << " bytes=" << bytes << "\n";
    }
    if (encoding_audit) {
        std::map<std::string, size_t> tally;
        std::map<std::string, size_t> ext_tally;
        std::vector<uint8_t> buf;
        for (size_t i = 0; i < arc.size(); ++i) {
            if (!arc.read(i, buf, &err)) { tally["read-failed"]++; continue; }
            // 严格文本判定：必须先做严格编码检测（含 UTF-16LE/BE BOM → NUL 字节是文本的正常一部分），
            // 能严格解码且解码结果不含不允许的控制字符才算文本；否则计为 binary。
            vgemu::TextEncoding te = vgemu::detect_text_encoding_strict(buf.data(), buf.size(), vgemu::TextEncoding::Unknown, nullptr);
            std::string decoded;
            bool text = te != vgemu::TextEncoding::Unknown && vgemu::decode_text_strict(buf.data(), buf.size(), te, decoded, nullptr);
            if (text) {
                for (unsigned char c : decoded) {
                    if (c < 0x20 && c != '\n' && c != '\r' && c != '\t' && c != '\f' && c != '\b') { text = false; break; }
                }
            }
            if (!text) { tally["binary"]++; continue; }
            const char* ename = vgemu::text_encoding_name(te);
            tally[ename]++;
            std::string ext = "(none)";
            size_t dot = arc.entries()[i].name.rfind('.');
            size_t slash = arc.entries()[i].name.rfind('/');
            if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
                ext = arc.entries()[i].name.substr(dot + 1);
                for (auto& c : ext) c = (char)std::tolower((unsigned char)c);
            }
            ext_tally[ext + " => " + ename]++;
            std::cout << "EVB_TEXT " << arc.entries()[i].name << " encoding=" << ename << " bytes=" << buf.size()
                      << " chars=" << decoded.size() << "\n";
        }
        for (const auto& kv : tally) std::cout << "EVB_ENCODING " << kv.first << " files=" << kv.second << "\n";
        for (const auto& kv : ext_tally) std::cout << "EVB_ENCODING_BY_EXT " << kv.first << " files=" << kv.second << "\n";
    }
    return 0;
}

}  // namespace

int run_main(int argc, char** argv) {
    if (argc == 2 && std::string(argv[1]) == "--self-test") return self_test();
    vgemu::OverlaySource overlay;
    std::vector<std::string> reads;
    std::string report_path;
    std::string text_report_path;
    std::string config_root;
    std::string decode_file;
    bool wiring_audit = false;
    std::string src_dir_override;
    bool read_all_winners = false;
    bool saw_layer = false;
    std::vector<std::string> read_all_layers;
    std::vector<std::string> enc_audit_layers;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--dir" && i + 3 < argc) {
            int priority = 0;
            if (!parse_int(argv[i + 2], priority)) { std::cerr << "invalid directory priority\n"; return 2; }
            std::string err;
            if (!overlay.add_directory(argv[i + 1], argv[i + 3], priority, &err)) { std::cerr << err << "\n"; return 2; }
            saw_layer = true;
            i += 3;
        } else if (arg == "--xp3" && i + 3 < argc) {
            int priority = 0;
            if (!parse_int(argv[i + 2], priority)) { std::cerr << "invalid XP3 priority\n"; return 2; }
            std::string err;
            if (!register_xp3(overlay, argv[i + 1], priority, argv[i + 3], err)) { std::cerr << err << "\n"; return 2; }
            saw_layer = true;
            i += 3;
        } else if (arg == "--xp3-prefix" && i + 4 < argc) {
            int priority = 0;
            if (!parse_int(argv[i + 2], priority)) { std::cerr << "invalid XP3 priority\n"; return 2; }
            std::string err;
            if (!register_xp3(overlay, argv[i + 1], priority, argv[i + 4], err, argv[i + 3])) { std::cerr << err << "\n"; return 2; }
            saw_layer = true;
            i += 4;
        } else if (arg == "--pfs" && i + 3 < argc) {
            int priority = 0;
            if (!parse_int(argv[i + 2], priority)) { std::cerr << "invalid PFS priority\n"; return 2; }
            std::string err;
            if (!register_pfs(overlay, argv[i + 1], priority, argv[i + 3], err)) { std::cerr << err << "\n"; return 2; }
            saw_layer = true;
            i += 3;
        } else if (arg == "--evb") {
            // 兼容两种形式：--evb NAME PRIORITY FILE（注册 EVB 层）与 --evb FILE（探针）
            int priority = 0;
            if (i + 3 < argc && parse_int(argv[i + 2], priority)) {
                std::string err;
                if (!register_evb(overlay, argv[i + 1], priority, argv[i + 3], err)) { std::cerr << "EVB layer failed: " << err << "\n"; return 2; }
                saw_layer = true;
                i += 3;
            } else if (i + 1 < argc) {
                const std::string path = argv[++i];
                bool found = false;
                if (!detect_evb(path, found)) { std::cerr << "cannot read EVB candidate\n"; return 2; }
                if (!found) {
                    std::cout << "EVB_MARKER=not-found\nEVB_STATUS=not-evb\n";
                    return 1;
                }
                vgemu::EvbArchive arc;
                std::string err;
                if (arc.open(path, &err)) {
                    std::cout << "EVB_MARKER=present\nEVB_STATUS=parsed entries=" << arc.size()
                              << " magic_offset=" << arc.info().magic_offset
                              << " data_start=" << arc.info().data_start << " data_end=" << arc.info().data_end
                              << " truncated=" << (arc.info().tree_truncated ? 1 : 0) << "\n";
                    if (!arc.info().tree_note.empty()) std::cout << "EVB_NOTE " << arc.info().tree_note << "\n";
                    return 0;
                }
                std::cout << "EVB_MARKER=present\nEVB_STATUS=parse-failed reason=" << err << "\n";
                return 3;
            } else {
                std::cerr << "--evb needs FILE or NAME PRIORITY FILE\n";
                return 2;
            }
        } else if (arg == "--evb-list" && i + 1 < argc) {
            const std::string path = argv[++i];
            bool enc = false, verify = false;
            while (i + 1 < argc) {
                std::string nxt = argv[i + 1];
                if (nxt == "--encoding-audit") { enc = true; ++i; }
                else if (nxt == "--verify") { verify = true; ++i; }
                else break;
            }
            return evb_list(path, enc, verify);
        } else if (arg == "--probe" && i + 1 < argc) {
            const std::string path = argv[++i];
            std::cout << "PROBE file=" << path << " kind=" << vgemu::chihanapack_probe(path) << "\n";
            vgemu::EvbArchive arc;
            std::string err;
            if (arc.open(path, &err))
                std::cout << "PROBE_EVB entries=" << arc.size() << " magic_offset=" << arc.info().magic_offset
                          << " note=" << arc.info().tree_note << "\n";
            else
                std::cout << "PROBE_EVB none reason=" << err << "\n";
            return 0;
        } else if (arg == "--config" && i + 1 < argc) {
            config_root = argv[++i];
        } else if (arg == "--decode-file" && i + 1 < argc) {
            decode_file = argv[++i];
        } else if (arg == "--wiring-audit") {
            wiring_audit = true;
        } else if (arg == "--src-dir" && i + 1 < argc) {
            src_dir_override = argv[++i];
        } else if (arg == "--chs") {
            // --chs NAME PRIORITY [--chs-view VIEW] FILE
            if (i + 3 >= argc) { std::cerr << "--chs needs NAME PRIORITY FILE\n"; return 2; }
            std::string name = argv[++i];
            int priority = 0;
            if (!parse_int(argv[++i], priority)) { std::cerr << "invalid chs priority\n"; return 2; }
            std::string view;
            if (i + 2 < argc && std::string(argv[i + 1]) == "--chs-view") { view = argv[i + 2]; i += 2; }
            std::string err;
            if (!register_chs(overlay, name, priority, view, argv[++i], err)) { std::cerr << "CHSPACK layer failed: " << err << "\n"; return 2; }
            saw_layer = true;
        } else if (arg == "--read-all-winners") {
            read_all_winners = true;
        } else if (arg == "--read-all-layers" && i + 1 < argc) {
            for (auto& n : split_names(argv[++i])) read_all_layers.push_back(n);
            read_all_winners = true;
        } else if (arg == "--audit-encoding-layers" && i + 1 < argc) {
            for (auto& n : split_names(argv[++i])) enc_audit_layers.push_back(n);
        } else if (arg == "--read" && i + 1 < argc) {
            reads.emplace_back(argv[++i]);
        } else if (arg == "--report" && i + 1 < argc) {
            report_path = argv[++i];
        } else if (arg == "--text-report" && i + 1 < argc) {
            text_report_path = argv[++i];
        } else {
            std::cerr << "Usage: harness_patch --self-test | [--dir|--xp3|--pfs|--evb NAME PRIORITY PATH | --chs NAME PRIORITY [--chs-view V] PATH]... [--read PATH]... [--read-all-winners] [--report FILE] [--text-report FILE] | --evb-list FILE [--encoding-audit] | --evb FILE | --probe FILE | --config GAME_ROOT | --decode-file FILE [--config GAME_ROOT] | --wiring-audit [--src-dir CORE_DIR]\n";
            return 2;
        }
    }
    // ---- 模式：--wiring-audit（只读静态扫描引擎接线；不构建 overlay 层）----
    if (wiring_audit) {
        std::string core_dir = src_dir_override.empty() ? locate_core_dir() : src_dir_override;
        if (core_dir.empty()) { std::cerr << "cannot locate core dir (use --src-dir CORE_DIR)\n"; return 2; }
        auto scans = scan_all_wiring(core_dir);
        print_wiring_report(scans, std::cout);
        return 0;
    }
    // ---- 模式：--decode-file / --config（不构建 overlay 层）----
    if (!decode_file.empty() || !config_root.empty()) {
        vgemu::VgemuConfig cfg;
        {
            // 每次实时读取 vgemu_config.json + 进程环境 VGEMU_TEXT_ENCODING / VGEMU_FONT_FILE（最低优先级）
            bool ok = vgemu::load_vgemu_config(config_root, cfg);
            if (!config_root.empty() || !cfg.notes.empty()) {
                std::cout << "CONFIG path=" << cfg.path << " present=" << (cfg.present ? 1 : 0) << " valid=" << (cfg.valid ? 1 : 0)
                          << " encoding=" << (cfg.text.has_encoding ? cfg.text.encoding_name : std::string("auto"))
                          << " encoding_source=" << cfg.text.encoding_source
                          << " font_file=" << (cfg.text.has_font_file ? cfg.text.font_file : std::string())
                          << " font_source=" << cfg.text.font_source
                          << " font_path=" << cfg.text.font_path << "\n";
                for (const auto& note : cfg.notes) std::cout << "CONFIG_NOTE " << note << "\n";
            }
            if (!ok || !cfg.valid) { std::cout << "CONFIG_ERROR " << cfg.error << "\n"; return 3; }
        }
        if (!decode_file.empty()) {
            std::vector<uint8_t> data;
            if (!vgemu::read_file_utf8(decode_file, data)) { std::cerr << "cannot read decode-file: " << decode_file << "\n"; return 2; }
            std::string text, derr;
            vgemu::TextEncoding used = vgemu::TextEncoding::Unknown;
            if (!vgemu::game_config_decode_text(cfg, data.data(), data.size(), text, &used, &derr)) {
                std::cout << "DECODE_FAIL file=" << decode_file << " reason=" << derr << "\n";
                return 3;
            }
            std::string preview;
            for (size_t k = 0; k < text.size() && preview.size() < 160; ++k) {
                unsigned char c = (unsigned char)text[k];
                if (c == '\n' || c == '\r' || c == '\t') preview.push_back(' ');
                else if (c < 0x20) preview.push_back('?');
                else preview.push_back((char)c);
            }
            std::cout << "DECODE_OK file=" << decode_file << " encoding=" << vgemu::text_encoding_canonical_name(used)
                      << " bytes_in=" << data.size() << " bytes_out=" << text.size() << "\nDECODE_PREVIEW " << preview << "\n";
        }
        if (decode_file.empty()) return 0;
        return 0;
    }
    if (!saw_layer && reads.empty() && !read_all_winners) {
        std::cerr << "no layers specified\n";
        return 2;
    }
    std::ostringstream prefix;
    for (const auto& rel : reads) {
        std::vector<uint8_t> data;
        vgemu::OverlayReadProvenance p;
        std::string err;
        if (overlay.read_file(rel, data, &p, &err))
            prefix << "READ_OK path=" << rel << " layer=" << p.layer << " priority=" << p.priority << " bytes=" << data.size() << "\n";
        else prefix << "READ_FAIL path=" << rel << " reason=" << err << "\n";
    }
    if (read_all_winners) {
        size_t winners = 0, ok = 0, fail = 0, skipped = 0;
        uint64_t total = 0;
        std::set<std::string> scope(read_all_layers.begin(), read_all_layers.end());
        auto before = overlay.audit();
        for (const auto& l : before) {
            for (const auto& e : l.detail) {
                if (!e.winner) continue;
                if (!scope.empty() && scope.count(l.name) == 0) { ++skipped; continue; }
                ++winners;
                std::vector<uint8_t> data;
                std::string err;
                if (overlay.read_file(e.path, data, nullptr, &err)) {
                    ++ok;
                    total += data.size();
                } else {
                    ++fail;
                    prefix << "READ_FAIL path=" << e.path << " reason=" << err << "\n";
                }
            }
        }
        if (!scope.empty()) prefix << "READ_ALL_SCOPE layers=" << join_names(read_all_layers) << " skipped_winners=" << skipped << "\n";
        prefix << "READ_ALL winners=" << winners << " ok=" << ok << " fail=" << fail << " bytes=" << total << "\n";
    }
    if (!enc_audit_layers.empty()) {
        // 严格编码审计（仅指定层的 winners 中文本类扩展名条目）：读取并严格检测/解码，输出 ENC_AUDIT 行。
        static const char* kTextExts[] = {"ks", "tjs", "txt", "csv", "ini", "asd", "lua", "json", "xml", "cfg", "toml", "s", "ams", "cnf", "ks.scn"};
        auto is_text_ext = [](const std::string& path) {
            size_t slash = path.find_last_of("/\\");
            std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
            std::string low = name;
            for (auto& c : low) c = (char)std::tolower((unsigned char)c);
            size_t dot = low.rfind('.');
            if (dot == std::string::npos || dot + 1 >= low.size()) return false;
            std::string ext = low.substr(dot + 1);
            for (const char* t : kTextExts) if (ext == t) return true;
            if (low.size() >= 7 && low.compare(low.size() - 7, 7, ".ks.scn") == 0) return true;
            return false;
        };
        std::set<std::string> scope(enc_audit_layers.begin(), enc_audit_layers.end());
        auto before = overlay.audit();
        for (const auto& l : before) {
            if (scope.count(l.name) == 0) continue;
            std::map<std::string, std::pair<size_t, uint64_t>> tally;  // encoding -> files, bytes
            size_t text_files = 0, read_fails = 0, non_text = 0;
            for (const auto& e : l.detail) {
                if (!e.winner) continue;
                if (!is_text_ext(e.path)) { ++non_text; continue; }
                std::vector<uint8_t> data;
                std::string err;
                if (!overlay.read_file(e.path, data, nullptr, &err)) {
                    ++read_fails;
                    prefix << "ENC_AUDIT_READ_FAIL layer=" << l.name << " path=" << e.path << " reason=" << err << "\n";
                    continue;
                }
                vgemu::TextEncoding te = vgemu::detect_text_encoding_strict(data.data(), data.size(), vgemu::TextEncoding::Unknown, nullptr);
                std::string decoded;
                bool text = te != vgemu::TextEncoding::Unknown && vgemu::decode_text_strict(data.data(), data.size(), te, decoded, nullptr);
                if (text) {
                    for (unsigned char c : decoded) {
                        if (c < 0x20 && c != '\n' && c != '\r' && c != '\t' && c != '\f' && c != '\b') { text = false; break; }
                    }
                }
                std::string key = text ? vgemu::text_encoding_name(te) : "binary-or-unknown";
                tally[key].first += 1;
                tally[key].second += data.size();
                if (text) ++text_files;
            }
            for (const auto& kv : tally)
                prefix << "ENC_AUDIT layer=" << l.name << " encoding=" << kv.first << " files=" << kv.second.first
                       << " bytes=" << kv.second.second << "\n";
            prefix << "ENC_AUDIT_TOTAL layer=" << l.name << " text_files=" << text_files << " non_text_skipped=" << non_text
                   << " read_fails=" << read_fails << " winners=" << l.detail.size() << "\n";
        }
    }
    std::string report = prefix.str() + overlay.audit_text();
    if (!text_report_path.empty()) {
        if (!vgemu::write_file_utf8(text_report_path, report.data(), report.size())) { std::cerr << "cannot write text report\n"; return 4; }
    } else {
        std::cout << report;
    }
    if (!report_path.empty()) {
        const std::string json = overlay.audit_json();
        if (!vgemu::write_file_utf8(report_path, json.data(), json.size())) { std::cerr << "cannot write report\n"; return 4; }
    }
    return 0;
}

#ifdef _WIN32
int wmain(int argc, wchar_t** wargv) {
    std::vector<std::string> storage;
    std::vector<char*> argv;
    storage.reserve((size_t)argc);
    argv.reserve((size_t)argc);
    for (int i = 0; i < argc; ++i) storage.push_back(arg_utf8(wargv[i]));
    for (auto& s : storage) argv.push_back(s.data());
    return run_main(argc, argv.data());
}
#else
int main(int argc, char** argv) { return run_main(argc, argv); }
#endif
