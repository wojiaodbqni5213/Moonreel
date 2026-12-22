// VGEmu — Windows 桌面实时播放器（Win32 GDI 显示 RGBA 帧 + waveOut 播放 AudioChunk）
// 构建：make vgplayer.exe（产物 build/vgplayer.exe）
// 用法：vgplayer.exe <game_dir> [--story=X.ps3 [--seed-slots]]
// 操作：鼠标左键/空格/回车=确认，右键/Esc=取消，滚轮/上下键=切换选项，Ctrl=按住快进
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <commdlg.h>
#include <mmsystem.h>
#include <shellapi.h>

#include "vgemu/artemis_engine.h"
#include "vgemu/bgi_engine.h"
#include "vgemu/pac_engine.h"
#include "vgemu/advhd_engine.h"
#include "vgemu/cs2_engine.h"
#include "vgemu/generic_engine.h"
#include "vgemu/cmvs_engine.h"
#include "vgemu/siglus_engine.h"
#include "vgemu/sys35.h"
#include "vgemu/sys4.h"
#include "vgemu/krkrz_engine.h"
#include "vgemu/engine.h"
#include "vgemu/krkr_engine.h"
#include "vgemu/ons_engine.h"
#include "vgemu/ps2a_vm.h"
#include "vgemu/tyrano_engine.h"

using namespace vgemu;

namespace {
static GlyphRaster make_glyph_raster() {
#ifdef _WIN32
    struct GdiState {
        HDC dc = nullptr;
        HFONT font = nullptr;
        HBITMAP bmp = nullptr;
        void* bits = nullptr;
        int size = -1, dim_w = 0, dim_h = 0;
        int mode = 0;
    };
    static GdiState st;
    return [](uint32_t code, int size, GlyphBitmap& out) -> bool {
        if (!st.dc) st.dc = CreateCompatibleDC(nullptr);
        if (st.size != size || st.mode != glyph_mode() || !st.bmp) {
            if (st.bmp) { DeleteObject(st.bmp); st.bmp = nullptr; }
            if (st.font) { DeleteObject(st.font); st.font = nullptr; }
            if (glyph_mode() != 0) {
                // 汉化文本用黑体（SimHei）：与汉化补丁 mai.dll / amatsu.dll 的字体一致（原版截图即黑体）
                st.font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                      OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                      DEFAULT_PITCH, L"SimHei");
                if (!st.font)
                    st.font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                          OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                          DEFAULT_PITCH, L"Microsoft YaHei");
                if (!st.font)
                    st.font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                          OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                          DEFAULT_PITCH, L"SimSun");
            } else {
                st.font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, SHIFTJIS_CHARSET,
                                      OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                      FIXED_PITCH | FF_MODERN, L"MS Gothic");
                if (!st.font)
                    st.font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                          OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                          DEFAULT_PITCH, L"MS Gothic");
            }
            // GDI 字体（尤其微软雅黑）在 lfHeight=-size 时实际单元格高度 tmHeight 明显大于 size（如 -28 → 36+），
            // 位图高度按 tmHeight+4 给足，字形大小与原版一致（不再缩字号）；宽度仍按 size+4
            int tm_h = size;
            if (st.font) {
                TEXTMETRICW tm{};
                HGDIOBJ of = SelectObject(st.dc, st.font);
                GetTextMetricsW(st.dc, &tm);
                SelectObject(st.dc, of);
                if (tm.tmHeight > tm_h) tm_h = tm.tmHeight;
            }
            int dim_w = size + 4;
            int dim_h = tm_h + 4;
            st.mode = glyph_mode();
            BITMAPINFO bi;
            std::memset(&bi, 0, sizeof(bi));
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = dim_w;
            bi.bmiHeader.biHeight = -dim_h;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            st.bmp = CreateDIBSection(st.dc, &bi, DIB_RGB_COLORS, &st.bits, nullptr, 0);
            st.size = size;
            st.dim_w = dim_w;
            st.dim_h = dim_h;
        }
        if (!st.bmp) return false;
        wchar_t wc[8] = {0};
        std::string u8 = glyph_code_to_utf8(code);
        if (u8.empty()) return false;
        int wn = MultiByteToWideChar(CP_UTF8, 0, u8.data(), (int)u8.size(), wc, 8);
        if (wn <= 0) return false;
        HGDIOBJ oldbmp = SelectObject(st.dc, st.bmp);
        HGDIOBJ oldfont = SelectObject(st.dc, st.font);
        RECT rc = {0, 0, st.dim_w, st.dim_h};
        HBRUSH black = (HBRUSH)GetStockObject(BLACK_BRUSH);
        FillRect(st.dc, &rc, black);
        SetBkMode(st.dc, TRANSPARENT);
        SetTextColor(st.dc, RGB(255, 255, 255));
        TextOutW(st.dc, 2, 2, wc, wn);
        GdiFlush();
        out.width = st.dim_w;
        out.height = st.dim_h;
        out.alpha.resize((size_t)st.dim_w * (size_t)st.dim_h);
        const uint8_t* px = (const uint8_t*)st.bits;
        for (int i = 0; i < st.dim_w * st.dim_h; ++i) out.alpha[(size_t)i] = px[i * 4 + 1];
        SelectObject(st.dc, oldfont);
        SelectObject(st.dc, oldbmp);
        return true;
    };
#else
    return GlyphRaster();
#endif
}


const int kWidth = 1280;
const int kHeight = 720;

// ---------------- ONS / Tyrano / Artemis 的 Unicode 字形光栅（GDI） ----------------
static SoftGlyphRaster make_unicode_glyph_raster() {
#ifdef _WIN32
    struct GdiState {
        HDC dc = nullptr;
        HFONT font = nullptr;
        HBITMAP bmp = nullptr;
        void* bits = nullptr;
        int size = -1, w = 0, h = 0;
    };
    static GdiState st;
    return [](uint32_t cp, int size, SoftGlyph& out) -> bool {
        if (cp == 0 || cp > 0xFFFF) return false;
        if (!st.dc) st.dc = CreateCompatibleDC(nullptr);
        if (st.size != size || !st.bmp) {
            if (st.bmp) { DeleteObject(st.bmp); st.bmp = nullptr; }
            if (st.font) { DeleteObject(st.font); st.font = nullptr; }
            // 汉化 AVG 常见字体：雅黑 > 黑体 > SimSun（与 vgtest 的测试光栅一致）
            const wchar_t* faces[] = {L"Microsoft YaHei", L"SimHei", L"MS Gothic", L"SimSun"};
            for (const wchar_t* face : faces) {
                st.font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                      OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                      DEFAULT_PITCH, face);
                if (st.font) break;
            }
            int tm_h = size;
            if (st.font) {
                TEXTMETRICW tm{};
                HGDIOBJ of = SelectObject(st.dc, st.font);
                GetTextMetricsW(st.dc, &tm);
                SelectObject(st.dc, of);
                if (tm.tmHeight > tm_h) tm_h = tm.tmHeight;
            }
            st.w = size + 4;
            st.h = tm_h + 4;
            BITMAPINFO bi;
            std::memset(&bi, 0, sizeof(bi));
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = st.w;
            bi.bmiHeader.biHeight = -st.h;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            st.bmp = CreateDIBSection(st.dc, &bi, DIB_RGB_COLORS, &st.bits, nullptr, 0);
            st.size = size;
        }
        if (!st.bmp) return false;
        wchar_t wc[2] = {(wchar_t)cp, 0};
        HGDIOBJ oldbmp = SelectObject(st.dc, st.bmp);
        HGDIOBJ oldfont = SelectObject(st.dc, st.font);
        RECT rc = {0, 0, st.w, st.h};
        HBRUSH black = (HBRUSH)GetStockObject(BLACK_BRUSH);
        FillRect(st.dc, &rc, black);
        SetBkMode(st.dc, TRANSPARENT);
        SetTextColor(st.dc, RGB(255, 255, 255));
        TextOutW(st.dc, 2, 2, wc, 1);
        GdiFlush();
        out.width = st.w;
        out.height = st.h;
        out.alpha.assign((size_t)st.w * (size_t)st.h, 0);
        const uint8_t* px = (const uint8_t*)st.bits;
        for (int i = 0; i < st.w * st.h; ++i) out.alpha[(size_t)i] = px[i * 4 + 1];
        SelectObject(st.dc, oldfont);
        SelectObject(st.dc, oldbmp);
        return true;
    };
#else
    return SoftGlyphRaster();
#endif
}

// ---------------- Krkr 字形光栅（带 face/bold/italic/advance/ascent） ----------------
static KrkrGlyphRaster make_krkr_glyph_raster() {
#ifdef _WIN32
    struct KState {
        HDC dc = nullptr;
        HFONT font = nullptr;
        HBITMAP bmp = nullptr;
        void* bits = nullptr;
        int height = -1, w = 0, h = 0, ascent = 0, advance = 0;
        std::string face;
        bool bold = false, italic = false;
    };
    static KState st;
    return [](uint32_t cp, const std::string& face, int height, bool bold, bool italic, bool antialias,
              KrkrGlyph& out) -> bool {
        if (cp == 0 || cp > 0xFFFF || height <= 0) return false;
        if (!st.dc) st.dc = CreateCompatibleDC(nullptr);
        if (st.height != height || st.face != face || st.bold != bold || st.italic != italic || !st.bmp) {
            if (st.bmp) { DeleteObject(st.bmp); st.bmp = nullptr; }
            if (st.font) { DeleteObject(st.font); st.font = nullptr; }
            wchar_t facew[LF_FACESIZE] = L"MS Gothic";
            if (!face.empty()) {
                int n = MultiByteToWideChar(CP_UTF8, 0, face.c_str(), (int)face.size(), facew, LF_FACESIZE - 1);
                if (n > 0) { facew[n] = 0; } else { wcscpy(facew, L"MS Gothic"); }
            }
            st.font = CreateFontW(-height, 0, 0, 0, bold ? FW_BOLD : FW_NORMAL, italic ? TRUE : FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  antialias ? ANTIALIASED_QUALITY : NONANTIALIASED_QUALITY, DEFAULT_PITCH, facew);
            if (!st.font)
                st.font = CreateFontW(-height, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                      OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                      DEFAULT_PITCH, L"Microsoft YaHei");
            if (!st.font) return false;
            TEXTMETRICW tm{};
            HGDIOBJ of = SelectObject(st.dc, st.font);
            GetTextMetricsW(st.dc, &tm);
            SelectObject(st.dc, of);
            st.w = height * 3;  // 全角字宽最多 2em，留余量
            st.h = tm.tmHeight + 4;
            st.ascent = tm.tmAscent;
            st.advance = tm.tmAveCharWidth;
            BITMAPINFO bi;
            std::memset(&bi, 0, sizeof(bi));
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = st.w;
            bi.bmiHeader.biHeight = -st.h;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            st.bmp = CreateDIBSection(st.dc, &bi, DIB_RGB_COLORS, &st.bits, nullptr, 0);
            st.height = height;
            st.face = face;
            st.bold = bold;
            st.italic = italic;
        }
        if (!st.bmp) return false;
        wchar_t wc[2] = {(wchar_t)cp, 0};
        HGDIOBJ oldbmp = SelectObject(st.dc, st.bmp);
        HGDIOBJ oldfont = SelectObject(st.dc, st.font);
        RECT rc = {0, 0, st.w, st.h};
        HBRUSH black = (HBRUSH)GetStockObject(BLACK_BRUSH);
        FillRect(st.dc, &rc, black);
        SetBkMode(st.dc, TRANSPARENT);
        SetTextColor(st.dc, RGB(255, 255, 255));
        TextOutW(st.dc, 0, 2, wc, 1);
        GdiFlush();
        // 量出实际墨迹范围，收紧到字形外框（krkr 需要 origin/advance）
        SIZE sz{};
        GetTextExtentPoint32W(st.dc, wc, 1, &sz);
        out.width = st.w;
        out.height = st.h;
        out.origin_x = 0;
        out.origin_y = 0;
        out.advance = sz.cx;  // 全角通常 = height
        out.ascent = st.ascent;
        out.alpha.assign((size_t)st.w * (size_t)st.h, 0);
        const uint8_t* px = (const uint8_t*)st.bits;
        for (int i = 0; i < st.w * st.h; ++i) out.alpha[(size_t)i] = px[i * 4 + 1];
        SelectObject(st.dc, oldfont);
        SelectObject(st.dc, oldbmp);
        return true;
    };
#else
    return KrkrGlyphRaster();
#endif
}


// ---------------- KrkrZ（何度目かのはじめまして）字形光栅（GDI glyph outline） ----------------
static KrkrzEngine::GlyphRaster make_krkrz_engine_glyph_raster() {
#ifdef _WIN32
    return [](uint32_t codepoint, int size, KrkrzEngine::Glyph& out) -> bool {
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
        if (need > 0 && need < (1u << 24)) {
            std::vector<uint8_t> buf(need);
            if (GetGlyphOutlineW(hdc, wc[0], GGO_GRAY8_BITMAP, &gm, need, buf.data(), &mat) != GDI_ERROR) {
                int bw = (int)((gm.gmBlackBoxX + 3) & ~3);
                out.width = (int)gm.gmBlackBoxX;
                out.height = (int)gm.gmBlackBoxY;
                out.advance = advance;
                out.alpha.assign((size_t)out.width * out.height, 0);
                for (int y = 0; y < out.height; ++y)
                    for (int x = 0; x < out.width; ++x) {
                        uint8_t v = buf[(size_t)y * bw + x];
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
#else
    return KrkrzEngine::GlyphRaster();
#endif
}

// ---------------- 音频输出（waveOut，独立线程 + 环形缓冲，8 块 16ms 轮转） ----------------
struct AudioOut {
    HWAVEOUT hwo = nullptr;
    static const int kBuffers = 8;
    static const int kChunkFrames = 706;  // 16ms @ 44100Hz
    std::vector<short> bufs[kBuffers];
    WAVEHDR hdr[kBuffers];
    bool in_use[kBuffers] = {};
    bool prepared[kBuffers] = {};
    std::deque<short> pending;  // 交错立体声样本（cs 保护）
    CRITICAL_SECTION cs{};
    bool cs_init = false;
    HANDLE ev = nullptr;
    HANDLE thread = nullptr;
    volatile bool quit = false;
    int sample_rate = 44100;
    int channels = 2;
    bool started = false;
    bool starved = false;
    volatile LONG underruns = 0;
    // 外置主音量（辅助）：0..100，只衰减不放大；游戏内音量/静音仍以游戏自身为准
    volatile LONG volume = 100;

    static DWORD WINAPI thread_proc(LPVOID p) {
        static_cast<AudioOut*>(p)->worker();
        return 0;
    }

    bool open(int rate, int ch) {
        sample_rate = rate > 0 ? rate : 44100;
        channels = ch > 0 ? ch : 2;
        WAVEFORMATEX wf{};
        wf.wFormatTag = WAVE_FORMAT_PCM;
        wf.nChannels = (WORD)channels;
        wf.nSamplesPerSec = (DWORD)sample_rate;
        wf.wBitsPerSample = 16;
        wf.nBlockAlign = (WORD)(channels * 2);
        wf.nAvgBytesPerSec = wf.nSamplesPerSec * wf.nBlockAlign;
        if (waveOutOpen(&hwo, WAVE_MAPPER, &wf, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
            hwo = nullptr;
            return false;
        }
        for (int i = 0; i < kBuffers; ++i) {
            bufs[i].assign((size_t)kChunkFrames * channels, 0);
            std::memset(&hdr[i], 0, sizeof(hdr[i]));
            hdr[i].lpData = (LPSTR)bufs[i].data();
            hdr[i].dwBufferLength = (DWORD)(bufs[i].size() * sizeof(short));
            in_use[i] = false;
            prepared[i] = false;
        }
        InitializeCriticalSection(&cs);
        cs_init = true;
        ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        quit = false;
        thread = CreateThread(nullptr, 0, thread_proc, this, 0, nullptr);
        return true;
    }

    // 主线程调用：把一帧的 PCM 放进队列并唤醒音频线程
    void push(const AudioChunk& chunk) {
        if (!hwo || chunk.pcm.empty()) return;
        EnterCriticalSection(&cs);
        size_t max_pending = (size_t)sample_rate * (size_t)channels / 2;  // 最多 500ms
        const LONG vol = volume;
        if (vol >= 100) {
            pending.insert(pending.end(), chunk.pcm.begin(), chunk.pcm.end());
        } else if (vol <= 0) {
            pending.insert(pending.end(), chunk.pcm.size(), (short)0);
        } else {
            for (int16_t s : chunk.pcm) pending.push_back((short)((int)s * vol / 100));
        }
        while (pending.size() > max_pending) pending.pop_front();
        LeaveCriticalSection(&cs);
        if (ev) SetEvent(ev);
    }

    // 音频线程：独立于渲染节奏持续喂 waveOut，渲染/加载卡顿不会直接造成断流
    void worker() {
        const size_t need = (size_t)kChunkFrames * (size_t)channels;
        while (!quit) {
            for (int i = 0; i < kBuffers; ++i) {
                if (in_use[i] && (hdr[i].dwFlags & WHDR_DONE)) {
                    if (prepared[i]) {
                        waveOutUnprepareHeader(hwo, &hdr[i], sizeof(hdr[i]));
                        prepared[i] = false;
                    }
                    hdr[i].dwFlags = 0;
                    in_use[i] = false;
                }
            }
            size_t avail;
            EnterCriticalSection(&cs);
            avail = pending.size();
            LeaveCriticalSection(&cs);
            if (avail < need) {
                if (started && !starved) {
                    bool any = false;
                    for (int i = 0; i < kBuffers; ++i) any = any || in_use[i];
                    if (!any) {
                        InterlockedIncrement(&underruns);
                        starved = true;
                    }
                }
                WaitForSingleObject(ev, 2);
                continue;
            }
            // 起播前预缓冲 2 块（约 32ms）吸收抖动
            if (!started && avail < need * 2) {
                WaitForSingleObject(ev, 2);
                continue;
            }
            int slot = -1;
            for (int i = 0; i < kBuffers; ++i)
                if (!in_use[i]) { slot = i; break; }
            if (slot < 0) {
                WaitForSingleObject(ev, 2);
                continue;
            }
            EnterCriticalSection(&cs);
            if (pending.size() < need) {
                LeaveCriticalSection(&cs);
                WaitForSingleObject(ev, 2);
                continue;
            }
            for (size_t k = 0; k < need; ++k) bufs[slot][k] = pending.front(), pending.pop_front();
            LeaveCriticalSection(&cs);
            std::memset(&hdr[slot], 0, sizeof(hdr[slot]));
            hdr[slot].lpData = (LPSTR)bufs[slot].data();
            hdr[slot].dwBufferLength = (DWORD)(need * sizeof(short));
            if (waveOutPrepareHeader(hwo, &hdr[slot], sizeof(hdr[slot])) == MMSYSERR_NOERROR) {
                prepared[slot] = true;
                waveOutWrite(hwo, &hdr[slot], sizeof(hdr[slot]));
                in_use[slot] = true;
                started = true;
                starved = false;
            } else {
                Sleep(1);
            }
        }
    }

    void pump() {}  // 输出由音频线程负责

    void close() {
        if (!hwo) return;
        quit = true;
        if (ev) SetEvent(ev);
        if (thread) {
            WaitForSingleObject(thread, 2000);
            CloseHandle(thread);
            thread = nullptr;
        }
        if (ev) {
            CloseHandle(ev);
            ev = nullptr;
        }
        waveOutReset(hwo);
        for (int i = 0; i < kBuffers; ++i) {
            if (prepared[i]) {
                waveOutUnprepareHeader(hwo, &hdr[i], sizeof(hdr[i]));
                prepared[i] = false;
            }
            in_use[i] = false;
        }
        waveOutClose(hwo);
        hwo = nullptr;
        if (cs_init) {
            DeleteCriticalSection(&cs);
            cs_init = false;
        }
    }
};

// ---------------- 播放器状态 ----------------
struct Player {
    CmvsEngine* cmvs = nullptr;  // CMVS 专用（可为空）
    Ps2aVm* vm = nullptr;        // CMVS 虚拟机的按键通道（可为空）
    IEngine* eng = nullptr;      // 通用引擎（CMVS 自己也算通用引擎）
    HWND hwnd = nullptr;
    bool running = true;
    HCURSOR game_cursor = nullptr;
    int client_w = kWidth, client_h = kHeight;
    int src_w = kWidth, src_h = kHeight;  // 脚本坐标系尺寸（随引擎不同）
    int frame_w = kWidth, frame_h = kHeight;
    std::vector<uint32_t> bgra;
    AudioOut* audio = nullptr;   // 外置主音量控制（F11/F12 调节，F10 静音）
    int volume = 100;
    int volume_before_mute = 100;
    // 触屏/鼠标：按下与抬起分别记录，抬起时才算一次点击（与触摸一致）
    bool left_down = false;
    int down_x = 0, down_y = 0;
    bool ctrl_skip = false;
};

Player* g_player = nullptr;

void update_player_title(HWND hwnd, int volume) {
    wchar_t title[160];
    _snwprintf(title, 159, L"VGEmu 播放器 — 外置音量 %d%%%s（游戏内设置优先，F11/F12 调节，F10 静音）",
               volume, volume == 0 ? L" 已静音" : L"");
    title[159] = 0;
    if (hwnd) SetWindowTextW(hwnd, title);
}

void apply_player_volume(Player* p, int v) {
    if (!p) return;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    p->volume = v;
    if (v > 0) p->volume_before_mute = v;
    if (p->audio) p->audio->volume = v;
    update_player_title(p->hwnd, v);
}

void to_script_coords(int cx, int cy, int& sx, int& sy) {
    Player* p = g_player;
    if (!p) { sx = cx; sy = cy; return; }
    int cw = p->client_w > 0 ? p->client_w : kWidth;
    int ch = p->client_h > 0 ? p->client_h : kHeight;
    int sw = p->src_w > 0 ? p->src_w : kWidth;
    int sh = p->src_h > 0 ? p->src_h : kHeight;
    sx = (int)((int64_t)cx * sw / cw);
    sy = (int)((int64_t)cy * sh / ch);
}

// 指针移动：CMVS 走 vm->set_pointer，其余引擎走 IEngine::set_pointer（触屏与鼠标同路径）
void pointer_move(int cx, int cy) {
    Player* p = g_player;
    if (!p || !p->eng) return;
    int sx, sy;
    to_script_coords(cx, cy, sx, sy);
    p->eng->set_pointer(sx, sy);
}

void pointer_button(int cx, int cy, int action, bool down) {
    Player* p = g_player;
    if (!p || !p->eng) return;
    int sx, sy;
    to_script_coords(cx, cy, sx, sy);
    p->eng->set_pointer(sx, sy);
    if (p->vm) {
        // CMVS：0=确认 1=取消 6=手势菜单
        p->vm->press(action, down);
        if (action == 1) p->vm->press(6, down);
        return;
    }
    p->eng->input(action, down);
}

// 键盘动作：0=确认 1=取消 8=快进（按住 Ctrl）
void key_action(int action, bool down) {
    Player* p = g_player;
    if (!p || !p->eng) return;
    if (p->vm) {
        p->vm->press(action, down);
        return;
    }
    if (action == 8) {
        // 通用引擎：Ctrl 按住 = 自动快进
        p->ctrl_skip = down;
        if (auto* o = dynamic_cast<OnsEngine*>(p->eng)) o->set_auto_click(down);
        else if (auto* a = dynamic_cast<ArtemisEngine*>(p->eng)) a->set_auto_click(down);
        else if (auto* t = dynamic_cast<TyranoEngine*>(p->eng)) t->set_auto_click(down);
        else if (auto* g = dynamic_cast<GenericEngine*>(p->eng)) g->set_auto_click(down);
        else if (auto* sg = dynamic_cast<SiglusEngine*>(p->eng)) sg->set_auto_click(down);
        else if (auto* c2 = dynamic_cast<Cs2Engine*>(p->eng)) c2->set_auto_click(down);
        else if (auto* s35 = dynamic_cast<Sys35Engine*>(p->eng)) s35->set_auto_click(down);
        else if (auto* s4 = dynamic_cast<Sys4Engine*>(p->eng)) s4->set_auto_click(down);
        return;
    }
    p->eng->input(action, down);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    Player* p = g_player;
    switch (msg) {
        case WM_SETCURSOR:
            if (p && p->game_cursor) {
                SetCursor(p->game_cursor);
                return TRUE;
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (p) p->running = false;
            PostQuitMessage(0);
            return 0;
        case WM_SIZE:
            if (p) {
                p->client_w = LOWORD(lp);
                p->client_h = HIWORD(lp);
            }
            return 0;
        case WM_MOUSEMOVE:
            pointer_move((short)LOWORD(lp), (short)HIWORD(lp));
            return 0;
        case WM_LBUTTONDOWN:
            if (p) {
                p->left_down = true;
                p->down_x = (short)LOWORD(lp);
                p->down_y = (short)HIWORD(lp);
                SetCapture(hwnd);  // 触屏/拖出窗口也能收到抬起事件
                pointer_button(p->down_x, p->down_y, 0, true);
            }
            return 0;
        case WM_LBUTTONUP:
            if (p) {
                p->left_down = false;
                ReleaseCapture();
                pointer_button((short)LOWORD(lp), (short)HIWORD(lp), 0, false);
            }
            return 0;
        case WM_RBUTTONDOWN:
            pointer_button((short)LOWORD(lp), (short)HIWORD(lp), 1, true);
            return 0;
        case WM_RBUTTONUP:
            pointer_button((short)LOWORD(lp), (short)HIWORD(lp), 1, false);
            return 0;
        case WM_MOUSEWHEEL: {
            if (p && p->eng) {
                // CMVS 的滚轮映射到功能动作；通用引擎滚轮 = 上/下（历史记录/选择）
                int delta = GET_WHEEL_DELTA_WPARAM(wp);
                if (p->vm) {
                    static const int up_actions[] = {10, 16, 23};
                    static const int down_actions[] = {17, 24, 20};
                    const int* acts = delta > 0 ? up_actions : down_actions;
                    for (int i = 0; i < 3; ++i) {
                        p->vm->press(acts[i], true);
                        p->vm->press(acts[i], false);
                    }
                } else {
                    int action = delta > 0 ? 2 : 3;
                    p->eng->input(action, true);
                    p->eng->input(action, false);
                }
            }
            return 0;
        }
        case WM_KEYDOWN: {
            // 外置音量辅助键：F11/加号 增大，F12/减号 减小，F10 静音切换（不影响游戏内音量设置）
            if (p && !(lp & (1 << 30))) {
                if (wp == VK_F11 || wp == VK_ADD || wp == VK_OEM_PLUS) {
                    apply_player_volume(p, p->volume + 5);
                    return 0;
                }
                if (wp == VK_F12 || wp == VK_SUBTRACT || wp == VK_OEM_MINUS) {
                    apply_player_volume(p, p->volume - 5);
                    return 0;
                }
                if (wp == VK_F10) {
                    apply_player_volume(p, p->volume > 0 ? 0 : (p->volume_before_mute > 0 ? p->volume_before_mute : 100));
                    return 0;
                }
            }
            if (p && p->vm) {
                // F1..F12 → 功能键（工具栏按钮 1..12；0x34e 读取）
                if (wp >= VK_F1 && wp <= VK_F12) {
                    if (!(lp & (1 << 30))) p->vm->press_function_key((int)(wp - VK_F1 + 1));
                    return 0;
                }
                int action = -1;
                switch (wp) {
                    case VK_SPACE: case VK_RETURN: action = 0; break;
                    case VK_ESCAPE: action = 1; break;
                    case VK_UP: action = 2; break;
                    case VK_DOWN: action = 3; break;
                    case VK_CONTROL: action = 8; break;  // 按住快进
                    case VK_F9: action = 9; break;  // Siglus 循环字体
                    default: break;
                }
                if (action >= 0 && !(lp & (1 << 30))) p->vm->press(action, true);
            } else if (p && p->eng) {
                int action = -1;
                switch (wp) {
                    case VK_SPACE: case VK_RETURN: action = 0; break;
                    case VK_ESCAPE: action = 1; break;
                    case VK_UP: case VK_PRIOR: action = 2; break;
                    case VK_DOWN: case VK_NEXT: action = 3; break;
                    case VK_CONTROL: action = 8; break;  // 按住快进
                    case VK_F9: action = 9; break;       // Siglus 循环字体（其它引擎忽略）
                    default: break;
                }
                if (action >= 0 && !(lp & (1 << 30))) key_action(action, true);
            }
            return 0;
        }
        case WM_KEYUP: {
            if (p && p->vm) {
                int action = -1;
                switch (wp) {
                    case VK_SPACE: case VK_RETURN: action = 0; break;
                    case VK_ESCAPE: action = 1; break;
                    case VK_UP: action = 2; break;
                    case VK_DOWN: action = 3; break;
                    case VK_CONTROL: action = 8; break;
                    case VK_F9: action = 9; break;  // Siglus 循环字体
                    default: break;
                }
                if (action >= 0) p->vm->press(action, false);
            } else if (p && p->eng) {
                int action = -1;
                switch (wp) {
                    case VK_SPACE: case VK_RETURN: action = 0; break;
                    case VK_ESCAPE: action = 1; break;
                    case VK_UP: case VK_PRIOR: action = 2; break;
                    case VK_DOWN: case VK_NEXT: action = 3; break;
                    case VK_CONTROL: action = 8; break;
                    case VK_F9: action = 9; break;
                    default: break;
                }
                if (action >= 0) key_action(action, false);
            }
            return 0;
        }
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    // GUI 子系统（-mwindows）：不弹控制台窗口，避免黑框盖住游戏窗口/抢焦点
    int argc = 0;
    wchar_t** wargv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::string> args;
    for (int i = 0; i < argc; ++i) {
        int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s((size_t)(n > 0 ? n - 1 : 0), '\0');
        if (n > 1) WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, &s[0], n, nullptr, nullptr);
        args.push_back(std::move(s));
    }
    if (wargv) LocalFree(wargv);
    // 不传游戏目录时默认用本机路径（方便直接双击/快捷方式启动）
    std::string game_dir = "D:/幸福噩梦/ハピメア";
    std::string story;
    std::string engine_id;  // --engine=ons / artemis / tyrano / krkr / cmvs
    bool seed = false;
    int exit_after_sec = 0;
    int start_volume = 100;  // 外置主音量（--volume=0..100，仅衰减/辅助）
    for (size_t i = 1; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a.rfind("--story=", 0) == 0) story = a.substr(8);
        else if (a.rfind("--engine=", 0) == 0) engine_id = a.substr(9);
        else if (a == "--seed-slots") seed = true;
        else if (a.rfind("--seconds=", 0) == 0) exit_after_sec = atoi(a.c_str() + 10);
        else if (a.rfind("--volume=", 0) == 0) start_volume = atoi(a.c_str() + 9);
        else if (a == "--mute") start_volume = 0;
        else if (!a.empty() && a[0] != '-') game_dir = a;
    }
    if (start_volume < 0) start_volume = 0;
    if (start_volume > 100) start_volume = 100;

    GameSource src = make_dir_source(game_dir);
    // 未指定引擎时按指纹自动挑最匹配的（CMVS 优先，其次 ONS/Artemis/Tyrano/Krkr）
    if (engine_id.empty()) {
        // generic 放最后：probe 分数 <=20，只有专用引擎都不认识时才兜底
        static const char* order[] = {"cmvs", "artemis", "ons", "tyrano", "krkr", "krkrz", "siglus", "cs2", "sys4", "sys35", "bgi", "pac", "advhd", "generic"};
        auto best_of = [&](const GameSource& s, int* score_out) -> std::string {
            std::string best_id;
            int best = -1;
            for (const char* id : order) {
                auto probe_eng = EngineRegistry::instance().create(id);
                if (!probe_eng) continue;
                int score = probe_eng->probe(s);
                if (score > best) { best = score; best_id = id; }
            }
            if (score_out) *score_out = best;
            return best_id;
        };
        int best = 0;
        engine_id = best_of(src, &best);
        // 整包目录常多套一层（如 【Ty】xxx/【Ty】xxx/root.pfs）：整包探测无果时再看一级子目录
        if (best <= 0) {
            std::vector<std::string> subs;
            // 用宽字符 API 遍历：游戏目录常含中文，ANSI 版本会因代码页失配而找不到
            std::wstring wdir;
            {
                int n = MultiByteToWideChar(CP_UTF8, 0, game_dir.c_str(), -1, nullptr, 0);
                wdir.assign((size_t)(n > 0 ? n - 1 : 0), L'\0');
                if (n > 1) MultiByteToWideChar(CP_UTF8, 0, game_dir.c_str(), -1, &wdir[0], n);
            }
            WIN32_FIND_DATAW fd;
            std::wstring pattern = wdir + L"/*";
            HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
            if (h != INVALID_HANDLE_VALUE) {
                do {
                    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                        std::wstring n = fd.cFileName;
                        if (n == L"." || n == L"..") continue;
                        if (!n.empty() && n[0] == L'.') continue;
                        int need = WideCharToMultiByte(CP_UTF8, 0, n.c_str(), -1, nullptr, 0, nullptr, nullptr);
                        std::string sn((size_t)(need > 0 ? need - 1 : 0), '\0');
                        if (need > 1) WideCharToMultiByte(CP_UTF8, 0, n.c_str(), -1, &sn[0], need, nullptr, nullptr);
                        subs.push_back(game_dir + "/" + sn);
                    }
                } while (FindNextFileW(h, &fd));
                FindClose(h);
            }
            for (const auto& sub : subs) {
                GameSource s2 = make_dir_source(sub);
                int sc = 0;
                std::string id = best_of(s2, &sc);
                std::fprintf(stderr, "[auto] sub %s -> %s probe=%d\n", sub.c_str(), id.c_str(), sc);
                if (sc > best) {
                    best = sc;
                    engine_id = id;
                    src = s2;
                    game_dir = sub;
                }
            }
        }
        if (best <= 0) engine_id = "generic";
        std::fprintf(stderr, "[auto] pick engine=%s (probe=%d) dir=%s\n", engine_id.c_str(), best, game_dir.c_str());
    }

    auto eng = EngineRegistry::instance().create(engine_id);
    if (!eng) {
        std::fprintf(stderr, "engine %s not registered\n", engine_id.c_str());
        return 1;
    }
    CmvsEngine* cmvs = dynamic_cast<CmvsEngine*>(eng.get());
    OnsEngine* ons = dynamic_cast<OnsEngine*>(eng.get());
    ArtemisEngine* artemis = dynamic_cast<ArtemisEngine*>(eng.get());
    TyranoEngine* tyrano = dynamic_cast<TyranoEngine*>(eng.get());
    KrkrEngine* krkr = dynamic_cast<KrkrEngine*>(eng.get());
    GenericEngine* generic = dynamic_cast<GenericEngine*>(eng.get());
    SiglusEngine* siglus = dynamic_cast<SiglusEngine*>(eng.get());
    Cs2Engine* cs2 = dynamic_cast<Cs2Engine*>(eng.get());
    Sys35Engine* sys35 = dynamic_cast<Sys35Engine*>(eng.get());
    Sys4Engine* sys4 = dynamic_cast<Sys4Engine*>(eng.get());
    KrkrzEngine* krkrz = dynamic_cast<KrkrzEngine*>(eng.get());
    BgiEngine* bgi = dynamic_cast<BgiEngine*>(eng.get());
    PacEngine* pac = dynamic_cast<PacEngine*>(eng.get());
    AdvhdEngine* advhd = dynamic_cast<AdvhdEngine*>(eng.get());
    if (cmvs) {
        if (!story.empty()) cmvs->set_story_override(story, seed);
        // 真实交互时关闭自动点击/自动选按钮
        if (cmvs->vm()) cmvs->vm()->auto_click = false;
        cmvs->set_glyph_raster(make_glyph_raster());
    }
    if (ons) ons->set_glyph_raster(make_unicode_glyph_raster());
    if (artemis) artemis->set_glyph_raster(make_unicode_glyph_raster());
    if (tyrano) tyrano->set_glyph_raster(make_unicode_glyph_raster());
    if (krkr) krkr->set_glyph_raster(make_krkr_glyph_raster());
    if (generic) generic->set_glyph_raster(make_unicode_glyph_raster());
    if (cs2) cs2->set_glyph_raster(make_unicode_glyph_raster());
    if (sys35) sys35->set_glyph_raster(make_unicode_glyph_raster());
    if (sys4) sys4->set_glyph_raster(make_unicode_glyph_raster());
    if (krkrz) krkrz->set_glyph_raster(make_krkrz_engine_glyph_raster());
    if (bgi) bgi->set_glyph_raster(make_unicode_glyph_raster());
    if (pac) pac->set_glyph_raster(make_unicode_glyph_raster());
    if (advhd) advhd->set_glyph_raster(make_unicode_glyph_raster());
    // siglus：Windows 下引擎内置按字体名的 GDI 光栅（换字体生效）；保持默认即可
    std::string err;
    if (!eng->start(src, &err)) {
        std::fprintf(stderr, "start FAIL: %s\n", err.c_str());
        return 1;
    }
    if (bgi) {
        // Round 9 (bgi-dev): 3-slot BGI disk saves. VGEMU_SAVE_DIR overrides;
        // default is %LOCALAPPDATA%\\VGEmu\\saves\\bgi (never the game folder).
        std::string sdir;
        if (const char* e = std::getenv("VGEMU_SAVE_DIR"); e && *e) sdir = e;
        else {
            char b[MAX_PATH] = {0};
            if (GetEnvironmentVariableA("LOCALAPPDATA", b, MAX_PATH)) sdir = std::string(b) + "\\VGEmu\\saves\\bgi";
        }
        if (!sdir.empty()) bgi->set_save_dir(sdir);
    }
    if (cmvs && cmvs->vm()) {
        cmvs->vm()->auto_click = false;
        // 0x13d 字体选择对话框：当前字体名（Shift-JIS）→ ChooseFontW → 新字体名（Shift-JIS）
    cmvs->vm()->font_dialog_cb = [](const std::string& cur) -> std::string {
        wchar_t curw[LF_FACESIZE] = L"MS Gothic";
        if (!cur.empty())
            MultiByteToWideChar(932, 0, cur.data(), (int)cur.size(), curw, LF_FACESIZE - 1);
        curw[LF_FACESIZE - 1] = 0;
        LOGFONTW lf{};
        lf.lfCharSet = DEFAULT_CHARSET;
        wcsncpy(lf.lfFaceName, curw, LF_FACESIZE - 1);
        CHOOSEFONTW cf{};
        cf.lStructSize = sizeof(cf);
        cf.lpLogFont = &lf;
        cf.Flags = CF_SCREENFONTS | CF_INITTOLOGFONTSTRUCT | CF_NOVERTFONTS | CF_FORCEFONTEXIST;
        if (!ChooseFontW(&cf)) return std::string();
        char sj[64] = {0};
        int n = WideCharToMultiByte(932, 0, lf.lfFaceName, -1, sj, sizeof(sj) - 1, nullptr, nullptr);
        if (n <= 1) return std::string();
        return std::string(sj, (size_t)(n - 1));
    };
    }

    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorA(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = L"VGEmuPlayer";
    RegisterClassW(&wc);
    RECT rc = {0, 0, kWidth, kHeight};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = CreateWindowW(L"VGEmuPlayer", L"VGEmu 播放器", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                              CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr,
                              wc.hInstance, nullptr);
    if (!hwnd) {
        std::fprintf(stderr, "CreateWindow failed\n");
        return 1;
    }
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    Player player;
    player.cmvs = cmvs;
    player.vm = cmvs ? cmvs->vm() : nullptr;
    player.eng = eng.get();
    player.hwnd = hwnd;
    player.bgra.assign((size_t)kWidth * kHeight, 0);
    g_player = &player;

    AudioOut audio;
    if (!audio.open(44100, 2)) {
        std::fprintf(stderr, "warning: waveOutOpen failed (no audio output device?), running silently\n");
    }
    player.audio = &audio;
    player.volume_before_mute = start_volume > 0 ? start_volume : 100;
    apply_player_volume(&player, start_volume);

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = kWidth;
    bmi.bmiHeader.biHeight = -kHeight;  // 顶向下
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    // 帧尺寸随引擎变化（CMVS 1280×720 / ONS 800×450 / Artemis 1920×1080），这里记最近一次的尺寸
    int cur_fw = kWidth, cur_fh = kHeight;
    // 提高定时器精度到 1ms（否则 Sleep(1) 实际 ~15.6ms，音频会周期性断流）
    timeBeginPeriod(1);

    LARGE_INTEGER freq, last;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&last);
    double acc = 0.0;
    // 每步引擎固定混音 706 帧 @44100Hz（16ms），步进周期必须与之一致，否则音频生成速度 < 播放速度会不断欠载
    const double frame_sec = (double)AudioOut::kChunkFrames / 44100.0;
    int shown_frames = 0;
    uint64_t total_steps = 0;
    double elapsed_sec = 0.0;
    double t_step = 0.0, t_conv = 0.0, t_blit = 0.0;
    Frame frame;
    AudioChunk chunk;

    while (player.running) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) player.running = false;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (!player.running) break;
        // 0x99 鼠标指针样式：按脚本设置的 cursor_id 加载 data/icon/0X.cur
        {
            static int last_cursor_id = -1;
            if (player.vm && player.vm->cursor_id != last_cursor_id) {
                last_cursor_id = player.vm->cursor_id;
                wchar_t dir[512] = L"";
                MultiByteToWideChar(CP_UTF8, 0, game_dir.c_str(), -1, dir, 511);
                wchar_t path[600] = L"";
                HCURSOR hc = nullptr;
                if (last_cursor_id >= 1 && last_cursor_id <= 5) {
                    _snwprintf(path, 599, L"%ls/data/icon/0%d.cur", dir, last_cursor_id);
                    path[599] = 0;
                    hc = LoadCursorFromFileW(path);
                    if (!hc) hc = (HCURSOR)LoadImageW(nullptr, path, IMAGE_CURSOR, 0, 0, LR_LOADFROMFILE);
                } else {
                    // 0（デフォルト）= 系统箭头指针，不使用游戏内角色光标
                    hc = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
                }
                if (std::getenv("VG_DBG_CURSOR")) {
                    char u8[1200] = {0};
                    WideCharToMultiByte(CP_UTF8, 0, path, -1, u8, sizeof(u8) - 1, nullptr, nullptr);
                    std::fprintf(stderr, "[cursor] id=%d path=%s attr=%lu hc=%p\n", last_cursor_id, u8,
                                 (unsigned long)GetFileAttributesW(path), (void*)hc);
                }
                if (hc) {
                    player.game_cursor = hc;
                    SetClassLongPtrW(hwnd, GCLP_HCURSOR, (LONG_PTR)hc);
                    SetCursor(hc);
                }
            }
        }

        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        double dt = (double)(now.QuadPart - last.QuadPart) / (double)freq.QuadPart;
        last = now;
        if (dt > 0.25) dt = 0.25;
        acc += dt;
        elapsed_sec += dt;
        if (exit_after_sec > 0 && elapsed_sec >= exit_after_sec) player.running = false;
        int ran = 0;
        while (acc >= frame_sec && ran < 4) {
            acc -= frame_sec;
            ++ran;
            LARGE_INTEGER a0, a1;
            QueryPerformanceCounter(&a0);
            bool step_ok = eng->step(frame, chunk);
            QueryPerformanceCounter(&a1);
            t_step += (double)(a1.QuadPart - a0.QuadPart) / (double)freq.QuadPart;
            if (!step_ok) {
                std::fprintf(stderr, "step FAIL: %s\n", eng->last_error().c_str());
                player.running = false;
                break;
            }
            // 脚本请求退出（标题/配置页的「ゲーム終了」、脚本正常结束）
            bool exited = false;
            if (cmvs) exited = cmvs->exited();
            else if (ons) exited = ons->exited();
            else if (artemis) exited = artemis->exited();
            else if (tyrano) exited = tyrano->exited();
            else if (krkr) exited = krkr->exited();
            else if (generic) exited = generic->exited();
            else if (siglus) exited = siglus->exited();
            else if (cs2) exited = cs2->exited();
            else if (sys35) exited = sys35->exited();
            else if (sys4) exited = sys4->exited();
            else if (krkrz) exited = krkrz->exited();
            else if (bgi) exited = bgi->exited();
            else if (pac) exited = pac->exited();
            else if (advhd) exited = advhd->exited();
            if (exited) {
                player.running = false;
                break;
            }
            // 帧尺寸同步（ONS 800×450 / Artemis 1920×1080 / CMVS 1280×720）
            if (frame.width > 0 && frame.height > 0 &&
                (frame.width != player.frame_w || frame.height != player.frame_h)) {
                player.frame_w = frame.width;
                player.frame_h = frame.height;
                player.src_w = frame.width;
                player.src_h = frame.height;
            }
            audio.push(chunk);
            ++shown_frames;
            if (player.vm) total_steps = player.vm->steps;
        }
        if (ran > 0 && player.running) {
            int fw = player.frame_w > 0 ? player.frame_w : kWidth;
            int fh = player.frame_h > 0 ? player.frame_h : kHeight;
            size_t npx = (size_t)fw * (size_t)fh;
            if (player.bgra.size() < npx) player.bgra.resize(npx, 0);
            if (fw != cur_fw || fh != cur_fh) {  // 尺寸变了，重建 DIB 描述
                cur_fw = fw;
                cur_fh = fh;
                player.bgra.assign(npx, 0);
                bmi.bmiHeader.biWidth = fw;
                bmi.bmiHeader.biHeight = -fh;
            }
            // RGBA -> BGRA（GDI 32bpp BI_RGB 内存字节序 B,G,R,A）并显示最新一帧
            LARGE_INTEGER c0, c1, b0, b1;
            QueryPerformanceCounter(&c0);
            const uint8_t* src_px = frame.rgba.data();
            size_t src_n = frame.rgba.size() / 4;
            if (src_n > npx) src_n = npx;
            for (size_t i = 0; i < src_n; ++i) {
                const uint8_t* s = &src_px[i * 4];
                player.bgra[i] = ((uint32_t)s[2]) | ((uint32_t)s[1] << 8) | ((uint32_t)s[0] << 16) |
                                 ((uint32_t)s[3] << 24);
            }
            QueryPerformanceCounter(&c1);
            t_conv += (double)(c1.QuadPart - c0.QuadPart) / (double)freq.QuadPart;
            QueryPerformanceCounter(&b0);
            HDC hdc = GetDC(hwnd);
            RECT crc;
            GetClientRect(hwnd, &crc);
            SetStretchBltMode(hdc, COLORONCOLOR);
            StretchDIBits(hdc, 0, 0, crc.right - crc.left, crc.bottom - crc.top, 0, 0, fw, fh,
                          player.bgra.data(), &bmi, DIB_RGB_COLORS, SRCCOPY);
            ReleaseDC(hwnd, hdc);
            QueryPerformanceCounter(&b1);
            t_blit += (double)(b1.QuadPart - b0.QuadPart) / (double)freq.QuadPart;
        }
        audio.pump();
        if (ran == 0) Sleep(1);
    }

    timeEndPeriod(1);
    audio.close();
    g_player = nullptr;
    std::printf("player exit: engine=%s frames=%d steps=%llu audio=%s underruns=%d elapsed=%.2fs avg_step=%.2fms avg_conv=%.2fms avg_blit=%.2fms\n",
                engine_id.c_str(), shown_frames, (unsigned long long)total_steps, audio.hwo ? "on" : "OFF",
                (int)audio.underruns, elapsed_sec,
                shown_frames ? t_step * 1000.0 / shown_frames : 0.0,
                shown_frames ? t_conv * 1000.0 / shown_frames : 0.0,
                shown_frames ? t_blit * 1000.0 / shown_frames : 0.0);
    if (shown_frames > 0 && cmvs) {
        double n = (double)shown_frames;
        std::printf("  engine breakdown: vm=%.2fms events=%.2fms render=%.2fms mix=%.2fms\n", cmvs->prof_vm * 1000.0 / n,
                    cmvs->prof_events * 1000.0 / n, cmvs->prof_render * 1000.0 / n, cmvs->prof_mix * 1000.0 / n);
    }
    return 0;
}
