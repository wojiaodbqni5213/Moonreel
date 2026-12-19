// Overlay VFS inspection / coverage CLI and deterministic self-test.
// Usage: harness_patch --self-test
//        harness_patch --dir NAME PRIORITY PATH [--xp3 NAME PRIORITY FILE] [--read VIRTUAL_PATH]...
//        harness_patch --evb FILE (reports container detection only; does not extract)
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "vgemu/fsutil.h"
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

bool register_xp3(vgemu::OverlaySource& overlay, const std::string& name, int priority,
                  const std::string& path, std::string& err) {
    auto archive = std::make_shared<vgemu::Xp3Archive>();
    if (!archive->open(path, &err)) return false;
    std::vector<vgemu::OverlayEntry> entries;
    entries.reserve(archive->entries().size());
    for (size_t i = 0; i < archive->entries().size(); ++i) {
        const auto& source = archive->entries()[i];
        vgemu::OverlayEntry entry;
        entry.path = source.name;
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

int self_test() {
    using namespace vgemu;
    const std::string root = "G:/VGEmuTmp/build_patch4/selftest";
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
    std::cout << "SELF_TEST=PASS\n" << overlay.audit_text();
    return 0;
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

bool detect_evb(const std::string& path, bool& found) {
    auto scan = [&](const std::string& candidate) {
        std::vector<uint8_t> bytes;
        if (!vgemu::read_file_utf8(candidate, bytes)) return false;
        for (size_t i = 0; i + 4 <= bytes.size(); ++i) {
            if (bytes[i] == 'E' && bytes[i + 1] == 'V' && bytes[i + 2] == 'B' && bytes[i + 3] == 0) return true;
        }
        return false;
    };
    found = scan(path);
    if (found) return true;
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

} // namespace

int run_main(int argc, char** argv) {
    if (argc == 2 && std::string(argv[1]) == "--self-test") return self_test();
    vgemu::OverlaySource overlay;
    std::vector<std::string> reads;
    std::string report_path;
    std::string text_report_path;
    bool read_all_winners = false;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--dir" && i + 3 < argc) {
            int priority = 0;
            if (!parse_int(argv[i + 2], priority)) { std::cerr << "invalid directory priority\n"; return 2; }
            std::string err;
            if (!overlay.add_directory(argv[i + 1], argv[i + 3], priority, &err)) { std::cerr << err << "\n"; return 2; }
            i += 3;
        } else if (arg == "--xp3" && i + 3 < argc) {
            int priority = 0;
            if (!parse_int(argv[i + 2], priority)) { std::cerr << "invalid XP3 priority\n"; return 2; }
            std::string err;
            if (!register_xp3(overlay, argv[i + 1], priority, argv[i + 3], err)) { std::cerr << err << "\n"; return 2; }
            i += 3;
        } else if (arg == "--pfs" && i + 3 < argc) {
            int priority = 0;
            if (!parse_int(argv[i + 2], priority)) { std::cerr << "invalid PFS priority\n"; return 2; }
            std::string err;
            if (!register_pfs(overlay, argv[i + 1], priority, argv[i + 3], err)) { std::cerr << err << "\n"; return 2; }
            i += 3;
        } else if (arg == "--read-all-winners") {
            read_all_winners = true;
        } else if (arg == "--read" && i + 1 < argc) {
            reads.emplace_back(argv[++i]);
        } else if (arg == "--report" && i + 1 < argc) {
            report_path = argv[++i];
        } else if (arg == "--text-report" && i + 1 < argc) {
            text_report_path = argv[++i];
        } else if (arg == "--evb" && i + 1 < argc) {
            bool found = false;
            if (!detect_evb(argv[++i], found)) { std::cerr << "cannot read EVB candidate\n"; return 2; }
            std::cout << "EVB_MARKER=" << (found ? "present" : "not-found")
                      << "\nEVB_STATUS=detected-only; format parser not implemented\n";
            return found ? 3 : 1;
        } else {
            std::cerr << "Usage: harness_patch --self-test | (--dir|--xp3|--pfs) NAME PRIORITY PATH ... [--read PATH]... [--read-all-winners] [--report FILE] [--text-report FILE]\n";
            return 2;
        }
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
        size_t winners = 0, ok = 0, fail = 0;
        uint64_t total = 0;
        auto before = overlay.audit();
        for (const auto& l : before) {
            for (const auto& e : l.detail) {
                if (!e.winner) continue;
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
        prefix << "READ_ALL winners=" << winners << " ok=" << ok << " fail=" << fail << " bytes=" << total << "\n";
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
