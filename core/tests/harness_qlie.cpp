// Standalone QLIE harness (R9 E-01). Read-only on the game directory; saves only under VGEMU_SAVEDIR.
// Usage:
//   harness_qlie --self-test
//   harness_qlie --root DIR [--frames N] [--shot FRAME:PATH] [--auto] [--skip-title]
//                 [--texts N] [--save-test] [--log] [--probe-only]
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

#include "vgemu/engine.h"
#include "vgemu/fsutil.h"
#include "vgemu/qlie_engine.h"

using namespace vgemu;

namespace {

int g_pass = 0, g_fail = 0;
void check(bool ok, const std::string& name, const std::string& detail = std::string()) {
    if (ok) { ++g_pass; std::printf("[PASS] %s\n", name.c_str()); }
    else { ++g_fail; std::printf("[FAIL] %s %s\n", name.c_str(), detail.c_str()); }
}
std::string hexstr(const std::vector<uint8_t>& v, size_t maxn = 32) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < v.size() && i < maxn; ++i) { s.push_back(d[v[i] >> 4]); s.push_back(d[v[i] & 15]); }
    return s;
}

// ---------------------------------------------------------------- tiny PNG writer (stored deflate)
void put_be32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back((uint8_t)(v >> 24)); b.push_back((uint8_t)(v >> 16)); b.push_back((uint8_t)(v >> 8)); b.push_back((uint8_t)v);
}
uint32_t crc_step(uint32_t crc, const uint8_t* p, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        crc ^= p[i];
        for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(0 - (crc & 1)));
    }
    return crc;
}
void png_chunk(std::vector<uint8_t>& out, const char type[4], const uint8_t* data, size_t n) {
    put_be32(out, (uint32_t)n); size_t start = out.size();
    out.insert(out.end(), type, type + 4); if (n) out.insert(out.end(), data, data + n);
    put_be32(out, crc_step(0xffffffffu, out.data() + start, out.size() - start) ^ 0xffffffffu);
}
bool write_png(const std::string& path, const Frame& f) {
    if (f.width <= 0 || f.height <= 0 || f.rgba.size() < (size_t)f.width * (size_t)f.height * 4) return false;
    std::vector<uint8_t> raw; raw.reserve((size_t)f.height * ((size_t)f.width * 3 + 1));
    for (int y = 0; y < f.height; ++y) {
        raw.push_back(0);
        for (int x = 0; x < f.width; ++x) {
            const uint8_t* p = f.rgba.data() + ((size_t)y * f.width + x) * 4;
            raw.push_back(p[0]); raw.push_back(p[1]); raw.push_back(p[2]);
        }
    }
    std::vector<uint8_t> z = {0x78, 0x01};
    for (size_t pos = 0; pos < raw.size();) {
        const size_t n = std::min<size_t>(65535, raw.size() - pos);
        const bool last = pos + n == raw.size();
        z.push_back(last ? 1 : 0); z.push_back((uint8_t)n); z.push_back((uint8_t)(n >> 8));
        z.push_back((uint8_t)~n); z.push_back((uint8_t)(~n >> 8));
        z.insert(z.end(), raw.begin() + pos, raw.begin() + pos + n); pos += n;
    }
    uint32_t a = 1, b = 0; for (uint8_t c : raw) { a = (a + c) % 65521; b = (b + a) % 65521; }
    put_be32(z, (b << 16) | a);
    std::vector<uint8_t> out = {0x89, 'P', 'N', 'G', 13, 10, 26, 10}, ihdr;
    put_be32(ihdr, (uint32_t)f.width); put_be32(ihdr, (uint32_t)f.height);
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
    png_chunk(out, "IHDR", ihdr.data(), ihdr.size()); png_chunk(out, "IDAT", z.data(), z.size()); png_chunk(out, "IEND", nullptr, 0);
    return write_file_utf8(path, out.data(), out.size());
}

// ---------------------------------------------------------------- self-test
int run_self_test() {
    g_pass = g_fail = 0;
    // packed-lane ops
    check(qlie_paddw(0xFFFFFFFF00000001ull, 0x00000002FFFFFFFFull) == 0xFFFF0001FFFF0000ull, "paddw lane wrap");
    check(qlie_paddd(0xFFFFFFFF00000001ull, 0x00000001FFFFFFFFull) == 0x0000000000000000ull, "paddd lane wrap");
    check(qlie_paddb(0x00FF0000000000FFull, 0x0001000000000001ull) == 0x0000000000000000ull, "paddb lane wrap");
    check(qlie_pslld(0x8000000040000000ull, 1) == 0x0000000080000000ull, "pslld per-dword");
    check(qlie_psrld(0x0000000180000000ull, 1) == 0x0000000040000000ull, "psrld per-dword");

    // hashes (vectors from the Python reference implementation of GARbro's algorithm)
    std::vector<uint8_t> v64(64); for (int i = 0; i < 64; ++i) v64[(size_t)i] = (uint8_t)i;
    check(qlie_hash_v31(v64.data(), v64.size()) == 0xfa2d2202u, "hash_v31 vector");
    std::vector<uint8_t> d2(48); for (int i = 0; i < 48; ++i) d2[(size_t)i] = (uint8_t)((i * 7 + 3) & 0xff);
    check(qlie_hash_v3(d2.data(), d2.size()) == 0x40e88098u, "hash_v3 vector");
    check(qlie_hash_v31(d2.data(), d2.size()) == 0x0b48cef2u, "hash_v31 vector 2");

    // Mersenne Twister vectors
    {
        QlieMt mt(12345);
        bool ok = mt.rand() == 0x2f4f1f2du && mt.rand() == 0xbd3b4e6du && mt.rand() == 0xa8cd4c0bu && mt.rand() == 0xd113e21au;
        check(ok, "QlieMt seed 12345 stream");
        QlieMt mt2(0x12345678);
        std::vector<uint8_t> st(256); for (int i = 0; i < 256; ++i) st[(size_t)i] = (uint8_t)i;
        mt2.xor_state(st.data(), st.size());
        check(mt2.rand64() == 0xb0b900a278fb2093ull && mt2.rand() == 0x28a71319u, "QlieMt xor_state");
    }

    // name ciphers (involutive XOR ciphers)
    {
        std::vector<uint8_t> rawb(10); for (int i = 0; i < 10; ++i) rawb[(size_t)i] = (uint8_t)i;
        auto dn = qlie_decrypt_name_v2(rawb.data(), rawb.size(), 0x11112222u);
        check(hexstr(dn) == "28272a252c232e31303f", "name v2 cipher vector", hexstr(dn));
        auto back = qlie_decrypt_name_v2(dn.data(), dn.size(), 0x11112222u);
        check(back == rawb, "name v2 round trip");
        std::vector<uint8_t> raw16(20); for (int i = 0; i < 20; ++i) raw16[(size_t)i] = (uint8_t)i;
        auto d31 = qlie_decrypt_name_v31(raw16.data(), raw16.size(), 0x0abcdef1u);
        check(hexstr(d31) == "b03ab3c4be22052f44239f37d2c3296e60e2ab96", "name v31 cipher vector", hexstr(d31));
        auto b31 = qlie_decrypt_name_v31(d31.data(), d31.size(), 0x0abcdef1u);
        check(b31 == raw16, "name v31 round trip");
    }

    // V2 entry cipher vector (non-symmetric chained cipher)
    {
        std::vector<uint8_t> data(24); for (int i = 0; i < 24; ++i) data[(size_t)i] = (uint8_t)i;
        qlie_decrypt_v2_entry(data.data(), data.size(), 1234);
        check(hexstr(data, 24) == "1424aa881020ae8c2b376dda2b376dda7d15f356750df36e", "v2 entry cipher vector", hexstr(data, 24));
    }

    // 1PC decompressor: hand-built stream "ABC" (identity Huffman table, 16-bit block length)
    {
        std::vector<uint8_t> s = {0x31, 0x50, 0x43, 0xff, 0x01, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 127};
        for (int i = 0; i < 128; ++i) s.push_back((uint8_t)i);
        s.push_back(127);
        for (int i = 128; i < 256; ++i) s.push_back((uint8_t)i);
        s.push_back(3); s.push_back(0); s.push_back('A'); s.push_back('B'); s.push_back('C');
        std::vector<uint8_t> out;
        bool ok = qlie_decompress_1pc(s.data(), s.size(), out);
        check(ok && std::string(out.begin(), out.end()) == "ABC", "1pc decompress identity table");
        std::vector<uint8_t> bad = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
        check(!qlie_decompress_1pc(bad.data(), bad.size(), out), "1pc rejects bad signature");
        // length mismatch: claim 4 output bytes with only 3 symbols
        s[8] = 4;
        check(!qlie_decompress_1pc(s.data(), s.size(), out), "1pc rejects length mismatch");
    }

    // synthetic ABMP container
    {
        std::vector<uint8_t> b(16, 0); std::memcpy(b.data(), "abmp12", 6);
        const char tag1[16] = "abimage10"; b.insert(b.end(), tag1, tag1 + 16);
        size_t fix = b.size(); b.resize(fix + 1);
        b[fix] = 1;  // one image
        const char* tag2 = "abimgdat13\0\0\0\0\0\0"; b.insert(b.end(), tag2, tag2 + 16);
        b.push_back(2); b.push_back(0); b.push_back('h'); b.push_back('i');  // name len 2, "hi"
        b.push_back(0); b.push_back(0);  // u16 skip = 0
        for (int i = 0; i < 0x0C; ++i) b.push_back(0);
        b.push_back(3);  // type png
        uint32_t sz = 4; b.push_back((uint8_t)sz); b.push_back(0); b.push_back(0); b.push_back(0);
        b.insert(b.end(), {'P', 'N', 'G', 'X'});
        std::vector<QlieAbmpImage> imgs;
        bool ok = qlie_abmp_parse(b.data(), b.size(), imgs);
        check(ok && imgs.size() == 1 && imgs[0].name == "hi" && imgs[0].type == 3 && imgs[0].data.size() == 4 &&
              std::memcmp(imgs[0].data.data(), "PNGX", 4) == 0, "abmp synthetic container");
        b[3] = 'x';
        check(!qlie_abmp_parse(b.data(), b.size(), imgs), "abmp rejects bad magic");
    }

    // synthetic title layout
    {
        std::string t = "@@!Layout_Create\n  \\scp,BackImage\n    \\l,\"Back.b\"\n    \\p,0,0,0\n"
                        "  \\scp,Button[0]\n    \\l,\"Button.b\"\n    \\li,1,\"Start02.png\"\n    \\li,0,\"Start01.png\"\n"
                        "    \\p,350,580,400\n    \\us,\"@@!Start\"\n    \\d\n\\ret\n";
        auto objs = qlie_parse_title_layout(t);
        check(objs.size() == 2 && objs[0].load == "Back.b" && objs[0].x == 0 && objs[1].name == "Button[0]" &&
              objs[1].list_images.size() == 2 && objs[1].list_images[0].second == "Start01.png" &&
              objs[1].x == 350 && objs[1].y == 580 && objs[1].handler == "@@!Start", "title layout parser");
    }

    // synthetic ImoScript dialogue parsing
    {
        std::string s = "@@MAIN\r\n\\gvar,int,x\r\n^bg01,file:bg/BG34d\r\n"
                        "\xEF\xBC\x85v_sta0001\r\n\xE3\x80\x90\xE3\x82\xB9\xE3\x82\xBF\xE3\x83\xB3\xE3\x83\xAC\xE3\x83\xBC\xE3\x80\x91\r\n"
                        "\xE3\x80\x8C\xE3\x81\x82\xE3\x81\x82\xE3\x80\x8D[n]\r\n"
                        "\xE3\x80\x80\xE6\x98\x8E\xE6\x97\xA5[rb,\xE6\x98\x8E\xE6\x97\xA5,\xE3\x81\x82]\xE3\x81\x8B[n]\r\n"
                        "sel,hero,\xE3\x81\x93\xE3\x82\x93\xE3\x81\xAB\xE3\x81\xA1\xE3\x81\xAF\r\n";
        std::vector<QlieDialogue> ds; int vlines = 0;
        qlie_parse_dialogues("scenario/test.s", s, ds, &vlines);
        check(ds.size() == 3 && vlines == 1, "dialogue count", std::to_string(ds.size()));
        check(ds.size() == 3 && ds[0].speaker == "\xE3\x82\xB9\xE3\x82\xBF\xE3\x83\xB3\xE3\x83\xAC\xE3\x83\xBC" && ds[0].voice == "v_sta0001" &&
              ds[0].text == "\xE3\x80\x8C\xE3\x81\x82\xE3\x81\x82\xE3\x80\x8D", "dialogue speaker/voice/[n]");
        check(ds.size() == 3 && ds[1].text == "\xE6\x98\x8E\xE6\x97\xA5\xE6\x98\x8E\xE6\x97\xA5\xE3\x81\x8B" && ds[1].speaker.empty(), "dialogue ruby strip",
              ds.size() == 3 ? hexstr(std::vector<uint8_t>(ds[1].text.begin(), ds[1].text.end())) : std::string("n"));
        check(ds.size() == 3 && ds[2].speaker == "hero" && ds[2].text == "\xE3\x81\x93\xE3\x82\x93\xE3\x81\xAB\xE3\x81\xA1\xE3\x81\xAF", "dialogue csv form");
    }

    // script decoding (BOM / UTF-16LE no BOM / CP932 / config strict)
    {
        VgemuConfig cfg;
        std::string out, enc;
        std::vector<uint8_t> u8 = {0xEF, 0xBB, 0xBF, 'A', 'B'};
        check(qlie_decode_script(cfg, u8.data(), u8.size(), out, &enc) && out == "AB", "decode utf8 bom", enc);
        std::vector<uint8_t> u16 = {0xFF, 0xFE, 'H', 0, 'i', 0};
        check(qlie_decode_script(cfg, u16.data(), u16.size(), out, &enc) && out == "Hi", "decode utf16le bom", enc);
        std::vector<uint8_t> u16nb = {'@', 0, '@', 0, 'T', 0, 'o', 0, 'p', 0, '\r', 0, '\n', 0};
        check(qlie_decode_script(cfg, u16nb.data(), u16nb.size(), out, &enc) && out == "@@Top\r\n", "decode utf16le no bom", enc + " " + out);
        std::vector<uint8_t> sj = {0x82, 0xB1, 0x82, 0xF1, 0x82, 0xC9, 0x82, 0xBF, 0x82, 0xCD};  // こんにちは
        const std::string konnichiha = "\xE3\x81\x93\xE3\x82\x93\xE3\x81\xAB\xE3\x81\xA1\xE3\x81\xAF";
        check(qlie_decode_script(cfg, sj.data(), sj.size(), out, &enc) && out == konnichiha, "decode cp932 runs", enc + " " + hexstr(std::vector<uint8_t>(out.begin(), out.end())));
        // explicit strict config: UTF-8 configured but bytes are CP932 -> must fail (no silent fallback)
        VgemuConfig strict;
        strict.text.has_encoding = true;
        strict.text.encoding = TextEncoding::Utf8;
        strict.text.encoding_name = "UTF-8";
        check(!qlie_decode_script(strict, sj.data(), sj.size(), out, &enc), "strict config rejects wrong encoding");
        strict.text.has_encoding = true;
        strict.text.encoding = TextEncoding::Cp932;
        check(qlie_decode_script(strict, sj.data(), sj.size(), out, &enc) && out == konnichiha, "strict config cp932 accepted");
    }

    std::printf("self-test: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}

// ---------------------------------------------------------------- real-run mode
struct Shot { int frame; std::string path; };

int run_real(int argc, char** argv) {
    std::string root;
    int frames = 30, texts = 5;
    std::vector<Shot> shots;
    bool auto_click = false, skip_title = false, save_test = false, show_log = false, probe_only = false;
    for (int i = 0; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--root" && i + 1 < argc) root = argv[++i];
        else if (a == "--frames" && i + 1 < argc) frames = std::atoi(argv[++i]);
        else if (a == "--texts" && i + 1 < argc) texts = std::atoi(argv[++i]);
        else if (a == "--shot" && i + 1 < argc) {
            std::string v = argv[++i];
            size_t c = v.find(':');
            if (c != std::string::npos) shots.push_back({std::atoi(v.substr(0, c).c_str()), v.substr(c + 1)});
        } else if (a == "--auto") auto_click = true;
        else if (a == "--skip-title") skip_title = true;
        else if (a == "--save-test") save_test = true;
        else if (a == "--log") show_log = true;
        else if (a == "--probe-only") probe_only = true;
    }
    if (root.empty()) { std::fprintf(stderr, "need --root DIR\n"); return 2; }
    GameSource src = make_dir_source(root);
    QlieEngine eng;
    int score = eng.probe(src);
    std::printf("probe=%d\n", score);
    if (probe_only) return score > 0 ? 0 : 1;
    std::string err;
    bool ok = eng.start(src, &err);
    std::printf("start=%s%s%s\n", ok ? "OK" : "FAIL", err.empty() ? "" : " err=", err.c_str());
    if (!ok) return 1;
    eng.set_auto_click(auto_click);
    eng.set_skip_title(skip_title);
    Frame frame; AudioChunk audio;
    for (int f = 0; f < frames; ++f) {
        audio = AudioChunk();
        eng.step(frame, audio);
        for (const auto& s : shots) {
            if (s.frame == f && frame.width > 0) {
                bool w = write_png(s.path, frame);
                std::printf("shot frame %d -> %s (%dx%d) %s\n", f, s.path.c_str(), frame.width, frame.height, w ? "ok" : "FAIL");
            }
        }
    }
    const QlieStats& st = eng.stats();
    std::printf("stats: packs=%d entries=%d packed=%d encrypted=%d plain=%d key=%s\n", st.packs, st.entries, st.entry_packed,
                st.entry_encrypted, st.entry_plain, st.game_key.c_str());
    std::printf("scripts: files=%d ok=%d fail=%d enc[cfg=%d cp932=%d utf16=%d utf8=%d gbk=%d other=%d] dialogues=%d voices=%d\n",
                st.script_files, st.script_ok, st.script_fail, st.enc_cfg, st.enc_cp932, st.enc_utf16, st.enc_utf8, st.enc_gbk,
                st.enc_other, st.dialogues, st.voices_linked);
    std::printf("title: layout=%s objects=%d img_ok=%d img_fail=%d bg=%s frame=%dx%d in_title=%d\n",
                st.title_layout.c_str(), st.title_objects, st.title_images_decoded, st.title_images_failed,
                st.title_background.c_str(), st.frame_w, st.frame_h, eng.in_title() ? 1 : 0);
    // non-black pixel ratio of title frame
    if (frame.width > 0 && frame.rgba.size() >= (size_t)frame.width * frame.height * 4) {
        size_t nb = 0, total = (size_t)frame.width * frame.height;
        for (size_t i = 0; i < total; ++i) {
            const uint8_t* p = frame.rgba.data() + i * 4;
            if (p[0] > 8 || p[1] > 8 || p[2] > 8) ++nb;
        }
        std::printf("title: nonblack=%.2f%% distinct=%s\n", 100.0 * (double)nb / (double)total, "n/a");
    }
    // press START
    if (eng.in_title()) {
        eng.input(0, true);
        eng.input(0, false);
        for (int f = 0; f < 6; ++f) { audio = AudioChunk(); eng.step(frame, audio); }
    }
    std::printf("after-start: in_title=%d index=%d dialogues=%d\n", eng.in_title() ? 1 : 0, eng.current_index(), (int)eng.dialogue_count());
    if (const QlieDialogue* d = eng.current_dialogue()) {
        std::printf("first: file=%s:%d speaker=%s voice=%s\n", d->file.c_str(), d->line_no, d->speaker.c_str(), d->voice.c_str());
        std::string t = d->text.substr(0, 120);
        for (char& c : t) if (c == '\n') c = ' ';
        std::printf("first-text: %s\n", t.c_str());
    }
    // advance a few times and report text diversity
    std::vector<std::string> seen;
    for (int adv = 0; adv < std::max(0, texts - 1); ++adv) {
        eng.input(0, true); eng.input(0, false);
        if (const QlieDialogue* d = eng.current_dialogue()) seen.push_back(d->text.substr(0, 60));
    }
    int distinct = 0;
    for (size_t i = 0; i < seen.size(); ++i) {
        bool dup = false;
        for (size_t j = 0; j < i; ++j) if (seen[j] == seen[i]) dup = true;
        if (!dup) ++distinct;
    }
    std::printf("advanced=%d distinct=%d\n", st.advances, distinct);
    // one more step to pull audio/video state
    audio = AudioChunk();
    eng.step(frame, audio);
    const QlieStats& s2 = eng.stats();
    std::printf("audio: voice_plays=%d voice_fail=%d samples=%d peak=%d clipped=%d\n", s2.voice_plays, s2.voice_fail,
                s2.audio_samples, s2.audio_peak, s2.audio_clipped);
    for (const auto& sh : shots) {
        if (sh.frame >= frames && frame.width > 0) {
            bool w = write_png(sh.path, frame);
            std::printf("shot frame %d -> %s (%dx%d) %s\n", sh.frame, sh.path.c_str(), frame.width, frame.height, w ? "ok" : "FAIL");
        }
    }
    if (save_test) {
        int idx_before = eng.current_index();
        std::string serr, lerr;
        bool s_ok = eng.save_slot(0, &serr);
        eng.input(0, true); eng.input(0, false);
        int idx_moved = eng.current_index();
        bool l_ok = eng.load_slot(0, &lerr);
        int idx_after = eng.current_index();
        std::printf("save-test: save=%d load=%d idx %d -> %d -> %d %s%s\n", s_ok ? 1 : 0, l_ok ? 1 : 0, idx_before, idx_moved,
                    idx_after, serr.c_str(), lerr.c_str());
    }
    if (show_log) std::printf("---- log ----\n%s", eng.log_text().c_str());
    std::printf("frames=%d\n", s2.frames);
    return 0;
}

int run_cli(int argc, char** argv) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
#endif
    for (int i = 1; i < argc; ++i)
        if (std::string(argv[i]) == "--self-test") return run_self_test();
    return run_real(argc, argv);
}

}  // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** wargv) {
    std::vector<std::string> args;
    for (int i = 0; i < argc; ++i) {
        int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s8((size_t)(n > 0 ? n - 1 : 0), (char)0);
        if (n > 1) WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, &s8[0], n, nullptr, nullptr);
        args.push_back(std::move(s8));
    }
    std::vector<char*> cargs;
    for (auto& s : args) cargs.push_back(&s[0]);
    return run_cli((int)cargs.size(), cargs.data());
}
#else
int main(int argc, char** argv) { return run_cli(argc, argv); }
#endif
