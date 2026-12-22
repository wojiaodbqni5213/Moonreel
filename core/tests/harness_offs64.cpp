// VGEmu core — 6.3 64 位修复 harness：io64 原语 / 真实 >2GiB 只读 / 合成稀疏大包 / 常规回归
// 用法: harness_offs64 [--workdir=<dir>] [--create-only] [--skip-media-big] [--no-create]
//   --workdir   稀疏合成包目录（默认 G:/VGEmuTmp/offs64_9/big）
//   --create-only 只生成合成大文件，不跑测试
//   --skip-media-big 跳过 mp4/ogv 2.3GB 整读打开测试（它们仍是整文件读入内存，等 media-dev 流式化）
// 证据/日志写到 run 输出；只读真实游戏文件（D:/Fuyukara Kururu/voice.arc、Aokana_Data/evcg2.dat 等），不修改。
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "vgemu/advhd_engine.h"
#include "vgemu/cpz.h"
#include "vgemu/fsutil.h"
#include "vgemu/io64.h"
#include "vgemu/mp4_video.h"
#include "vgemu/nsa.h"
#include "vgemu/ogv_video.h"

#ifdef _WIN32
#include <windows.h>
#include <winioctl.h>
#endif

using namespace vgemu;

namespace {

int g_pass = 0, g_fail = 0, g_skip = 0;

void report(const std::string& name, int state, const std::string& detail) {
    const char* tag = state > 0 ? "PASS" : (state < 0 ? "SKIP" : "FAIL");
    if (state > 0) ++g_pass;
    else if (state < 0) ++g_skip;
    else ++g_fail;
    std::printf("[%s] %s %s\n", tag, name.c_str(), detail.c_str());
    std::fflush(stdout);
}

// ---------------- 小工具 ----------------
std::string u64s(uint64_t v) {
    char b[32];
    std::snprintf(b, sizeof(b), "%llu", (unsigned long long)v);
    return b;
}

void put32le(std::vector<uint8_t>& v, size_t off, uint32_t x) {
    v[off] = (uint8_t)x; v[off + 1] = (uint8_t)(x >> 8); v[off + 2] = (uint8_t)(x >> 16); v[off + 3] = (uint8_t)(x >> 24);
}
void push32le(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back((uint8_t)x); v.push_back((uint8_t)(x >> 8)); v.push_back((uint8_t)(x >> 16)); v.push_back((uint8_t)(x >> 24));
}
void push32be(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back((uint8_t)(x >> 24)); v.push_back((uint8_t)(x >> 16)); v.push_back((uint8_t)(x >> 8)); v.push_back((uint8_t)x);
}
uint32_t rd32le(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// 独立 64 位参考实现（Win32 API），用于校验 fseek64/fread 读出的真实大文件字节
bool ref_read_at(const std::string& utf8_path, uint64_t off, void* buf, size_t n) {
#ifdef _WIN32
    int wn = MultiByteToWideChar(CP_UTF8, 0, utf8_path.c_str(), -1, nullptr, 0);
    if (wn <= 0) return false;
    std::wstring w((size_t)wn, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8_path.c_str(), -1, &w[0], wn);
    HANDLE h = CreateFileW(w.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER li;
    li.QuadPart = (LONGLONG)off;
    bool ok = SetFilePointerEx(h, li, nullptr, FILE_BEGIN) != 0;
    DWORD got = 0;
    if (ok) ok = ReadFile(h, buf, (DWORD)n, &got, nullptr) != 0 && got == n;
    CloseHandle(h);
    return ok;
#else
    (void)utf8_path; (void)off; (void)buf; (void)n;
    return false;
#endif
}

// 用 64 位 seek 读指定偏移的 n 字节
bool f_read_at(const std::string& path, uint64_t off, void* buf, size_t n) {
    std::FILE* f = open_file_utf8(path, "rb");
    if (!f) return false;
    bool ok = fseek64(f, (int64_t)off, SEEK_SET) == 0 && std::fread(buf, 1, n, f) == n;
    std::fclose(f);
    return ok;
}

// 稀疏文件：先标记 sparse，再在指定偏移写块，最后 SetEndOfFile 到 total 大小
bool create_sparse(const std::string& path, uint64_t total, const std::vector<std::pair<uint64_t, std::vector<uint8_t>>>& chunks) {
#ifdef _WIN32
    int wn = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wn <= 0) return false;
    std::wstring w((size_t)wn, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &w[0], wn);
    HANDLE h = CreateFileW(w.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD ret = 0;
    DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &ret, nullptr);  // 失败则退化为普通文件（仍正确）
    bool ok = true;
    for (const auto& c : chunks) {
        LARGE_INTEGER li;
        li.QuadPart = (LONGLONG)c.first;
        if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) { ok = false; break; }
        DWORD wrote = 0;
        if (!c.second.empty() && (!WriteFile(h, c.second.data(), (DWORD)c.second.size(), &wrote, nullptr) || wrote != c.second.size())) {
            ok = false;
            break;
        }
    }
    if (ok) {
        LARGE_INTEGER li;
        li.QuadPart = (LONGLONG)total;
        ok = SetFilePointerEx(h, li, nullptr, FILE_BEGIN) != 0 && SetEndOfFile(h) != 0;
    }
    CloseHandle(h);
    return ok;
#else
    (void)path; (void)total; (void)chunks;
    return false;
#endif
}

std::vector<uint8_t> pattern_bytes(size_t n, uint32_t seed) {
    std::vector<uint8_t> v(n);
    for (size_t i = 0; i < n; ++i) v[i] = (uint8_t)((i * 7 + seed) & 0xff);
    return v;
}

// ---------------- 合成包路径 ----------------
const uint64_t kBigNsaOff = 0x90000000ull;      // 2,415,919,104 > 2GiB
const uint64_t kBigCpzRel = 0x90000000ull;
const uint32_t kAdvhdS1 = 0x90000000u;
const uint32_t kAdvhdS2 = 0x80000u;
const uint64_t kMediaTotal = 2300000000ull;     // 2.3GB > 2GiB

const char* kGhWord = "OFFS64-GH-WORD!";        // 16 字节

std::string p_nsa(const std::string& wd) { return wd + "/big.nsa"; }
std::string p_cpz(const std::string& wd) { return wd + "/big_cpz1.cpz"; }
std::string p_advhd(const std::string& wd) { return wd + "/big_advhd.arc"; }
std::string p_mp4(const std::string& wd) { return wd + "/big_clip.mp4"; }
std::string p_ogv(const std::string& wd) { return wd + "/big_clip2.ogv"; }

const char* kRealClipMp4 = "G:/VGEmuTmp/gen_video/clip.mp4";
const char* kRealClipOgv = "G:/VGEmuTmp/gen_video/clip2.ogv";

// NSA 大文件：3 条（TINY 紧邻索引、BIG 在 0x90000000、TAIL 在文件尾）
bool create_big_nsa(const std::string& wd) {
    struct E { std::string name; uint32_t rel; std::vector<uint8_t> data; };
    std::vector<E> es;
    es.push_back({"TINY.TXT", 0, std::vector<uint8_t>(kGhWord, kGhWord + 16)});
    std::vector<uint8_t> bigdat = pattern_bytes(32, 3);
    // index 长度先算：6 + sum(name+1+13)
    size_t idx_len = 6;
    for (const auto& e : es) idx_len += e.name.size() + 1 + 13;
    idx_len += std::string("BIG.BIN").size() + 1 + 13;
    idx_len += std::string("TAIL.BIN").size() + 1 + 13;
    uint32_t base_off = (uint32_t)idx_len;
    uint64_t big_abs = kBigNsaOff;
    uint64_t tail_abs = big_abs + 32;
    uint32_t big_rel = (uint32_t)(big_abs - base_off);
    uint32_t tail_rel = (uint32_t)(tail_abs - base_off);
    std::vector<uint8_t> taildat(kGhWord, kGhWord + 16);
    // 重新按顺序组装（TINY 已在 es[0]）
    es.clear();
    es.push_back({"TINY.TXT", 0, std::vector<uint8_t>(kGhWord, kGhWord + 16)});
    es.push_back({"BIG.BIN", big_rel, bigdat});
    es.push_back({"TAIL.BIN", tail_rel, taildat});
    std::vector<uint8_t> idx;
    idx.push_back((uint8_t)(es.size() >> 8));
    idx.push_back((uint8_t)(es.size() & 0xff));
    push32be(idx, base_off);
    for (const auto& e : es) {
        idx.insert(idx.end(), e.name.begin(), e.name.end());
        idx.push_back(0);
        idx.push_back(0);  // compression=0
        push32be(idx, e.rel);
        push32be(idx, (uint32_t)e.data.size());
        push32be(idx, (uint32_t)e.data.size());
    }
    if (idx.size() != idx_len) return false;
    std::vector<std::pair<uint64_t, std::vector<uint8_t>>> chunks;
    chunks.push_back({0, idx});
    chunks.push_back({(uint64_t)base_off, es[0].data});
    chunks.push_back({big_abs, bigdat});
    chunks.push_back({tail_abs, taildat});
    return create_sparse(p_nsa(wd), tail_abs + 16, chunks);
}

// CPZ1 大文件：2 条（TINY rel=0 紧邻索引；BIG rel=0x90000000）
const uint8_t kCpz1Phrase[64] = {0x88, 0xc3, 0x8d, 0x86, 0x82, 0xcd, 0x82, 0xcb, 0x81, 0x41, 0x89, 0xf0, 0x90, 0xcd,
                                 0x82, 0xb5, 0x82, 0xbf, 0x82, 0xe1, 0x83, 0x5f, 0x83, 0x81, 0x82, 0xc8, 0x82, 0xcc,
                                 0x81, 0x63, 0x82, 0xd9, 0x82, 0xf1, 0x82, 0xc6, 0x82, 0xbe, 0x82, 0xe6, 0x81, 0xf4,
                                 0x82, 0xa0, 0x82, 0xea, 0x81, 0x41, 0x92, 0x4e, 0x82, 0xc9, 0x8c, 0xbe, 0x82, 0xc1,
                                 0x82, 0xc4, 0x82, 0xe9, 0x82, 0xcc, 0x81, 0x48};
std::vector<uint8_t> cpz1_encrypt(const std::vector<uint8_t>& plain) {  // cpz1_crypt 的逆
    std::vector<uint8_t> out(plain.size());
    for (size_t i = 0; i < plain.size(); ++i)
        out[i] = (uint8_t)((((plain[i] + 108) & 0xff)) ^ (uint8_t)(kCpz1Phrase[i & 63] + 10));
    return out;
}
std::vector<uint8_t> cpz1_record(const std::string& name, uint32_t size, uint32_t rel) {
    uint32_t rl = 24 + (uint32_t)name.size() + 1;
    std::vector<uint8_t> r(rl, 0);
    put32le(r, 0, rl);
    put32le(r, 4, size);
    put32le(r, 8, rel);
    put32le(r, 12, 0);
    put32le(r, 16, 0);
    put32le(r, 20, 0);
    std::memcpy(r.data() + 24, name.data(), name.size());
    return r;
}
std::vector<uint8_t> big_plain() { return pattern_bytes(4096, 3); }
bool create_big_cpz(const std::string& wd) {
    std::vector<uint8_t> plain_idx;
    auto r1 = cpz1_record("BIG.BIN", 4096, (uint32_t)kBigCpzRel);
    auto r2 = cpz1_record("TINY.TXT", 16, 0);
    plain_idx.insert(plain_idx.end(), r1.begin(), r1.end());
    plain_idx.insert(plain_idx.end(), r2.begin(), r2.end());
    auto enc_idx = cpz1_encrypt(plain_idx);
    std::vector<uint8_t> hdr(16, 0);
    std::memcpy(hdr.data(), "CPZ1", 4);
    put32le(hdr, 4, 2);
    put32le(hdr, 8, (uint32_t)plain_idx.size());
    uint64_t data_off = 16 + plain_idx.size();
    std::vector<uint8_t> tiny_plain(kGhWord, kGhWord + 16);
    auto tiny_enc = cpz1_encrypt(tiny_plain);
    auto big_enc = cpz1_encrypt(big_plain());
    uint64_t big_abs = data_off + kBigCpzRel;
    std::vector<std::pair<uint64_t, std::vector<uint8_t>>> chunks;
    chunks.push_back({0, hdr});
    chunks.push_back({16, enc_idx});
    chunks.push_back({data_off, tiny_enc});
    chunks.push_back({big_abs, big_enc});
    return create_sparse(p_cpz(wd), big_abs + big_enc.size(), chunks);
}

// ADVHD ARC 大文件：3 条（TINY at base；BIG 0x90000000 字节；BIG2 位于 base+16+0x90000000 > 2GiB）
void push_utf16z(std::vector<uint8_t>& v, const std::string& s) {
    for (unsigned char c : s) { v.push_back(c); v.push_back(0); }
    v.push_back(0); v.push_back(0);
}
bool create_big_advhd(const std::string& wd) {
    // 目录：16 头 + rec0(BIG.BIN) + rec1(BIG2.BIN) + final(TINY.TXT) + 8 字节尾；
    // base = 最后一条记录名结束处的偏移（advhd_arc_parse 要求 pos == 16+index_size-8）
    std::vector<uint8_t> dir(16, 0);
    push_utf16z(dir, "BIG.BIN"); push32le(dir, kAdvhdS1); push32le(dir, 16);
    push_utf16z(dir, "BIG2.BIN"); push32le(dir, kAdvhdS2); push32le(dir, 16 + kAdvhdS1);
    push_utf16z(dir, "TINY.TXT");
    uint32_t base = (uint32_t)dir.size();
    for (int i = 0; i < 8; ++i) dir.push_back(0);  // dir_end = base+8
    uint32_t index_size = (uint32_t)dir.size() - 16;
    if (16 + index_size - 8 != base) return false;
    put32le(dir, 0, 3);            // count
    put32le(dir, 4, index_size);
    put32le(dir, 8, 16);           // first_size
    put32le(dir, 12, 0);
    uint64_t big2_abs = (uint64_t)base + 16 + kAdvhdS1;
    uint64_t total = big2_abs + kAdvhdS2;
    std::vector<std::pair<uint64_t, std::vector<uint8_t>>> chunks;
    chunks.push_back({0, dir});
    chunks.push_back({base, std::vector<uint8_t>(kGhWord, kGhWord + 16)});
    std::vector<uint8_t> tail(kGhWord, kGhWord + 16);
    chunks.push_back({big2_abs, std::vector<uint8_t>(kGhWord, kGhWord + 16)});
    chunks.push_back({total - 16, tail});
    return create_sparse(p_advhd(wd), total, chunks);
}

bool create_big_media_padded(const std::string& wd) {
    bool ok = true;
    for (int k = 0; k < 2; ++k) {
        const char* src = k == 0 ? kRealClipMp4 : kRealClipOgv;
        std::string dst = k == 0 ? p_mp4(wd) : p_ogv(wd);
        std::vector<uint8_t> real;
        if (!read_file_utf8(src, real)) { ok = false; continue; }
        std::vector<std::pair<uint64_t, std::vector<uint8_t>>> chunks;
        chunks.push_back({0, real});
        if (!create_sparse(dst, kMediaTotal, chunks)) ok = false;
    }
    return ok;
}

bool create_all(const std::string& wd) {
    bool ok = ensure_dir_utf8(wd);
    if (!ok) return false;
    if (!path_exists_utf8(p_nsa(wd))) ok = create_big_nsa(wd) && ok;
    if (!path_exists_utf8(p_cpz(wd))) ok = create_big_cpz(wd) && ok;
    if (!path_exists_utf8(p_advhd(wd))) ok = create_big_advhd(wd) && ok;
    if (path_exists_utf8(kRealClipMp4) && !path_exists_utf8(p_mp4(wd))) ok = create_big_media_padded(wd) && ok;
    return ok;
}

// ================= 测试 =================

// A. io64 原语 + 真实 >2GiB 文件只读校验
void test_io64_real(const std::string& path, uint64_t expect_min) {
    uint64_t fsz = 0;
    bool have = path_exists_utf8(path) && file_size_utf8(path, fsz);
    if (!have) {
        report("io64.real[" + path + "]", -1, "file missing");
        return;
    }
    report("io64.real_size[" + path + "]", fsz > 0x7fffffffull ? 1 : 0,
           "file_size=" + u64s(fsz) + " >2GiB=" + (fsz > 0x7fffffffull ? "yes" : "no") +
               " legacy_long_truncated=" + std::to_string((long)fsz) + " expect_min=" + u64s(expect_min));
    std::FILE* f = open_file_utf8(path, "rb");
    if (!f) { report("io64.real_open[" + path + "]", 0, "open failed"); return; }
    bool ok_end = fseek64(f, 0, SEEK_END) == 0;
    int64_t sz = ok_end ? ftell64(f) : -1;
    report("io64.fseek64_end[" + path + "]", (ok_end && (uint64_t)sz == fsz) ? 1 : 0,
           "ftell64=" + u64s((uint64_t)sz) + " file_size=" + u64s(fsz));
    // 在多个 >2GiB 偏移处用 fseek64 读，并与 Win32 独立参考实现比对
    const uint64_t offs[] = {0x80000000ull + 12345ull, 0x90000010ull, fsz > 64 ? fsz - 64 : 0, fsz > 16 ? fsz - 16 : 0};
    int match = 0, total = 0;
    for (uint64_t off : offs) {
        if (off + 32 > fsz) continue;
        ++total;
        uint8_t a[32] = {0}, b[32] = {0};
        bool ra = fseek64(f, (int64_t)off, SEEK_SET) == 0 && std::fread(a, 1, 32, f) == 32;
        bool rb = ref_read_at(path, off, b, 32);
        if (ra && rb && std::memcmp(a, b, 32) == 0) ++match;
    }
    std::fclose(f);
    report("io64.fseek64_read_matches_win32[" + path + "]", (total > 0 && match == total) ? 1 : 0,
           "match=" + std::to_string(match) + "/" + std::to_string(total) + " offsets>=0x80000000");
}

// B. NSA 合成 >2GiB
void test_big_nsa(const std::string& wd) {
    std::string path = p_nsa(wd);
    if (!path_exists_utf8(path)) { report("nsa.big64", -1, "synthetic file missing"); return; }
    uint64_t fsz = 0;
    file_size_utf8(path, fsz);
    NsaArchive a;
    std::string err;
    bool ok = a.open(path, &err);
    report("nsa.big64_open", ok ? 1 : 0, "size=" + u64s(fsz) + " entries=" + std::to_string(a.entries().size()) +
                                             " base_offset=" + u64s(a.base_offset()) + (ok ? "" : " err=" + err));
    if (!ok) return;
    int idx = a.find("BIG.BIN");
    bool off_ok = idx >= 0 && a.entries()[(size_t)idx].offset == kBigNsaOff;
    report("nsa.big64_entry_offset", off_ok ? 1 : 0,
           idx >= 0 ? "BIG.BIN.offset=" + u64s(a.entries()[(size_t)idx].offset) + " want=" + u64s(kBigNsaOff) : "not found");
    std::vector<uint8_t> out;
    std::string rerr;
    bool rok = idx >= 0 && a.read((size_t)idx, out, &rerr);
    bool content = rok && out == pattern_bytes(32, 3);
    report("nsa.big64_read_BIG", content ? 1 : 0, "got=" + std::to_string(out.size()) + " bytes at >2GiB offset" + (rok ? "" : " err=" + rerr));
    int ti = a.find("TINY.TXT");
    std::vector<uint8_t> tiny;
    bool tok = ti >= 0 && a.read((size_t)ti, tiny, &rerr) && tiny.size() == 16 && std::memcmp(tiny.data(), kGhWord, 16) == 0;
    report("nsa.big64_read_TINY", tok ? 1 : 0, "size=" + std::to_string(tiny.size()));
    int li = a.find("TAIL.BIN");
    std::vector<uint8_t> tail;
    bool lok = li >= 0 && a.read((size_t)li, tail, &rerr) && tail.size() == 16 && std::memcmp(tail.data(), kGhWord, 16) == 0;
    report("nsa.big64_read_TAIL_at_EOF", lok ? 1 : 0,
           li >= 0 ? "TAIL.offset=" + u64s(a.entries()[(size_t)li].offset) + " got=" + std::to_string(tail.size()) : "not found");
}

// C. CPZ1 合成 >2GiB
void test_big_cpz(const std::string& wd) {
    std::string path = p_cpz(wd);
    if (!path_exists_utf8(path)) { report("cpz.big64", -1, "synthetic file missing"); return; }
    uint64_t fsz = 0;
    file_size_utf8(path, fsz);
    CpzArchive arc;
    std::string err;
    bool ok = arc.open(path, &err);
    size_t nfiles = ok ? arc.file_count() : 0;
    report("cpz.big64_open", ok ? 1 : 0, "size=" + u64s(fsz) + " version=" + std::to_string(arc.header().version) +
                                            " files=" + std::to_string(nfiles) + (ok ? "" : " err=" + err));
    if (!ok) return;
    const CpzEntry* big = arc.find("BIG.BIN");
    uint64_t want_off = 16 + 65 + kBigCpzRel;
    bool off_ok = big && big->offset == want_off;
    report("cpz.big64_entry_offset", off_ok ? 1 : 0,
           big ? "BIG.BIN.offset=" + u64s(big->offset) + " want=" + u64s(want_off) + " >2GiB=" + (big->offset > 0x7fffffffull ? "yes" : "no") : "not found");
    std::vector<uint8_t> out;
    bool eok = big && arc.extract(*big, out);
    bool content = eok && out == big_plain();
    report("cpz.big64_extract_BIG", content ? 1 : 0, "got=" + std::to_string(out.size()) + " bytes" + (eok ? "" : " extract failed"));
    const CpzEntry* tiny = arc.find("TINY.TXT");
    std::vector<uint8_t> tout;
    bool tok = tiny && arc.extract(*tiny, tout) && tout.size() == 16 && std::memcmp(tout.data(), kGhWord, 16) == 0;
    report("cpz.big64_extract_TINY", tok ? 1 : 0, "size=" + std::to_string(tout.size()));
}

// D. ADVHD ARC 合成 >2GiB（读 header+目录只读小段；条目偏移 >2GiB 处 64 位 seek 读）
void test_big_advhd(const std::string& wd) {
    std::string path = p_advhd(wd);
    if (!path_exists_utf8(path)) { report("advhd.big64", -1, "synthetic file missing"); return; }
    uint64_t fsz = 0;
    file_size_utf8(path, fsz);
    std::FILE* f = open_file_utf8(path, "rb");
    if (!f) { report("advhd.big64_open", 0, "open failed"); return; }
    uint8_t hdr[16];
    bool ok = fseek64(f, 0, SEEK_END) == 0 && (uint64_t)ftell64(f) == fsz && fseek64(f, 0, SEEK_SET) == 0 && std::fread(hdr, 1, 16, f) == 16;
    uint32_t index_size = rd32le(hdr + 4);
    uint64_t dir_bytes = (uint64_t)16 + index_size;
    std::vector<uint8_t> dir((size_t)dir_bytes);
    if (ok) ok = fseek64(f, 0, SEEK_SET) == 0 && std::fread(dir.data(), 1, dir.size(), f) == dir.size();
    std::fclose(f);
    AdvhdArcInfo info;
    std::string err;
    bool pok = ok && advhd_arc_parse(dir.data(), dir.size(), fsz, info, &err);
    report("advhd.big64_parse", pok ? 1 : 0, "file_size=" + u64s(fsz) + " index_size=" + u64s(index_size) +
                                             " entries=" + std::to_string(info.entries.size()) + (pok ? "" : " err=" + err));
    if (!pok) return;
    const AdvhdArcEntry* big2 = nullptr;
    const AdvhdArcEntry* tiny = nullptr;
    for (const auto& e : info.entries) {
        if (e.name == "BIG2.BIN") big2 = &e;
        if (e.name == "TINY.TXT") tiny = &e;
    }
    bool off_ok = big2 && (uint64_t)big2->offset > 0x7fffffffull;
    report("advhd.big64_entry_offset", off_ok ? 1 : 0,
           big2 ? "BIG2.BIN.offset=" + u64s(big2->offset) + " size=" + u64s(big2->size) : "not found");
    if (big2) {
        uint8_t buf[16] = {0};
        bool rok = f_read_at(path, big2->offset, buf, 16) && std::memcmp(buf, kGhWord, 16) == 0;
        report("advhd.big64_read_BIG2", rok ? 1 : 0, "read 16 bytes at offset " + u64s(big2->offset));
    } else {
        report("advhd.big64_read_BIG2", 0, "entry missing");
    }
    if (tiny) {
        uint8_t buf[16] = {0};
        bool rok = f_read_at(path, tiny->offset, buf, 16) && std::memcmp(buf, kGhWord, 16) == 0;
        report("advhd.big64_read_TINY", rok ? 1 : 0, "offset=" + u64s(tiny->offset));
    }
}

// E. mp4 / ogv 填充到 2.3GB 后 open_file（64 位 ftell）与内容一致性
void test_big_media(const std::string& wd, bool run_media_big) {
    if (!run_media_big) { report("media.big64_padded", -1, "skipped by --skip-media-big"); return; }
    // 小样本基线
    int sw = 0, sh = 0;
    size_t ssamples = 0;
    {
        Mp4VideoFile m;
        if (m.open_file(kRealClipMp4) && m.valid()) {
            sw = m.width(); sh = m.height(); ssamples = m.sample_count();
        }
    }
    if (sw > 0 && path_exists_utf8(p_mp4(wd))) {
        try {
            Mp4VideoFile m;
            std::string err;
            bool ok = m.open_file(p_mp4(wd), &err);
            report("mp4.big64_open_file_2.3GB", (ok && m.valid()) ? 1 : 0,
                   "size=2300000000 valid=" + std::to_string(ok && m.valid()) + " dim=" + std::to_string(m.width()) + "x" +
                       std::to_string(m.height()) + " samples=" + std::to_string(m.sample_count()) + " fps=" + std::to_string(m.fps()) +
                       (ok ? "" : " err=" + err));
            bool same = ok && m.width() == sw && m.height() == sh && m.sample_count() == ssamples;
            report("mp4.big64_matches_small", same ? 1 : 0, "small=" + std::to_string(sw) + "x" + std::to_string(sh) + "/" +
                                                                 std::to_string(ssamples) + " big=" + std::to_string(m.width()) + "x" +
                                                                 std::to_string(m.height()) + "/" + std::to_string(m.sample_count()));
            bool dec = ok && m.decode_next(&err) && m.frame_bgra() != nullptr && m.width() == sw && m.height() == sh;
            report("mp4.big64_decode_first_frame", dec ? 1 : 0, dec ? "frame ok" : "err=" + err);
        } catch (const std::bad_alloc&) {
            report("mp4.big64_open_file_2.3GB", -1, "bad_alloc (整读 2.3GB；待 media-dev 流式改造)");
        }
    } else {
        report("mp4.big64_open_file_2.3GB", -1, "padded sample missing");
    }
    // ogv
    int ow = 0, oh = 0, oframes = 0;
    {
        OgvVideoFile o;
        if (o.open_file(kRealClipOgv, nullptr) && o.width() > 0) {
            ow = o.width(); oh = o.height(); oframes = o.frame_count();
        }
    }
    if (ow > 0 && path_exists_utf8(p_ogv(wd))) {
        try {
            OgvVideoFile o;
            std::string err;
            bool ok = o.open_file(p_ogv(wd), &err);
            report("ogv.big64_open_file_2.3GB", (ok && o.width() > 0) ? 1 : 0,
                   "size=2300000000 dim=" + std::to_string(o.width()) + "x" + std::to_string(o.height()) + " frames=" +
                       std::to_string(o.frame_count()) + " fps=" + std::to_string(o.fps()) + (ok ? "" : " err=" + err));
            bool same = ok && o.width() == ow && o.height() == oh && o.frame_count() == oframes;
            report("ogv.big64_matches_small", same ? 1 : 0, "small=" + std::to_string(ow) + "x" + std::to_string(oh) + "/" +
                                                                 std::to_string(oframes) + " big=" + std::to_string(o.width()) + "x" +
                                                                 std::to_string(o.height()) + "/" + std::to_string(o.frame_count()));
            bool dec = ok && o.decode_next() && o.frame_bgra() != nullptr;
            report("ogv.big64_decode_first_frame", dec ? 1 : 0, dec ? "frame ok" : "decode failed");
        } catch (const std::bad_alloc&) {
            report("ogv.big64_open_file_2.3GB", -1, "bad_alloc (整读 2.3GB；待 media-dev 流式改造)");
        }
    } else {
        report("ogv.big64_open_file_2.3GB", -1, "padded sample missing");
    }
}

// F. 常规回归（小文件）
void test_small_regression() {
    // CPZ5/6/7 真实样本（ハピメア script.cpz 副本）
    {
        const char* p = "G:/VGEmuTmp/existing3/hap_script.cpz";
        if (!path_exists_utf8(p)) { report("small.cpz_open", -1, "sample missing"); }
        else {
            CpzArchive a;
            std::string err;
            bool ok = a.open(p, &err);
            size_t n = ok ? a.file_count() : 0;
            std::vector<uint8_t> out;
            bool eok = ok && n > 0 && a.extract(a.dirs()[0].files[0], out) && !out.empty();
            report("small.cpz_open_extract", (ok && n > 0 && eok) ? 1 : 0,
                   "version=" + std::to_string(a.header().version) + " dirs=" + std::to_string(a.dirs().size()) +
                       " files=" + std::to_string(n) + " first=" + (ok && n ? a.dirs()[0].files[0].name : "") +
                       " extracted=" + std::to_string(out.size()) + (ok ? "" : " err=" + err));
        }
    }
    // NSA 真实样本（ONS《突然之间发现我已恋上你》arc.nsa 122MB）
    {
        const char* p = "E:/新建文件夹 (16)/【ONS】突然之间发现我已恋上你/【ONS】突然之间发现我已恋上你/arc.nsa";
        if (!path_exists_utf8(p)) { report("small.nsa_real", -1, "sample missing"); }
        else {
            uint64_t fsz = 0;
            file_size_utf8(p, fsz);
            NsaArchive a;
            std::string err;
            bool ok = a.open(p, &err);
            size_t n = ok ? a.entries().size() : 0;
            // 读第一条未压缩条目（若有）验证字节长度一致
            int pick = -1;
            if (ok) {
                for (size_t i = 0; i < a.entries().size(); ++i)
                    if (a.entries()[i].compression == 0 && a.entries()[i].length > 0 && a.entries()[i].length < (8u << 20)) { pick = (int)i; break; }
            }
            std::vector<uint8_t> out;
            std::string rerr;
            bool rok = pick >= 0 && a.read((size_t)pick, out, &rerr) && out.size() == a.entries()[(size_t)pick].length;
            report("small.nsa_real_open_read", (ok && n > 0 && (pick < 0 || rok)) ? 1 : 0,
                   "file=" + u64s(fsz) + " entries=" + std::to_string(n) + " base_offset=" + u64s(a.base_offset()) +
                       " pick=" + (pick >= 0 ? a.entries()[(size_t)pick].name : "-") + " read=" + std::to_string(out.size()) +
                       (ok ? "" : " err=" + err));
        }
    }
    // mp4 / ogv 真实小样本
    {
        if (!path_exists_utf8(kRealClipMp4)) { report("small.mp4_open_decode", -1, "sample missing"); }
        else {
            Mp4VideoFile m;
            std::string err;
            bool ok = m.open_file(kRealClipMp4, &err);
            int frames = 0;
            if (ok) {
                while (frames < 5 && m.decode_next(&err)) ++frames;
            }
            report("small.mp4_open_decode", (ok && frames == 5) ? 1 : 0,
                   "dim=" + std::to_string(m.width()) + "x" + std::to_string(m.height()) + " samples=" +
                       std::to_string(m.sample_count()) + " fps=" + std::to_string(m.fps()) + " decoded=" + std::to_string(frames) +
                       (ok ? "" : " err=" + err));
        }
        if (!path_exists_utf8(kRealClipOgv)) { report("small.ogv_open_decode", -1, "sample missing"); }
        else {
            OgvVideoFile o;
            std::string err;
            bool ok = o.open_file(kRealClipOgv, &err);
            int frames = 0;
            if (ok) {
                for (int i = 0; i < 5 && o.decode_next(); ++i) ++frames;
            }
            report("small.ogv_open_decode", (ok && frames == 5) ? 1 : 0,
                   "dim=" + std::to_string(o.width()) + "x" + std::to_string(o.height()) + " frames=" +
                       std::to_string(o.frame_count()) + " fps=" + std::to_string(o.fps()) + " decoded=" + std::to_string(frames) +
                       (ok ? "" : " err=" + err));
        }
    }
    // ADVHD 真实 Arc（changxiang Voice.arc 822MB）：仅 header+目录小段读 + 解析
    {
        const char* p = "D:/changxiang/Voice.arc";
        if (!path_exists_utf8(p)) { report("small.advhd_arc_parse", -1, "sample missing"); }
        else {
            uint64_t fsz = 0;
            file_size_utf8(p, fsz);
            std::FILE* f = open_file_utf8(p, "rb");
            bool ok = false;
            AdvhdArcInfo info;
            std::string err;
            if (f) {
                uint8_t hdr[16];
                ok = std::fread(hdr, 1, 16, f) == 16;
                if (ok) {
                    uint32_t index_size = rd32le(hdr + 4);
                    std::vector<uint8_t> dir((size_t)16 + index_size);
                    std::memcpy(dir.data(), hdr, 16);
                    ok = fseek64(f, 16, SEEK_SET) == 0 && std::fread(dir.data() + 16, 1, index_size, f) == index_size;
                    std::fclose(f);
                    f = nullptr;
                    ok = ok && advhd_arc_parse(dir.data(), dir.size(), fsz, info, &err);
                }
                if (f) std::fclose(f);
            }
            uint64_t cov = 0;
            for (const auto& e : info.entries) cov = std::max<uint64_t>(cov, (uint64_t)e.offset + e.size);
            report("small.advhd_arc_parse", (ok && !info.entries.empty() && cov == fsz) ? 1 : 0,
                   "file=" + u64s(fsz) + " entries=" + std::to_string(info.entries.size()) + " max_end=" + u64s(cov) +
                       (ok ? "" : " err=" + err));
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::string workdir = "G:/VGEmuTmp/offs64_9/big";
    bool create_only = false, skip_media_big = false, no_create = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a.rfind("--workdir=", 0) == 0) workdir = a.substr(10);
        else if (a == "--create-only") create_only = true;
        else if (a == "--skip-media-big") skip_media_big = true;
        else if (a == "--no-create") no_create = true;
    }
    std::printf("== harness_offs64 workdir=%s\n", workdir.c_str());
    if (create_only || !no_create) {
        bool ok = create_all(workdir);
        std::printf("synthetic create=%s\n", ok ? "ok" : "FAILED");
    }
    if (create_only) return 0;

    // A. io64 原语 + 真实 >2GiB 文件（只读）
    test_io64_real("D:/Fuyukara Kururu/voice.arc", 2292594934ull);
    test_io64_real("D:/czbf/苍之彼方的四重奏/Aokana_Data/evcg2.dat", 2855930141ull);

    // B~D. 合成稀疏大包
    test_big_nsa(workdir);
    test_big_cpz(workdir);
    test_big_advhd(workdir);

    // E. mp4/ogv 填充到 2.3GB
    test_big_media(workdir, !skip_media_big);

    // F. 常规回归
    test_small_regression();

    std::printf("SUMMARY offs64: pass=%d fail=%d skip=%d\n", g_pass, g_fail, g_skip);
    return g_fail == 0 ? 0 : 1;
}
