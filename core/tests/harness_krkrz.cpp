// krkrz harness — 自写测试 main（不进 core/Makefile 的 SRC；由 krkrz-dev 在 build_krkrz 单独编译）
// 用法：
//   krkrz_probe <game_dir>
//   krkrz_run <game_dir> [--frames=N] [--auto] [--out=frame.png] [--shotdir=DIR]
//     --auto 每帧自动点击推进；--out 保存最后一帧 PNG；--shotdir 每隔一段保存一张
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "vgemu/engine.h"
#include "vgemu/krkrz_engine.h"

#ifndef MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#endif
#include "../third_party/miniz.h"

#ifdef _WIN32
// GDI 字形光栅（与 test_core.cpp 的 krkr 光栅一致的简化版）
#include "vgemu/soft_surface.h"
static vgemu::KrkrzEngine::GlyphRaster make_gdi_raster() {
    return [](uint32_t codepoint, int size, vgemu::KrkrzEngine::Glyph& out) -> bool {
        HDC hdc = GetDC(nullptr);
        if (!hdc) return false;
        LOGFONTW lf{};
        lf.lfHeight = -size;
        lf.lfWeight = FW_NORMAL;
        lf.lfCharSet = DEFAULT_CHARSET;
        wcscpy_s(lf.lfFaceName, L"Yu Gothic UI");
        HFONT font = CreateFontIndirectW(&lf);
        HFONT old = (HFONT)SelectObject(hdc, font);
        UINT cp = codepoint;
        wchar_t wc[2] = {0, 0};
        if (cp < 0x10000) {
            wc[0] = (wchar_t)cp;
        } else {
            cp -= 0x10000;
            wc[0] = (wchar_t)(0xD800 + (cp >> 10));
            wc[1] = (wchar_t)(0xDC00 + (cp & 0x3FF));
        }
        ABC abc{};
        if (!GetCharABCWidthsW(hdc, wc[0], wc[0], &abc)) {
            // 退回通用宽度
            TEXTMETRICW tm;
            GetTextMetricsW(hdc, &tm);
            abc.abcA = 0;
            abc.abcB = tm.tmAveCharWidth;
            abc.abcC = 0;
        }
        int advance = abc.abcA + abc.abcB + abc.abcC;
        GLYPHMETRICS gm{};
        MAT2 mat = {{0, 1}, {0, 0}, {0, 0}, {0, 1}};
        DWORD need = GetGlyphOutlineW(hdc, wc[0], GGO_GRAY8_BITMAP, &gm, 0, nullptr, &mat);
        bool ok = false;
        if (need > 0 && need < 1u << 24) {
            std::vector<uint8_t> buf(need);
            if (GetGlyphOutlineW(hdc, wc[0], GGO_GRAY8_BITMAP, &gm, need, buf.data(), &mat) != GDI_ERROR) {
                int bw = (int)((gm.gmBlackBoxX + 3) & ~3);
                out.width = gm.gmBlackBoxX;
                out.height = gm.gmBlackBoxY;
                out.advance = advance;
                out.alpha.assign((size_t)out.width * out.height, 0);
                for (int y = 0; y < out.height; ++y)
                    for (int x = 0; x < out.width; ++x) {
                        uint8_t v = buf[(size_t)y * bw + x];
                        // GGO_GRAY8_BITMAP: 0..64 灰度（64=不透明）
                        out.alpha[(size_t)y * out.width + x] = (uint8_t)(v >= 64 ? 255 : v * 255 / 64);
                    }
                ok = true;
            }
        }
        SelectObject(hdc, old);
        DeleteObject(font);
        ReleaseDC(nullptr, hdc);
        return ok;
    };
}
#endif

static void save_png(const char* path, int w, int h, const std::vector<uint8_t>& rgba) {
    // 简易 PNG 写出（无压缩 zlib stored blocks）
    FILE* f = nullptr;
#ifdef _WIN32
    int nw = MultiByteToWideChar(CP_UTF8, 0, path, -1, nullptr, 0);
    std::wstring wpath(nw, 0);
    MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath.data(), nw);
    _wfopen_s(&f, wpath.c_str(), L"wb");
#else
    f = fopen(path, "wb");
#endif
    if (!f) return;
    auto be32 = [](uint32_t v) {
        uint8_t b[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
        return std::vector<uint8_t>(b, b + 4);
    };
    auto chunk = [&](const char* type, const std::vector<uint8_t>& data) {
        auto len = be32((uint32_t)data.size());
        fwrite(len.data(), 1, 4, f);
        std::vector<uint8_t> body(data);
        body.insert(body.begin(), type, type + 4);
        fwrite(body.data(), 1, body.size(), f);
        uint32_t crc = (uint32_t)mz_crc32(0, body.data(), (mz_ulong)body.size());
        auto cb = be32(crc);
        fwrite(cb.data(), 1, 4, f);
    };
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    fwrite(sig, 1, 8, f);
    std::vector<uint8_t> ihdr = be32((uint32_t)w);
    auto app = [&](uint32_t v) {
        auto b = be32(v);
        ihdr.insert(ihdr.end(), b.begin(), b.end());
    };
    app((uint32_t)h);
    ihdr.push_back(8);   // bit depth
    ihdr.push_back(6);   // RGBA
    ihdr.push_back(0);
    ihdr.push_back(0);
    ihdr.push_back(0);
    chunk("IHDR", ihdr);
    // IDAT：zlib stored
    std::vector<uint8_t> raw;
    raw.reserve((size_t)h * (w * 4 + 1));
    for (int y = 0; y < h; ++y) {
        raw.push_back(0);
        raw.insert(raw.end(), rgba.begin() + (size_t)y * w * 4, rgba.begin() + (size_t)(y + 1) * w * 4);
    }
    std::vector<uint8_t> z;
    z.push_back(0x78);
    z.push_back(0x01);
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t n = raw.size() - pos;
        if (n > 65535) n = 65535;
        z.push_back((uint8_t)(n == 65535 ? 0 : 1));
        z.push_back((uint8_t)(n & 0xFF));
        z.push_back((uint8_t)(n >> 8));
        uint16_t ninv = (uint16_t)(~n & 0xFFFF);
        z.push_back((uint8_t)(ninv & 0xFF));
        z.push_back((uint8_t)(ninv >> 8));
        z.insert(z.end(), raw.begin() + pos, raw.begin() + pos + n);
        pos += n;
    }
    uint32_t ad = (uint32_t)mz_adler32(0, raw.data(), (mz_ulong)raw.size());
    auto ab = be32(ad);
    z.insert(z.end(), ab.begin(), ab.end());
    chunk("IDAT", z);
    chunk("IEND", {});
    fclose(f);
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) {
        std::fwprintf(stderr, L"usage: harness_krkrz <probe|run> <game_dir> [--frames=N] [--auto] [--out=f.png] [--shotdir=DIR]\n");
        return 2;
    }
    std::string cmd;
    {
        int n = WideCharToMultiByte(CP_UTF8, 0, argv[1], -1, nullptr, 0, nullptr, nullptr);
        std::string s((size_t)n - 1, 0);
        WideCharToMultiByte(CP_UTF8, 0, argv[1], -1, s.data(), n, nullptr, nullptr);
        cmd = s;
    }
    std::string dir;
    {
        int n = WideCharToMultiByte(CP_UTF8, 0, argv[2], -1, nullptr, 0, nullptr, nullptr);
        std::string s((size_t)n - 1, 0);
        WideCharToMultiByte(CP_UTF8, 0, argv[2], -1, s.data(), n, nullptr, nullptr);
        dir = s;
    }
    int frames = 60;
    bool auto_click = false;
    std::string out_png, shotdir;
    for (int i = 3; i < argc; ++i) {
        std::string a;
        {
            int n = WideCharToMultiByte(CP_UTF8, 0, argv[i], -1, nullptr, 0, nullptr, nullptr);
            std::string s((size_t)n - 1, 0);
            WideCharToMultiByte(CP_UTF8, 0, argv[i], -1, s.data(), n, nullptr, nullptr);
            a = s;
        }
        if (a.rfind("--frames=", 0) == 0) frames = std::atoi(a.c_str() + 9);
        else if (a == "--auto") auto_click = true;
        else if (a.rfind("--out=", 0) == 0) out_png = a.substr(6);
        else if (a.rfind("--shotdir=", 0) == 0) shotdir = a.substr(10);
    }

    auto src = vgemu::make_dir_source(dir);
    vgemu::KrkrzEngine eng;
#ifdef _WIN32
    eng.set_glyph_raster(make_gdi_raster());
#endif

    if (cmd == "probe") {
        int score = eng.probe(src);
        std::printf("probe=%d engine=%s display=%s\n", score, eng.id(), eng.display_name());
        return 0;
    }
    if (cmd != "run") {
        std::fwprintf(stderr, L"unknown cmd\n");
        return 2;
    }

    std::string err;
    if (!eng.start(src, &err)) {
        std::printf("START FAIL: %s\n", err.c_str());
        return 1;
    }
    std::printf("START OK\n%s\n", eng.status_text().c_str());

    vgemu::Frame frame;
    vgemu::AudioChunk audio;
    int dialogs0 = (int)eng.stats().text_shown;
    int shots = 0;
    for (int i = 0; i < frames; ++i) {
        if (auto_click && i % 6 == 0) eng.input(0, true);
        if (auto_click && i % 6 == 1) eng.input(0, false);
        eng.step(frame, audio);
        if (!shotdir.empty() && i > 0 && i % (frames / 5) == 0 && shots < 5) {
            char path[512];
            std::snprintf(path, sizeof(path), "%s/krkrz_%03d.png", shotdir.c_str(), i);
            save_png(path, frame.width, frame.height, frame.rgba);
            ++shots;
        }
    }
    if (!out_png.empty()) save_png(out_png.c_str(), frame.width, frame.height, frame.rgba);
    const auto& st = eng.stats();
    std::printf("frames=%d size=%dx%d exited=%d\n", frames, frame.width, frame.height, (int)eng.exited());
    std::printf("stats: packs=%zu files=%zu renamed=%zu ks=%zu scenes=%zu images=%zu audio=%zu "
                "hxv4_dec=%zu texts_shown=%zu (this run +%d) bg_changes=%zu\n",
                st.packs, st.files, st.renamed, st.ks, st.scenes, st.images, st.audio, st.hxv4_decrypted,
                st.text_shown, (int)st.text_shown - dialogs0, st.bg_changes);
    // 打印最近 12 条日志
    std::printf("--- log tail ---\n");
    const std::string logs = eng.log_text();
    size_t start = 0;
    std::vector<std::string> lines;
    while (start < logs.size()) {
        size_t e = logs.find('\n', start);
        if (e == std::string::npos) e = logs.size();
        lines.push_back(logs.substr(start, e - start));
        start = e + 1;
    }
    for (size_t i = lines.size() > 12 ? lines.size() - 12 : 0; i < lines.size(); ++i)
        std::printf("%s\n", lines[i].c_str());
    return 0;
}
