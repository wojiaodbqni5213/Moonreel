// VGEmu — sys35 (AliceSoft System35/39) standalone harness.
// Build (Git Bash):
//   export PATH=/g/dev/w64devkit/bin:$PATH
//   g++ -std=c++17 -O2 -I../../core/include -I../../core/third_party/libwebp/src \
//       sys35_ain.cpp sys35_ald.cpp sys35_cg.cpp sys35_engine.cpp sys35_vm.cpp \
//       sys35_vm2.cpp sys35_vm3.cpp harness_sys35.cpp /g/VGEmu/core/build/*.o \
//       -lgdi32 -lpowrprof -municode -o harness_sys35.exe
// Usage:
//   harness_sys35 <game-dir> [--frames=N] [--auto] [--shot=PATH] [--shot-at=N:PATH]
//                  [--click=N:X:Y] [--log] [--sleep=MS]
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include "vgemu/engine.h"
#include "vgemu/fsutil.h"
#include "vgemu/sys35.h"
#include "vgemu/sys35_fm.h"
#include "vgemu/game_config.h"

#ifndef MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#endif
#include "../third_party/miniz.h"

using namespace vgemu;

#ifdef _WIN32
static LONG CALLBACK sys35_veh(EXCEPTION_POINTERS* ep) {
    EXCEPTION_RECORD* er = ep->ExceptionRecord;
    CONTEXT* c = ep->ContextRecord;
    HMODULE h = GetModuleHandleW(nullptr);
    std::fprintf(stderr, "CRASH code=%08lx addr=%p rip=%p base=%p rva=0x%llx rsp=%p\n",
                 (unsigned long)er->ExceptionCode, er->ExceptionAddress, (void*)c->Rip, (void*)h,
                 (unsigned long long)((uintptr_t)c->Rip - (uintptr_t)h), (void*)c->Rsp);
    std::fflush(stderr);
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

// ---------------------------------------------------------------------------
// GDI glyph raster (Windows harness only; iOS provides its own CoreText raster)
// ---------------------------------------------------------------------------
static SoftGlyphRaster make_unicode_glyph_raster(const std::string& font_path = std::string(),
                                                  const std::string& font_family = std::string()) {
#ifdef _WIN32
    // External per-game font (vgemu_config.json text.font_file / VGEMU_FONT_FILE): register it as a
    // private GDI font and prefer its family name for the core's glyph raster. Games' own fonts and
    // the built-in face list remain the fallback when no external font is configured.
    std::wstring override_face;
    if (!font_path.empty()) {
        int n = MultiByteToWideChar(CP_UTF8, 0, font_path.c_str(), (int)font_path.size(), nullptr, 0);
        if (n > 0) {
            std::wstring wp((size_t)n, L'\0');
            MultiByteToWideChar(CP_UTF8, 0, font_path.c_str(), (int)font_path.size(), &wp[0], n);
            int added = AddFontResourceExW(wp.c_str(), FR_PRIVATE, nullptr);
            std::fprintf(stderr, "[sys35] font_file private GDI font: %s (AddFontResourceEx=%d)\n", font_path.c_str(), added);
        }
    }
    if (!font_family.empty()) {
        int n = MultiByteToWideChar(CP_UTF8, 0, font_family.c_str(), (int)font_family.size(), nullptr, 0);
        if (n > 0) {
            override_face.resize((size_t)n);
            MultiByteToWideChar(CP_UTF8, 0, font_family.c_str(), (int)font_family.size(), &override_face[0], n);
        }
    }
    struct GdiState {
        HDC dc = nullptr;
        HFONT font = nullptr;
        HBITMAP bmp = nullptr;
        void* bits = nullptr;
        int size = -1, w = 0, h = 0;
        std::wstring face;
    };
    static GdiState st;
    return [override_face](uint32_t cp, int size, SoftGlyph& out) -> bool {
        if (cp == 0 || cp > 0xFFFF) return false;
        if (!st.dc) st.dc = CreateCompatibleDC(nullptr);
        if (st.size != size || !st.bmp || st.face != override_face) {
            if (st.bmp) { DeleteObject(st.bmp); st.bmp = nullptr; }
            if (st.font) { DeleteObject(st.font); st.font = nullptr; }
            std::vector<std::wstring> names;
            if (!override_face.empty()) names.push_back(override_face);
            names.push_back(L"Microsoft YaHei"); names.push_back(L"SimHei");
            names.push_back(L"MS Gothic"); names.push_back(L"SimSun");
            for (const std::wstring& face : names) {
                st.font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                      OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                      DEFAULT_PITCH, face.c_str());
                if (st.font) break;
            }
            st.face = override_face;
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
    (void)0;
    return SoftGlyphRaster();
#endif
}

// ---------------------------------------------------------------------------
// Minimal PNG writer (RGBA8)
// ---------------------------------------------------------------------------
static void put32be(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back((uint8_t)(x >> 24)); v.push_back((uint8_t)(x >> 16));
    v.push_back((uint8_t)(x >> 8)); v.push_back((uint8_t)x);
}
static uint32_t crc_chunk(const std::string& type, const std::vector<uint8_t>& data) {
    uint32_t c = mz_crc32(MZ_CRC32_INIT, (const unsigned char*)type.data(), type.size());
    if (!data.empty()) c = mz_crc32(c, data.data(), data.size());
    return c;
}
static void png_chunk(std::vector<uint8_t>& out, const char* type, const std::vector<uint8_t>& data) {
    put32be(out, (uint32_t)data.size());
    std::string t(type, 4);
    out.insert(out.end(), t.begin(), t.end());
    out.insert(out.end(), data.begin(), data.end());
    put32be(out, crc_chunk(t, data));
}
static bool write_png_rgba(const std::string& path, const Frame& f) {
    if (f.width <= 0 || f.height <= 0) return false;
    std::vector<uint8_t> raw;
    raw.reserve((size_t)(f.width * 4 + 1) * f.height);
    for (int y = 0; y < f.height; y++) {
        raw.push_back(0);
        raw.insert(raw.end(), f.rgba.begin() + (size_t)y * f.width * 4, f.rgba.begin() + (size_t)(y + 1) * f.width * 4);
    }
    mz_ulong clen = mz_compressBound((mz_ulong)raw.size());
    std::vector<uint8_t> comp(clen);
    if (mz_compress(comp.data(), &clen, raw.data(), (mz_ulong)raw.size()) != MZ_OK) return false;
    comp.resize(clen);
    std::vector<uint8_t> out;
    const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    out.insert(out.end(), sig, sig + 8);
    std::vector<uint8_t> ihdr;
    put32be(ihdr, (uint32_t)f.width); put32be(ihdr, (uint32_t)f.height);
    ihdr.push_back(8); ihdr.push_back(6); ihdr.push_back(0); ihdr.push_back(0); ihdr.push_back(0);
    png_chunk(out, "IHDR", ihdr);
    png_chunk(out, "IDAT", comp);
    png_chunk(out, "IEND", {});
    FILE* fp = open_file_utf8(path, "wb");
    if (!fp) return false;
    bool ok = fwrite(out.data(), 1, out.size(), fp) == out.size();
    fclose(fp);
    return ok;
}

static bool read_text_file(const std::string& path, std::string& out) {
    std::vector<uint8_t> b;
    if (!read_file_utf8(path, b)) return false;
    out.assign((const char*)b.data(), b.size());
    return true;
}

static bool write_wav_s16(const std::string& path, const std::vector<int16_t>& pcm, uint32_t rate, uint16_t channels) {
    if (pcm.empty() || rate == 0 || channels == 0) return false;
    uint32_t data_bytes = (uint32_t)(pcm.size() * 2);
    FILE* wf = open_file_utf8(path, "wb");
    if (!wf) return false;
    auto w32 = [&](uint32_t v) { uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)}; fwrite(b, 1, 4, wf); };
    auto w16 = [&](uint16_t v) { uint8_t b[2] = {(uint8_t)v, (uint8_t)(v >> 8)}; fwrite(b, 1, 2, wf); };
    fwrite("RIFF", 1, 4, wf); w32(36 + data_bytes); fwrite("WAVE", 1, 4, wf);
    fwrite("fmt ", 1, 4, wf); w32(16); w16(1); w16(channels); w32(rate); w32(rate * channels * 2); w16(channels * 2); w16(16);
    fwrite("data", 1, 4, wf); w32(data_bytes);
    fwrite(pcm.data(), 1, data_bytes, wf);
    fclose(wf);
    return true;
}

static void print_stats(Sys35Engine& e) {
    const Sys35Stats& s = e.stats();
    std::printf("[sys35] variant=%s page=%d idx=0x%x cmds=%lld texts=%lld cg=%lld fail=%lld unknown=%lld waits=%lld size=%dx%d title=\"%s\"\n",
                s.variant.c_str(), s.page, s.index, s.cmds, s.texts, s.cg_loads, s.cg_fail, s.unknown, s.waits,
                s.width, s.height, e.title().c_str());
    std::printf("[sys35] entries sco=%d cg=%d wav=%d bgm=%d data=%d ain(vars=%d msgs=%d dlls=%d fnc=%d)\n",
                s.sco_pages, s.cg_entries, s.wav_entries, s.bgm_entries, s.data_entries,
                s.ain_vars, s.ain_msgs, s.ain_dlls, s.ain_fnc);
    if (!s.last_text.empty()) std::printf("[sys35] last_text: %s\n", s.last_text.c_str());
}

int main(int argc, char** argv) {
    std::vector<std::string> wargs;
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    {
        int wargc = 0;
        LPWSTR* wv = CommandLineToArgvW(GetCommandLineW(), &wargc);
        if (wv) {
            for (int i = 0; i < wargc; i++) {
                int n = WideCharToMultiByte(CP_UTF8, 0, wv[i], -1, nullptr, 0, nullptr, nullptr);
                std::string s8(n > 0 ? n - 1 : 0, '\0');
                if (n > 1) WideCharToMultiByte(CP_UTF8, 0, wv[i], -1, &s8[0], n, nullptr, nullptr);
                wargs.push_back(s8);
            }
            LocalFree(wv);
        }
    }
    if (!wargs.empty()) { argc = (int)wargs.size(); argv = nullptr; }
#else
    for (int i = 0; i < argc; i++) wargs.push_back(argv[i]);
#endif
    if (const char* envargs = std::getenv("VG_ARGS")) {
        if (*envargs) {
            wargs.clear();
            std::string all = envargs, cur;
            for (char ch : all) {
                if (ch == '|') { if (!cur.empty()) wargs.push_back(cur); cur.clear(); }
                else cur.push_back(ch);
            }
            if (!cur.empty()) wargs.push_back(cur);
            argc = (int)wargs.size();
        }
    }
    auto arg = [&](int i) -> std::string { return (i >= 0 && i < (int)wargs.size()) ? wargs[i] : std::string(); };
    if (argc < 2) {
        std::printf("usage: %s <game-dir|parent-dir> [--list] [--game=NAME|INDEX] [--stats-out=PATH] [--frames=N] [--auto] [--shot=PATH] [--shot-at=N:PATH] [--click=N:X:Y] [--log] [--sleep=MS]\n", argv[0]);
        return 2;
    }
    setvbuf(stdout, nullptr, _IONBF, 0);
#ifdef _WIN32
    AddVectoredExceptionHandler(1, sys35_veh);
#endif
    std::string dir = arg(1);
    int frames = 300;
    bool autoclk = false, log = false, probe_only = false;
    bool list_dirs = false;
    int sleep_ms = 16;
    std::string shot_path, game_sel, stats_out;
    std::vector<std::pair<int, std::string>> shot_at;
    struct Click { int frame, x, y; };
    std::vector<Click> clicks;
    struct SchedTest { int frame, order; std::string which; };
    std::vector<SchedTest> tests;
    std::vector<std::pair<int, std::string>> text_at;
    std::string audio_wav_path;
    bool fm_demo = false; int fm_max_ms = 0;
    std::string fm_mml, fm_mml_file, fm_wav, fm_out;
    int amus_info_page = 0, amus_render_page = 0, amus_render_ms = 0;
    std::string amus_wav, amus_out;
    bool no_amus_fm = false;
    int test_order = 0;
    for (int i = 2; i < argc; i++) {
        std::string a = arg(i);
        if (a.rfind("--frames=", 0) == 0) frames = atoi(a.c_str() + 9);
        else if (a == "--auto") autoclk = true;
        else if (a == "--probe") probe_only = true;
        else if (a == "--log") log = true;
        else if (a == "--list") list_dirs = true;
        else if (a.rfind("--game=", 0) == 0) game_sel = a.substr(7);
        else if (a.rfind("--stats-out=", 0) == 0) stats_out = a.substr(12);
        else if (a.rfind("--sleep=", 0) == 0) sleep_ms = atoi(a.c_str() + 8);
        else if (a.rfind("--shot=", 0) == 0) shot_path = a.substr(7);
        else if (a.rfind("--shot-at=", 0) == 0) {
            std::string v = a.substr(10);
            size_t c = v.find(':');
            if (c != std::string::npos) shot_at.emplace_back(atoi(v.substr(0, c).c_str()), v.substr(c + 1));
        } else if (a.rfind("--click=", 0) == 0) {
            int f = 0, x = 0, y = 0;
            if (sscanf(a.c_str() + 8, "%d:%d:%d", &f, &x, &y) == 3) clicks.push_back({f, x, y});
        } else if (a.rfind("--test=", 0) == 0) {
            std::string v = a.substr(7);
            int f = 0;
            size_t at = v.rfind('@');
            if (at != std::string::npos) { f = atoi(v.c_str() + at + 1); v = v.substr(0, at); }
            tests.push_back({f, test_order++, v});
        } else if (a.rfind("--text=", 0) == 0) {
            text_at.emplace_back(0, a.substr(7));
        } else if (a.rfind("--text-at=", 0) == 0) {
            std::string v = a.substr(10);
            size_t c = v.find(':');
            if (c != std::string::npos) text_at.emplace_back(atoi(v.substr(0, c).c_str()), v.substr(c + 1));
        } else if (a.rfind("--audio-wav=", 0) == 0) {
            audio_wav_path = a.substr(12);
        } else if (a == "--fm-demo") {
            fm_demo = true;
        } else if (a.rfind("--fm-demo=", 0) == 0) {
            fm_demo = true; fm_max_ms = atoi(a.c_str() + 10);
        } else if (a.rfind("--fm-mml-file=", 0) == 0) {
            fm_mml_file = a.substr(14);
        } else if (a.rfind("--fm-mml=", 0) == 0) {
            fm_mml = a.substr(9);
        } else if (a.rfind("--fm-wav=", 0) == 0) {
            fm_wav = a.substr(9);
        } else if (a.rfind("--fm-out=", 0) == 0) {
            fm_out = a.substr(9);
        } else if (a == "--amus-info") {
            amus_info_page = 1;
        } else if (a.rfind("--amus-info=", 0) == 0) {
            amus_info_page = atoi(a.c_str() + 12); if (amus_info_page <= 0) amus_info_page = 1;
        } else if (a.rfind("--amus-render=", 0) == 0) {
            std::string v = a.substr(14);
            size_t c = v.find(',');
            if (c != std::string::npos) { amus_render_page = atoi(v.substr(0, c).c_str()); amus_render_ms = atoi(v.substr(c + 1).c_str()); }
            else amus_render_page = atoi(v.c_str());
            if (amus_render_page <= 0) amus_render_page = 1;
        } else if (a.rfind("--amus-wav=", 0) == 0) {
            amus_wav = a.substr(11);
        } else if (a.rfind("--amus-out=", 0) == 0) {
            amus_out = a.substr(11);
        } else if (a == "--no-amus-fm") {
            no_amus_fm = true;
        }
    }
    std::sort(tests.begin(), tests.end(), [](const SchedTest& a, const SchedTest& b) { return a.frame != b.frame ? a.frame < b.frame : a.order < b.order; });
    if (std::getenv("VG_AUTO")) autoclk = true;
    if (std::getenv("VG_FRAMES")) frames = std::atoi(std::getenv("VG_FRAMES"));
    auto to_utf8_arg = [](const std::string& s) { return s; };
    (void)to_utf8_arg;
    Sys35Engine engine;
    GameSource src = make_dir_source(dir);
    int probe = engine.probe(src);
    // If the given directory is a collection of game folders (no sys35 files directly),
    // enumerate sub-directories and pick one (--game=<name-substring|1-based index>).
    std::vector<DirEntry> subdirs;
    if (probe <= 0) {
        std::vector<DirEntry> ents;
        if (list_dir_utf8(dir, ents)) {
            for (auto& e : ents) {
                if (!e.is_dir) continue;
                std::string full = dir + "/" + e.name;
                int sc = engine.probe(make_dir_source(full));
                if (sc > 0) subdirs.push_back(e);
                if (list_dirs) std::printf("[sys35] candidate dir=%s probe=%d\n", full.c_str(), sc);
            }
        }
        if (list_dirs) return 0;
        if (!subdirs.empty()) {
            int chosen = -1;
            if (!game_sel.empty()) {
                bool numeric = true;
                for (char c : game_sel) if (c < '0' || c > '9') numeric = false;
                if (numeric) {
                    int idx = atoi(game_sel.c_str());
                    if (idx >= 1 && idx <= (int)subdirs.size()) chosen = idx - 1;
                } else {
                    for (int i = 0; i < (int)subdirs.size(); i++)
                        if (subdirs[i].name.find(game_sel) != std::string::npos) { chosen = i; break; }
                }
            }
            if (chosen < 0) chosen = 0;
            dir = dir + "/" + subdirs[chosen].name;
            std::printf("[sys35] selected dir=%s (candidate %d/%d '%s')\n", dir.c_str(), chosen + 1, (int)subdirs.size(), subdirs[chosen].name.c_str());
            src = make_dir_source(dir);
            probe = engine.probe(src);
        }
    }
    std::printf("[sys35] probe=%d dir=%s\n", probe, dir.c_str());
    if (probe_only || probe <= 0) {
        std::printf("[sys35] probe=%d %s\n", probe, probe > 0 ? "(sys35 candidate)" : "(not sys35)");
        return 0;
    }
    // AMUS.DAT standalone diagnostics / rendering (no engine start needed): --amus-info[=PAGE], --amus-render=PAGE[,MS]
    if (amus_info_page > 0 || amus_render_page > 0) {
        std::vector<uint8_t> amus_raw;
        std::string amus_path;
        {
            std::vector<DirEntry> ents;
            if (list_dir_utf8(dir, ents)) {
                for (auto& e : ents) {
                    if (e.is_dir) continue;
                    std::string l = e.name;
                    for (char& ch : l) ch = (char)tolower((unsigned char)ch);
                    if (l == "amus.dat") { amus_path = dir + "/" + e.name; break; }
                }
            }
        }
        bool got = !amus_path.empty() && read_file_utf8(amus_path, amus_raw);
        int npages = got ? s35_amus_page_count(amus_raw.data(), amus_raw.size()) : 0;
        std::printf("[amus] file='%s' bytes=%d pages=%d\n", amus_path.c_str(), got ? (int)amus_raw.size() : 0, npages);
        bool ok_all = got && npages > 0;
        if (amus_info_page > 0) {
            S35AmusStats st;
            bool ok = got && s35_amus_inspect_page(amus_raw.data(), amus_raw.size(), amus_info_page, &st);
            std::printf("[amus] info page=%d ok=%d pages=%d tracks=%d used=%d tempo=%d tick_us=%d loop_ms=%d notes=%d unknown=%d err=%s\n",
                        amus_info_page, ok ? 1 : 0, st.pages, st.tracks, st.tracks_used, st.tempo, st.tick_us, st.loop_ms,
                        st.note_events, st.unknown_cmds, st.error.c_str());
            for (auto& ti : st.track_info)
                std::printf("[amus] track=%d notes=%d rests=%d midi=%d..%d unknown=%d loop_ms=%d fm_ch=%d\n",
                            ti.track, ti.notes, ti.rests, ti.midi_min, ti.midi_max, ti.unknown, ti.loop_ms, ti.fm_channel);
            ok_all = ok_all && ok;
        }
        if (amus_render_page > 0) {
            S35Sound snd;
            S35AmusStats st;
            bool ok = got && s35_amus_render_page(amus_raw.data(), amus_raw.size(), amus_render_page, amus_render_ms, snd, &st);
            std::printf("[amus] render page=%d ok=%d pages=%d tracks=%d used=%d tempo=%d tick_us=%d loop_ms=%d ms=%d frames=%d notes=%d ons=%d peak=%d rms=%.1f nonzero=%d clipped=%d unknown=%d err=%s\n",
                        amus_render_page, ok ? 1 : 0, st.pages, st.tracks, st.tracks_used, st.tempo, st.tick_us, st.loop_ms,
                        st.rendered_ms, st.frames, st.note_events, st.note_ons, st.peak, st.rms, st.nonzero_frames,
                        st.clipped, st.unknown_cmds, st.error.c_str());
            for (auto& ti : st.track_info)
                if (ti.fm_channel >= 0)
                    std::printf("[amus] rendered track=%d -> fm_ch=%d notes=%d midi=%d..%d loop_ms=%d\n",
                                ti.track, ti.fm_channel, ti.notes, ti.midi_min, ti.midi_max, ti.loop_ms);
            if (!amus_wav.empty() && !snd.pcm.empty()) {
                bool wok = write_wav_s16(amus_wav, snd.pcm, (uint32_t)snd.rate, (uint16_t)snd.channels);
                std::printf("[amus] wav -> %s (%d bytes PCM, %.2f s) %s\n", amus_wav.c_str(), (int)(snd.pcm.size() * 2),
                            (double)snd.frames() / (double)(snd.rate > 0 ? snd.rate : 44100), wok ? "OK" : "WRITE_FAILED");
            }
            if (!amus_out.empty()) {
                FILE* fp = open_file_utf8(amus_out, "wb");
                if (fp) {
                    std::fprintf(fp, "ok=%d\npage=%d\npages=%d\ntracks=%d\ntracks_used=%d\ntempo=%d\ntick_us=%d\nloop_ms=%d\nrendered_ms=%d\nframes=%d\nnote_events=%d\nnote_ons=%d\npeak=%d\nclipped=%d\nnonzero_frames=%d\nrms=%.2f\nunknown_cmds=%d\nerror=%s\nlicense=ymfm BSD-3-Clause; decoder original VGEmu\n",
                                 ok ? 1 : 0, st.page, st.pages, st.tracks, st.tracks_used, st.tempo, st.tick_us,
                                 st.loop_ms, st.rendered_ms, st.frames, st.note_events, st.note_ons, st.peak, st.clipped,
                                 st.nonzero_frames, st.rms, st.unknown_cmds, st.error.c_str());
                    for (auto& ti : st.track_info)
                        std::fprintf(fp, "track.%d=notes:%d,rests:%d,midi:%d-%d,unknown:%d,loop_ms:%d,fm_ch:%d\n",
                                     ti.track, ti.notes, ti.rests, ti.midi_min, ti.midi_max, ti.unknown, ti.loop_ms, ti.fm_channel);
                    std::fclose(fp);
                }
            }
            ok_all = ok_all && ok;
        }
        return ok_all ? 0 : 1;
    }
    // External config for the harness-provided GDI raster (font): vgemu_config.json > env VGEMU_FONT_FILE.
    // The engine itself reads the same config in start() (text encoding + diagnostics).
    std::string cfg_font_path, cfg_font_family;
    {
        vgemu::VgemuConfig hcfg;
        if (vgemu::load_vgemu_config(dir, hcfg) && hcfg.text.has_font_file) {
            if (vgemu::game_config_resolve_font(hcfg, dir, cfg_font_path, nullptr)) {
                std::vector<uint8_t> fb;
                if (read_file_utf8(cfg_font_path, fb)) {
                    // sfnt name table: family name (nameID 1)
                    auto be16 = [&](size_t p) -> uint32_t { return p + 2 <= fb.size() ? ((uint32_t)fb[p] << 8) | fb[p + 1] : 0; };
                    auto be32 = [&](size_t p) -> uint32_t { return p + 4 <= fb.size() ? ((uint32_t)fb[p] << 24) | ((uint32_t)fb[p + 1] << 16) | ((uint32_t)fb[p + 2] << 8) | fb[p + 3] : 0; };
                    if (fb.size() >= 12) {
                        size_t base = 0;
                        if (memcmp(fb.data(), "ttcf", 4) == 0 && fb.size() >= 16) base = be32(12);
                        if (base + 12 <= fb.size()) {
                            uint32_t nt = be16(base + 4);
                            for (uint32_t i = 0; i < nt && i < 256; i++) {
                                size_t rec = base + 12 + (size_t)i * 16;
                                if (rec + 16 > fb.size()) break;
                                if (memcmp(fb.data() + rec, "name", 4) != 0) continue;
                                size_t noff = be32(rec + 8), nlen = be32(rec + 12);
                                if (noff + nlen > fb.size() || nlen < 6) break;
                                size_t cnt = be16(noff + 2), soff = noff + be16(noff + 4);
                                for (size_t k = 0; k < cnt && cfg_font_family.empty(); k++) {
                                    size_t r = noff + 6 + k * 12;
                                    if (r + 12 > noff + nlen) break;
                                    if (be16(r) == 3 && be16(r + 6) == 1) {
                                        size_t len = be16(r + 8), off = soff + be16(r + 10);
                                        if (off + len > fb.size()) continue;
                                        for (size_t q = 0; q + 1 < len; q += 2) {
                                            uint32_t cp = ((uint32_t)fb[off + q] << 8) | fb[off + q + 1];
                                            if (cp < 0x80) cfg_font_family.push_back((char)cp);
                                            else if (cp < 0x800) { cfg_font_family.push_back((char)(0xc0 | (cp >> 6))); cfg_font_family.push_back((char)(0x80 | (cp & 0x3f))); }
                                            else { cfg_font_family.push_back((char)(0xe0 | (cp >> 12))); cfg_font_family.push_back((char)(0x80 | ((cp >> 6) & 0x3f))); cfg_font_family.push_back((char)(0x80 | (cp & 0x3f))); }
                                        }
                                    }
                                }
                                break;
                            }
                        }
                    }
                }
            }
        }
    }
    if (no_amus_fm) {
#ifdef _WIN32
        _putenv_s("VGEMU_SYS35_AMUS", "0");
#else
        setenv("VGEMU_SYS35_AMUS", "0", 1);
#endif
    }
    engine.set_log_enabled(log);
    engine.set_glyph_raster(make_unicode_glyph_raster(cfg_font_path, cfg_font_family));
    engine.set_auto_click(autoclk);
    std::string err;
    if (!engine.start(src, &err)) {
        std::printf("[sys35] START FAIL: %s\n", err.c_str());
        return 1;
    }
    std::printf("[sys35] START OK variant=%s\n", engine.stats().variant.c_str());
    if (!engine.config_font_path().empty() || engine.config_stats_text().find("cfg.present=1") != std::string::npos ||
        engine.config_stats_text().find("cfg.encoding_source=env") != std::string::npos)
        std::printf("[sys35] config: %s", engine.config_stats_text().c_str());
    engine.set_auto_click(autoclk);
    bool fm_done = false, fm_ok = false;
    if (fm_demo || !fm_mml.empty() || !fm_mml_file.empty()) {
        fm_done = true;
        std::string mml = fm_mml;
        if (!fm_mml_file.empty()) {
            std::string fbuf;
            if (read_text_file(fm_mml_file, fbuf)) mml = fbuf;
            else std::printf("[sys35] fm mml file read failed: %s\n", fm_mml_file.c_str());
        }
        if (mml.empty()) mml = s35_fm_demo_mml();
        S35Sound snd;
        S35FmStats st;
        s35_fm_render_mml(mml, fm_max_ms, snd, &st);
        fm_ok = st.ok;
        std::printf("[sys35] fm ok=%d chip=%s clock=%d native=%d rate=%d frames=%d ms=%d peak=%d rms=%.1f nonzero=%d notes=%d ons=%d errors=%d tracks=%d bpm=%d clipped=%d err=%s\n",
                    st.ok ? 1 : 0, st.chip.c_str(), st.clock, st.native_rate, st.rate, st.frames, st.rendered_ms, st.peak, st.rms,
                    st.nonzero_frames, st.notes, st.note_ons, st.errors, st.tracks, st.tempo_bpm, st.clipped, st.error.c_str());
        if (!fm_wav.empty() && !snd.pcm.empty()) {
            bool wok = write_wav_s16(fm_wav, snd.pcm, (uint32_t)snd.rate, (uint16_t)snd.channels);
            std::printf("[sys35] fm wav -> %s (%d bytes PCM, %.2f s) %s\n", fm_wav.c_str(), (int)(snd.pcm.size() * 2),
                        (double)snd.frames() / (double)(snd.rate > 0 ? snd.rate : 44100), wok ? "OK" : "WRITE_FAILED");
        }
        if (!fm_out.empty()) {
            FILE* fp = open_file_utf8(fm_out, "wb");
            if (fp) {
                std::fprintf(fp, "ok=%d\nchip=%s\nlicense=ymfm BSD-3-Clause\nclock=%d\nnative_rate=%d\nrate=%d\nframes=%d\nrendered_ms=%d\npeak=%d\nrms=%.2f\nnonzero_frames=%d\nnotes=%d\nnote_ons=%d\nerrors=%d\ntracks=%d\ntempo_bpm=%d\nclipped=%d\nerror=%s\n",
                             st.ok ? 1 : 0, st.chip.c_str(), st.clock, st.native_rate, st.rate, st.frames, st.rendered_ms, st.peak, st.rms,
                             st.nonzero_frames, st.notes, st.note_ons, st.errors, st.tracks, st.tempo_bpm, st.clipped, st.error.c_str());
                std::fclose(fp);
            }
        }
    }

    Frame frame;
    AudioChunk audio;
    bool have_frame = false;
    int distinct = 0;
    uint64_t last_hash = 0;
    int nonblack_frames = 0;
    long long aud_chunks = 0, aud_frames = 0, aud_nonzero_frames = 0, aud_peak = 0;
    double aud_sumsq = 0.0; long long aud_sumsq_n = 0;
    std::vector<int16_t> aud_capture;
    for (int f = 0; f < frames && !engine.exited(); f++) {
        for (auto& t : tests) {
            if (t.frame == f) {
                std::string r = (t.which.rfind("fm", 0) == 0) ? engine.fm_selftest(t.which) : engine.s3_selftest(t.which);
                std::printf("[selftest] f=%d %s -> %s\n", f, t.which.c_str(), r.c_str());
            }
        }
        for (auto& tt : text_at) {
            if (tt.first == f) engine.set_text_input(tt.second);
        }
        for (auto& c : clicks) {
            if (c.frame == f) {
                engine.set_pointer(c.x, c.y);
                engine.input(0, true);
            }
        }
        bool ok = engine.step(frame, audio);
        if (audio.sample_rate > 0 && !audio.pcm.empty()) {
            aud_chunks++;
            aud_frames += (long long)(audio.pcm.size() / (size_t)(audio.channels > 0 ? audio.channels : 1));
            bool nz = false;
            for (int16_t v : audio.pcm) {
                int a = v < 0 ? -(int)v : (int)v;
                if (a > aud_peak) aud_peak = a;
                if (a) nz = true;
                aud_sumsq += (double)v * (double)v;
                aud_sumsq_n++;
            }
            if (nz) aud_nonzero_frames++;
            if (!audio_wav_path.empty() && audio.sample_rate == 44100 && audio.channels == 2 &&
                aud_capture.size() < (size_t)44100 * 2 * 2 * 60) {  // cap 60 s
                aud_capture.insert(aud_capture.end(), audio.pcm.begin(), audio.pcm.end());
            }
        }
        if (ok) {
            have_frame = true;
            uint64_t h = 1469598103934665603ull;
            size_t n = 0;
            for (size_t i = 0; i < frame.rgba.size(); i += 37) { h ^= frame.rgba[i]; h *= 1099511628211ull; n++; }
            if (h != last_hash) { distinct++; last_hash = h; }
            int nonblack = 0;
            for (size_t i = 0; i < frame.rgba.size(); i += 4 * 101) if (frame.rgba[i] || frame.rgba[i + 1] || frame.rgba[i + 2]) nonblack++;
            if (nonblack > 0) nonblack_frames++;
            for (auto& s : shot_at) if (s.first == f) {
                if (write_png_rgba(s.second, frame)) std::printf("[sys35] shot frame %d -> %s\n", f, s.second.c_str());
            }
        }
        for (auto& c : clicks) if (c.frame == f) engine.input(0, false);
        if ((f % 60) == 0) print_stats(engine);
        if (sleep_ms > 0) {
#ifdef _WIN32
            Sleep((DWORD)sleep_ms);
#else
            usleep(sleep_ms * 1000);
#endif
        }
    }
    if (have_frame && !shot_path.empty()) {
        if (write_png_rgba(shot_path, frame)) std::printf("[sys35] shot -> %s\n", shot_path.c_str());
    }
    print_stats(engine);
    double aud_rms = aud_sumsq_n > 0 ? std::sqrt(aud_sumsq / (double)aud_sumsq_n) : 0.0;
    std::printf("[sys35] audio: chunks=%lld frames=%lld samples=%lld nonzero_chunks=%lld peak=%d rms=%.1f captured_samples=%d\n",
                aud_chunks, aud_frames, aud_sumsq_n, aud_nonzero_frames, (int)aud_peak, aud_rms, (int)aud_capture.size());
    if (!audio_wav_path.empty() && !aud_capture.empty()) {
        // write 16-bit stereo 44100 Hz RIFF/WAVE
        uint32_t data_bytes = (uint32_t)(aud_capture.size() * 2);
        FILE* wf = open_file_utf8(audio_wav_path, "wb");
        if (wf) {
            auto w32 = [&](uint32_t v) { uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)}; fwrite(b, 1, 4, wf); };
            auto w16 = [&](uint16_t v) { uint8_t b[2] = {(uint8_t)v, (uint8_t)(v >> 8)}; fwrite(b, 1, 2, wf); };
            fwrite("RIFF", 1, 4, wf); w32(36 + data_bytes); fwrite("WAVE", 1, 4, wf);
            fwrite("fmt ", 1, 4, wf); w32(16); w16(1); w16(2); w32(44100); w32(44100 * 4); w16(4); w16(16);
            fwrite("data", 1, 4, wf); w32(data_bytes);
            fwrite(aud_capture.data(), 1, data_bytes, wf);
            fclose(wf);
            std::printf("[sys35] audio wav -> %s (%u bytes PCM, %.2f s)\n", audio_wav_path.c_str(), data_bytes,
                        (double)(aud_capture.size() / 2) / 44100.0);
        }
    }
    if (const char* hist = std::getenv("VG_SYS35_HIST")) {
        int hn = 120;
        if (hist[0] >= '0' && hist[0] <= '9') hn = atoi(hist);
        std::printf("[sys35] lastcmds: %s\n", engine.debug_history(hn).c_str());
    }
    std::printf("[sys35] frames=%d distinct=%d nonblack_frames=%d exited=%d\n", frames, distinct, nonblack_frames, engine.exited() ? 1 : 0);
    if (!engine.last_error().empty()) std::printf("[sys35] last_error: %s\n", engine.last_error().c_str());
    if (!stats_out.empty()) {
        const Sys35Stats& s = engine.stats();
        std::string clean = s.last_text;
        for (char& c : clean) if (c == '\n' || c == '\r') c = ' ';
        FILE* fp = open_file_utf8(stats_out, "wb");
        if (fp) {
            std::fprintf(fp, "dir=%s\n", dir.c_str());
            std::fprintf(fp, "probe=%d\n", probe);
            std::fprintf(fp, "variant=%s\n", s.variant.c_str());
            std::fprintf(fp, "page=%d\nindex=0x%x\n", s.page, s.index);
            std::fprintf(fp, "cmds=%lld\ntexts=%lld\ncg_loads=%lld\ncg_fail=%lld\nunknown=%lld\nwaits=%lld\n",
                         s.cmds, s.texts, s.cg_loads, s.cg_fail, s.unknown, s.waits);
            std::fprintf(fp, "width=%d\nheight=%d\n", s.width, s.height);
            std::fprintf(fp, "title=%s\nlast_text=%s\n", engine.title().c_str(), clean.c_str());
            std::fprintf(fp, "frames=%d\ndistinct=%d\nnonblack_frames=%d\nexited=%d\n", frames, distinct, nonblack_frames,
                         engine.exited() ? 1 : 0);
            std::fprintf(fp, "last_error=%s\n", engine.last_error().c_str());
            std::fprintf(fp, "audio_chunks=%lld\naudio_frames=%lld\naudio_samples=%lld\naudio_nonzero_chunks=%lld\naudio_peak=%lld\naudio_rms=%.2f\n",
                         aud_chunks, aud_frames, aud_sumsq_n, aud_nonzero_frames, aud_peak, aud_rms);
            std::string extra = engine.audio_stats_text() + engine.sact_stats_text() + engine.config_stats_text();
            std::fwrite(extra.data(), 1, extra.size(), fp);
            std::fclose(fp);
            std::printf("[sys35] stats written -> %s\n", stats_out.c_str());
        }
    }
    if (log) {
        const std::string& lg = engine.log();
        size_t start = lg.size() > 20000 ? lg.size() - 20000 : 0;
        std::printf("---- log tail ----\n%s\n---- end log ----\n", lg.c_str() + start);
    }
    return (!have_frame && !(fm_done && fm_ok)) ? 1 : 0;
}
